import { readFileSync } from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { clusterStore } from '../bindings/cluster.svelte';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { ComposerAttachmentsBar, type MsgAttachmentView } from '../components/chat';
import MediaPreviewTab from '../components/workbench/workbench/MediaPreviewTab.svelte';
import { isArchiveFile, resolveFileCardMeta } from '../lib/file_types';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

const readUi = (rel: string): string => readFileSync(path.resolve(process.cwd(), rel), 'utf8');
const localDemoPath = (name: string): string => (process.platform === 'win32' ? `C:/work/demo/${name}` : `/work/demo/${name}`);

describe('T4-ISS-05: Feishu 1:1 ChatFileCard + Unified Wide/Compact Preview + ZIP Archive Card', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    mediaPreviewStore.clearWorkbenchFile();
    routerStore.workbenchTab = 'library';
    workspaceStore.projects = [{
      id: 1, projUid: 'p1', name: 'Demo', description: '', workspacePath: '/work/demo',
      archived: false, managerBotId: 10, stages: [], homeModulesOrder: [],
    }];
  });

  afterEach(() => {
    cleanup();
    mockHostBridge(null);
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('resolves Feishu semantic tones, glyphs & archive detection across PDF/HTML/MD/ZIP/Office/Code', () => {
    expect(resolveFileCardMeta('spec.pdf', 'application/pdf')).toMatchObject({ tone: 'pdf', glyph: 'PDF', extBadge: 'PDF' });
    expect(resolveFileCardMeta('preview.html', 'text/html')).toMatchObject({ tone: 'html', glyph: '</>', extBadge: 'HTML' });
    expect(resolveFileCardMeta('README.md', 'text/markdown')).toMatchObject({ tone: 'md', glyph: 'MD', extBadge: 'MD' });
    expect(resolveFileCardMeta('release.zip', 'application/zip')).toMatchObject({ tone: 'zip', extBadge: 'ZIP' });
    expect(resolveFileCardMeta('bundle.tar.gz', '')).toMatchObject({ tone: 'zip', extBadge: 'GZ' });
    expect(resolveFileCardMeta('budget.xlsx', '')).toMatchObject({ tone: 'excel', label: 'Excel' });
    expect(resolveFileCardMeta('deck.pptx', '')).toMatchObject({ tone: 'ppt', label: 'PPT' });
    expect(resolveFileCardMeta('memo.docx', '')).toMatchObject({ tone: 'word', label: 'Word' });
    expect(resolveFileCardMeta('main.ts', '')).toMatchObject({ tone: 'code', extBadge: 'TS' });
    expect(isArchiveFile('/tmp/release.zip', 'application/zip')).toBe(true);
    expect(isArchiveFile('/tmp/logs.7z', '')).toBe(true);
    expect(isArchiveFile('/tmp/report.pdf', 'application/pdf')).toBe(false);
  });

  it('renders Feishu-parity ChatFileCard (PDF/HTML/MD/ZIP) with left folded doc icon, metadata, and bottom-right icon-only actions', async () => {
    const openExternalSpy = vi.fn().mockResolvedValue({ ok: true });
    mockHostBridge({ formFactor: 'desktop', openExternalPath: openExternalSpy });
    clusterStore.nodes = [{
      deviceId: 'local-mac', name: 'Mac Mini', osLabel: 'macOS', online: true,
      isPrimary: true, isLocal: true, rttMs: 1, deviceFormFactor: 'desktop',
      roleTier: 20, harnessCaps: {}, remoteControlAllowed: true,
    }];
    clusterStore.status = { ...clusterStore.status, role: 'STANDALONE', localDeviceId: 'local-mac', primaryDeviceId: 'local-mac', primaryDeviceName: 'Mac Mini' };

    const items: MsgAttachmentView[] = [
      { id: 'f-pdf', name: 'Q4_report.pdf', kind: 'file', mime: 'application/pdf', size: 245_760, path: localDemoPath('Q4_report.pdf'), sha256: 's1' },
      { id: 'f-html', name: 'dashboard.html', kind: 'file', mime: 'text/html', size: 12_288, path: localDemoPath('dashboard.html'), sha256: 's2' },
      { id: 'f-md', name: 'U1_LLD.md', kind: 'file', mime: 'text/markdown', size: 8_192, path: localDemoPath('U1_LLD.md'), sha256: 's3' },
      { id: 'f-zip', name: 'artifacts.zip', kind: 'file', mime: 'application/zip', size: 2_621_440, path: localDemoPath('artifacts.zip') },
    ];
    const view = render(ComposerAttachmentsBar, { items, variant: 'bubble', projId: 1, deviceId: 'local-mac' });

    expect(view.getByTestId('chat-file-card-f-pdf').getAttribute('data-file-tone')).toBe('pdf');
    expect(view.getByTestId('chat-file-card-f-html').getAttribute('data-file-tone')).toBe('html');
    expect(view.getByTestId('chat-file-card-f-md').getAttribute('data-file-tone')).toBe('md');
    expect(view.getByTestId('chat-file-card-f-zip').getAttribute('data-file-tone')).toBe('zip');

    expect(view.getByTestId('msg-att-preview-f-pdf').textContent).toContain('PDF');
    expect(view.getByTestId('msg-att-preview-f-pdf').textContent).toContain('Q4_report.pdf');
    expect(view.getByTestId('msg-att-preview-f-html').textContent).toContain('</>');
    expect(view.getByTestId('msg-att-preview-f-md').textContent).toContain('MD');
    expect(view.getByTestId('msg-att-preview-f-zip').querySelector('[data-icon="file-archive"]')).toBeTruthy();

    // Preserves both legacy attachment-download-btn and per-attachment msg-att-download-{id}
    expect(view.container.querySelectorAll('[data-testid="attachment-download-btn"]')).toHaveLength(4);
    expect(view.getByTestId('msg-att-download-f-zip')).toBeTruthy();

    // Uploaded (sha256) hides open-in-OS; local desktop path exposes open-in-OS and calls openExternalPath
    expect(view.queryByTestId('msg-att-open-os-f-pdf')).toBeNull();
    await fireEvent.click(view.getByTestId('msg-att-open-os-f-zip'));
    expect(openExternalSpy).toHaveBeenCalledWith(localDemoPath('artifacts.zip'));
    view.unmount();
  });

  it('unifies Wide & Compact preview handoff (PDF/HTML/MD/ZIP -> mediaPreviewStore.openWorkbenchFile + preview tab; external http(s) -> onOpenNonImageUrl)', async () => {
    const onOpenNonImageUrl = vi.fn();
    mockHostBridge({ formFactor: 'phone' });

    const items: MsgAttachmentView[] = [
      { id: 'c-pdf', name: 'spec.pdf', kind: 'file', mime: 'application/pdf', size: 4096, sha256: 'sha_pdf' },
      { id: 'c-html', name: 'page.html', kind: 'file', mime: 'text/html', size: 2048, sha256: 'sha_html' },
      { id: 'c-md', name: 'notes.md', kind: 'file', mime: 'text/markdown', size: 1024, sha256: 'sha_md' },
      { id: 'c-zip', name: 'pack.zip', kind: 'file', mime: 'application/zip', size: 99_000, sha256: 'sha_zip' },
      { id: 'c-ext', name: 'external_doc', kind: 'file', mime: 'application/octet-stream', size: 0, previewUrl: 'https://example.com/manual.pdf' },
    ];

    const view = render(ComposerAttachmentsBar, {
      items,
      variant: 'bubble',
      projId: 1,
      onOpenNonImageUrl,
    });

    // Phone form factor hides desktop open-in-OS button
    expect(view.queryByTestId('msg-att-open-os-c-zip')).toBeNull();

    for (const [id, expectedName] of [
      ['c-pdf', 'spec.pdf'],
      ['c-html', 'page.html'],
      ['c-md', 'notes.md'],
      ['c-zip', 'pack.zip'],
    ] as const) {
      routerStore.workbenchTab = 'library';
      await fireEvent.click(view.getByTestId(`msg-att-preview-${id}`));
      expect(routerStore.workbenchTab).toBe('preview');
      expect(mediaPreviewStore.workbenchFile?.name).toBe(expectedName);
    }
    expect(onOpenNonImageUrl).not.toHaveBeenCalled();

    // External http(s) URL without path/sha256 falls back cleanly to onOpenNonImageUrl
    await fireEvent.click(view.getByTestId('msg-att-preview-c-ext'));
    expect(onOpenNonImageUrl).toHaveBeenCalledWith('https://example.com/manual.pdf', 'external_doc');
    view.unmount();
  });

  it('renders crisp ZIP/archive preview card in MediaPreviewTab without spurious mount RPC', async () => {
    const rpcSpy = vi.fn(async () => ({ ok: true, result: { url: '/file/tok_zip_dl' } }));
    mockRpcTransport(rpcSpy);
    const openExternalSpy = vi.fn().mockResolvedValue({ ok: true });
    mockHostBridge({ formFactor: 'desktop', openExternalPath: openExternalSpy });
    clusterStore.nodes = [{
      deviceId: 'local-mac', name: 'Mac Mini', osLabel: 'macOS', online: true,
      isPrimary: true, isLocal: true, rttMs: 1, deviceFormFactor: 'desktop',
      roleTier: 20, harnessCaps: {}, remoteControlAllowed: true,
    }];
    clusterStore.status = { ...clusterStore.status, role: 'STANDALONE', localDeviceId: 'local-mac', primaryDeviceId: 'local-mac', primaryDeviceName: 'Mac Mini' };

    const view = render(MediaPreviewTab, {
      file: {
        path: localDemoPath('release_v3.zip'),
        name: 'release_v3.zip',
        kind: 'external',
        url: '',
        mimeType: 'application/zip',
        sizeBytes: 2_621_440,
        deviceId: 'local-mac',
      },
      projId: 1,
    });

    const card = screen.getByTestId('media-preview-archive-card');
    expect(card.textContent).toContain('release_v3.zip');
    expect(card.textContent).toContain('ZIP');
    expect(card.textContent).toContain('2.5 MB');
    expect(card.querySelector('[data-icon="file-archive"]')).toBeTruthy();
    expect(screen.getByTestId('media-preview-archive-download-btn')).toBeTruthy();
    expect(rpcSpy).not.toHaveBeenCalled();

    await fireEvent.click(screen.getByTestId('media-preview-archive-open-btn'));
    expect(openExternalSpy).toHaveBeenCalledWith(localDemoPath('release_v3.zip'));
    view.unmount();
  });

  it('enforces WB-1 LOC ceilings, BF-912 concentric radii, and 0 hardcoded colors/blur/setInterval/rpcClient', () => {
    const fcSvelte = readUi('src/components/chat/ChatFileCard.svelte');
    const fcCss = readUi('src/components/chat/chat_file_card.css');
    const ftTs = readUi('src/lib/file_types.ts');
    const barSvelte = readUi('src/components/chat/ComposerAttachmentsBar.svelte');
    const mpSvelte = readUi('src/components/workbench/workbench/MediaPreviewTab.svelte');

    expect(fcSvelte.split(/\r?\n/).length).toBeLessThanOrEqual(140);
    expect(fcCss.split(/\r?\n/).length).toBeLessThanOrEqual(100);
    expect(ftTs.split(/\r?\n/).length).toBeLessThanOrEqual(425);
    expect(barSvelte.split(/\r?\n/).length).toBeLessThanOrEqual(355);
    expect(mpSvelte.split(/\r?\n/).length).toBeLessThanOrEqual(385);

    // BF-ARCH-27c & BF-912 concentric radii (10px card -> 6px inner icon button)
    for (const src of [fcSvelte, fcCss]) {
      expect(src).not.toMatch(/#[0-9a-fA-F]{3,8}\b/);
      expect(src).not.toMatch(/\brgba?\s*\(/i);
      expect(src).not.toMatch(/backdrop-filter\s*:\s*blur\(/i);
      expect(src).not.toMatch(/@keyframes\b/i);
      expect(src).not.toContain(':global(');
      expect(src).not.toMatch(/\bsetInterval\s*\(/);
      expect(src).not.toMatch(/\brpcClient\b/);
    }
    expect(fcCss).toMatch(/\.bf-fc\s*\{[^}]*border-radius:\s*10px;/s);
    expect(fcCss).toMatch(/\.bf-fc-act\s*\{[^}]*border-radius:\s*6px;/s);
  });

  it('P2-T4-11-PATHREF-BADGE: ChatFileCard renders clean filename + size only for path_ref attachments (0 路径引用 / Path ref badge)', () => {
    const items: MsgAttachmentView[] = [
      {
        id: 'pr-1',
        name: 'architecture_notes.pdf',
        kind: 'file',
        mime: 'application/pdf',
        size: 1_572_864,
        path: localDemoPath('architecture_notes.pdf'),
        deliveryMode: 'path_ref',
      },
    ];
    const view = render(ComposerAttachmentsBar, { items, variant: 'bubble', projId: 1 });
    const card = view.getByTestId('chat-file-card-pr-1');
    expect(card.textContent).toContain('architecture_notes.pdf');
    expect(card.textContent).toContain('1.5 MB');
    expect(view.container.querySelector('.bf-att-pathref')).toBeNull();
    expect(view.queryByTestId('att-path-ref-badge-pr-1')).toBeNull();
    expect(card.textContent).not.toContain('路径引用');
    expect(card.textContent).not.toContain('Path ref');
    view.unmount();
  });
});
