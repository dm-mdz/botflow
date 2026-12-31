import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { clusterStore, type ClusterNode } from '../bindings/cluster.svelte';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { routerStore } from '../bindings/router.svelte';
import LocalMediaGallery from '../components/common/LocalMediaGallery.svelte';
import SafeMarkdown from '../components/common/SafeMarkdown.svelte';
import {
  buildMediaPreviewTarget,
  normalizeLocalFileHref,
  PEER_UNMATCHED_MIME,
  resolveDeterministicPeerDeviceId,
  routeLocalFileClick,
} from '../components/common/local_media';
import { clearMarkdownBlockCache } from '../components/common/markdown_blocks';
import { routeMarkdownContainerClick } from '../components/common/safe_markdown_helpers';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function makeNode(overrides: Partial<ClusterNode> & { deviceId: string }): ClusterNode {
  return {
    name: overrides.deviceId,
    osLabel: 'macOS',
    platform: 'darwin',
    deviceFormFactor: 'desktop',
    roleTier: ROLE_TIER.WORKSTATION,
    online: true,
    rttMs: 2,
    isLocal: false,
    isPrimary: false,
    remoteControlAllowed: true,
    harnessCaps: {},
    ...overrides,
  };
}

function parseRpcParams(req: { bodyBytes: Uint8Array }): Record<string, unknown> {
  try {
    const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> };
    return parsed.params ?? {};
  } catch {
    return {};
  }
}

describe('BF-990: Mobile control-only chat file:/// Markdown links auto-preview', () => {
  beforeEach(() => {
    resetTestHarness();
    clearMarkdownBlockCache();
    mediaPreviewStore.closeLightbox();
    mediaPreviewStore.clearWorkbenchFile();
    routerStore.workbenchOpen = false;
    routerStore.workbenchTab = 'dynamic';
    clusterStore.nodes = [
      makeNode({ deviceId: 'dev_mac_primary', platform: 'darwin', osLabel: 'macOS', isPrimary: true, online: true }),
    ];
    clusterStore.status = {
      ...clusterStore.status,
      role: 'FOLLOWER_SYNCED',
      localDeviceId: 'dev_iphone_1',
      primaryDeviceId: 'dev_mac_primary',
    };
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'ios',
      apiBaseUrl: 'http://192.168.50.7:41688',
    };
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    clearMarkdownBlockCache();
    mediaPreviewStore.closeLightbox();
    mediaPreviewStore.clearWorkbenchFile();
    delete window.bfHost;
    vi.restoreAllMocks();
  });

  it('normalizes macOS, Linux, Windows, CJK/spaces, encoded, #L10-L20, ?query, .jsonl, .ets file:/// links while blocking traversal & /etc/passwd', () => {
    expect(normalizeLocalFileHref('file:///tmp/workdisk/shots/pic.png')).toBe('/tmp/workdisk/shots/pic.png');
    expect(normalizeLocalFileHref('file:///tmp/alice/docs/notes.md#L10-L20')).toBe('/tmp/alice/docs/notes.md');
    expect(normalizeLocalFileHref('file:///tmp/workdisk/logs/transcript.jsonl#L5')).toBe('/tmp/workdisk/logs/transcript.jsonl');
    expect(normalizeLocalFileHref('file:///tmp/workdisk/entry/src/main/ets/Index.ets#L12-L40')).toBe('/tmp/workdisk/entry/src/main/ets/Index.ets');
    expect(normalizeLocalFileHref('file:///tmp/alice/中文 报告/spec.pdf?dl=1#page=2')).toBe('/tmp/alice/中文 报告/spec.pdf');
    expect(normalizeLocalFileHref('file:///tmp/alice/%E4%B8%AD%E6%96%87%20%E6%8A%A5%E5%91%8A/a.md#L1')).toBe('/tmp/alice/中文 报告/a.md');
    expect(normalizeLocalFileHref('file:///C:/tmp/dev/docs/plan.txt#L3')).toBe('C:/tmp/dev/docs/plan.txt');
    expect(normalizeLocalFileHref('file://localhost/var/folders/nr/tmp/out.log')).toBe('/var/folders/nr/tmp/out.log');
    expect(normalizeLocalFileHref('file:///tmp/workdisk/pkg/bundle.zip')).toBe('/tmp/workdisk/pkg/bundle.zip');
    expect(normalizeLocalFileHref('file:///tmp/workdisk/data/metrics.csv')).toBe('/tmp/workdisk/data/metrics.csv');

    // Security invariants preserved
    expect(normalizeLocalFileHref('file:///etc/passwd')).toBeNull();
    expect(normalizeLocalFileHref('file:///tmp/../etc/passwd.png')).toBeNull();
    expect(normalizeLocalFileHref('javascript:alert(1)')).toBeNull();
  });

  it('mobile control-only SafeMarkdown click on .png file:/// opens Lightbox & mints /file/<token> via primaryDeviceId', async () => {
    const tokenCalls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        tokenCalls.push(parseRpcParams(req));
        return { ok: true, result: { token: 'tok_png_990', url: '/file/tok_png_990' } };
      }
      return { ok: true, result: {} };
    });

    // Empty clusterStore.nodes to verify fallback to clusterStore.status.primaryDeviceId
    clusterStore.nodes = [];
    const md = '请查看截图：[carpet_shot.png](file:///tmp/workdisk/Developer/tmp_builds/carpet_shot.png)';
    const mdView = render(SafeMarkdown, { props: { source: md, projId: 12, convId: 34, botId: 56 } });
    const link = mdView.container.querySelector('a[data-bf-local-path]');
    expect(link).not.toBeNull();
    expect(link?.getAttribute('data-bf-local-path')).toBe('/tmp/workdisk/Developer/tmp_builds/carpet_shot.png');

    await fireEvent.click(link!);
    expect(mediaPreviewStore.lightbox).toMatchObject({
      path: '/tmp/workdisk/Developer/tmp_builds/carpet_shot.png',
      name: 'carpet_shot.png',
      kind: 'image',
      url: '',
      deviceId: 'dev_mac_primary',
      projId: 12,
      convId: 34,
      botId: 56,
    });
    expect(mediaPreviewStore.lightbox?.mimeType).not.toBe(PEER_UNMATCHED_MIME);

    // Mount LocalMediaGallery -> automatically mints /file/<token> and renders image
    const gal = render(LocalMediaGallery, { props: { layout: 'compact' } });
    await waitFor(() => {
      const img = screen.getByTestId('lightbox-preview-img') as HTMLImageElement;
      expect(img.getAttribute('src')).toBe('http://192.168.50.7:41688/file/tok_png_990');
    });
    expect(tokenCalls).toHaveLength(1);
    expect(tokenCalls[0]).toMatchObject({
      file_path: '/tmp/workdisk/Developer/tmp_builds/carpet_shot.png',
      device_id: 'dev_mac_primary',
      proj_id: 12,
    });
    gal.unmount();
    mdView.unmount();
  });

  it('mobile control-only SafeMarkdown clicks on .md#L10-L20, .pdf, .jsonl#L5, .ets, .zip, and macOS /var/folders paths open Workbench Preview without false unmatched_os', async () => {
    const cases: Array<{ label: string; href: string; expectedPath: string; expectedKind: string }> = [
      {
        label: 'notes.md',
        href: 'file:///tmp/workdisk/Developer/Projects/BotFlow_C/docs/notes.md#L10-L20',
        expectedPath: '/tmp/workdisk/Developer/Projects/BotFlow_C/docs/notes.md',
        expectedKind: 'markdown',
      },
      {
        label: 'report.pdf',
        href: 'file:///tmp/alice/中文 报告/report.pdf?dl=1#page=3',
        expectedPath: '/tmp/alice/中文 报告/report.pdf',
        expectedKind: 'pdf',
      },
      {
        label: 'transcript.jsonl',
        href: 'file:///tmp/alice/.gemini/logs/transcript.jsonl#L5',
        expectedPath: '/tmp/alice/.gemini/logs/transcript.jsonl',
        expectedKind: 'code',
      },
      {
        label: 'Index.ets',
        href: 'file:///tmp/workdisk/entry/src/main/ets/Index.ets#L12',
        expectedPath: '/tmp/workdisk/entry/src/main/ets/Index.ets',
        expectedKind: 'code',
      },
      {
        label: 'tmp.log',
        href: 'file:///var/folders/nr/s6dz/T/run.log',
        expectedPath: '/var/folders/nr/s6dz/T/run.log',
        expectedKind: 'text',
      },
      {
        label: 'archive.zip',
        href: 'file:///tmp/workdisk/out/archive.zip',
        expectedPath: '/tmp/workdisk/out/archive.zip',
        expectedKind: 'external',
      },
      {
        label: 'win.ts',
        href: 'file:///C:/tmp/dev/app/main.ts#L8-L15',
        expectedPath: 'C:/tmp/dev/app/main.ts',
        expectedKind: 'code',
      },
    ];

    for (const hostPlatform of ['ios', 'ipad', 'android', 'harmonyos'] as const) {
      window.bfHost = { isControlOnly: true, hostPlatform, apiBaseUrl: 'http://192.168.50.7:41688' };
      const peerVar = resolveDeterministicPeerDeviceId({
        localPath: '/var/folders/nr/s6dz/T/run.log',
        nodes: clusterStore.nodes,
        localDeviceId: 'dev_mobile',
      });
      expect(peerVar.status, hostPlatform).toBe('matched');
      expect(peerVar.deviceId, hostPlatform).toBe('dev_mac_primary');
    }

    window.bfHost = { isControlOnly: true, hostPlatform: 'harmonyos', apiBaseUrl: 'http://192.168.50.7:41688' };
    const md = cases.map((c) => `- [${c.label}](${c.href})`).join('\n');
    const view = render(SafeMarkdown, { props: { source: md, projId: 9, convId: 88, botId: 7 } });
    const links = Array.from(view.container.querySelectorAll('a[data-bf-local-path]'));
    expect(links).toHaveLength(cases.length);

    for (let i = 0; i < cases.length; i += 1) {
      const c = cases[i]!;
      mediaPreviewStore.clearWorkbenchFile();
      routerStore.workbenchOpen = false;
      routerStore.workbenchTab = 'dynamic';

      await fireEvent.click(links[i]!);
      expect(routerStore.workbenchOpen, c.label).toBe(true);
      expect(routerStore.workbenchTab, c.label).toBe('preview');
      expect(mediaPreviewStore.workbenchFile, c.label).toMatchObject({
        path: c.expectedPath,
        kind: c.expectedKind,
        url: '',
        deviceId: 'dev_mac_primary',
      });
      expect(mediaPreviewStore.workbenchFile?.mimeType, c.label).not.toBe(PEER_UNMATCHED_MIME);
    }
    view.unmount();
  });

  it('routeMarkdownContainerClick belt-and-suspenders intercepts raw a[href^="file://"] without data-bf-local-path', () => {
    const rawAnchor = document.createElement('a');
    rawAnchor.setAttribute('href', 'file:///tmp/workdisk/Developer/tmp_builds/direct.md#L10-L20');
    rawAnchor.textContent = 'direct.md';
    const preventDefault = vi.fn();

    routeMarkdownContainerClick({ target: rawAnchor, preventDefault } as unknown as MouseEvent, {
      blocks: [],
      projId: 4,
      onToggleSourceMode: vi.fn(),
      onToggleWrap: vi.fn(),
      onCopyCode: vi.fn(),
    });

    expect(preventDefault).toHaveBeenCalledTimes(1);
    expect(routerStore.workbenchOpen).toBe(true);
    expect(routerStore.workbenchTab).toBe('preview');
    expect(mediaPreviewStore.workbenchFile).toMatchObject({
      path: '/tmp/workdisk/Developer/tmp_builds/direct.md',
      kind: 'markdown',
      url: '',
      deviceId: 'dev_mac_primary',
      projId: 4,
    });
  });

  it('buildMediaPreviewTarget strips #L fragments directly and routes image click on mobile via routeLocalFileClick', () => {
    const t = buildMediaPreviewTarget('file:///tmp/workdisk/a.md#L22-L30');
    expect(t.path).toBe('/tmp/workdisk/a.md');
    expect(t.deviceId).toBe('dev_mac_primary');
    expect(t.url).toBe('');
    expect(t.mimeType).not.toBe(PEER_UNMATCHED_MIME);

    expect(routeLocalFileClick('file:///tmp/workdisk/snap.webp')).toBe('image');
    expect(mediaPreviewStore.lightbox?.path).toBe('/tmp/workdisk/snap.webp');
    expect(mediaPreviewStore.lightbox?.deviceId).toBe('dev_mac_primary');
  });
});
