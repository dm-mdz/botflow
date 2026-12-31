import fs from 'node:fs';
import path from 'node:path';
import zlib from 'node:zlib';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { clusterStore } from '../bindings/cluster.svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import AfarRemoteHost from '../components/workbench/workbench/AfarRemoteHost.svelte';
import MediaPreviewTab from '../components/workbench/workbench/MediaPreviewTab.svelte';
import {
  inspectPdfBytes,
  mediaPreviewTextCache,
  parseZipCentralDirectory,
} from '../components/workbench/workbench/media_preview_fetch';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

function buildMinimalPdf(lines: string[], useFlate = false): Uint8Array {
  const streamText = `BT\n/F1 12 Tf\n50 750 Td\n${lines.map((l, i) => `${i > 0 ? '0 -20 Td\n' : ''}(${l.replace(/[()\\]/g, '\\$&')}) Tj`).join('\n')}\nET\n`;
  const payload = useFlate ? zlib.deflateSync(Buffer.from(streamText, 'latin1')) : Buffer.from(streamText, 'latin1');
  const head = Buffer.from(
    `%PDF-1.4\n1 0 obj << /Type /Catalog /Pages 2 0 R >> endobj\n` +
      `2 0 obj << /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >> endobj\n` +
      `3 0 obj << /Type /Page /Parent 2 0 R >> endobj\n` +
      `4 0 obj << /Type /Page /Parent 2 0 R /Contents 5 0 R >> endobj\n` +
      `5 0 obj << /Length ${payload.length}${useFlate ? ' /Filter /FlateDecode' : ''} >>\nstream\n`,
    'latin1',
  );
  const tail = Buffer.from('\nendstream\nendobj\n%%EOF\n', 'latin1');
  return new Uint8Array(Buffer.concat([head, payload, tail]));
}

function buildMinimalZip(files: Array<{ name: string; content: string | Uint8Array }>): Uint8Array {
  const localParts: Buffer[] = [];
  const cdParts: Buffer[] = [];
  let offset = 0;
  for (const f of files) {
    const nameBuf = Buffer.from(f.name, 'utf8');
    const dataBuf = typeof f.content === 'string' ? Buffer.from(f.content, 'utf8') : Buffer.from(f.content);
    const lh = Buffer.alloc(30);
    lh.writeUInt32LE(0x04034b50, 0);
    lh.writeUInt16LE(20, 4);
    lh.writeUInt32LE(dataBuf.length, 18);
    lh.writeUInt32LE(dataBuf.length, 22);
    lh.writeUInt16LE(nameBuf.length, 26);
    localParts.push(lh, nameBuf, dataBuf);

    const cd = Buffer.alloc(46);
    cd.writeUInt32LE(0x02014b50, 0);
    cd.writeUInt16LE(20, 4);
    cd.writeUInt16LE(20, 6);
    cd.writeUInt32LE(dataBuf.length, 20);
    cd.writeUInt32LE(dataBuf.length, 24);
    cd.writeUInt16LE(nameBuf.length, 28);
    cd.writeUInt32LE(offset, 42);
    cdParts.push(cd, nameBuf);

    offset += lh.length + nameBuf.length + dataBuf.length;
  }
  const cdBuf = Buffer.concat(cdParts);
  const eocd = Buffer.alloc(22);
  eocd.writeUInt32LE(0x06054b50, 0);
  eocd.writeUInt16LE(files.length, 8);
  eocd.writeUInt16LE(files.length, 10);
  eocd.writeUInt32LE(cdBuf.length, 12);
  eocd.writeUInt32LE(offset, 16);
  return new Uint8Array(Buffer.concat([...localParts, cdBuf, eocd]));
}

describe('BF-932 W2-C: Mobile PDF/ZIP Preview, 2-Row 360px Toolbar & Afar Stage 1 Proportions', () => {
  const origHost = window.bfHost;
  const origFetch = globalThis.fetch;

  beforeEach(() => {
    cleanup();
    resetTestHarness();
    mediaPreviewTextCache.clear();
    remoteDeskStore.reset();
    workspaceStore.projects = [{
      id: 1, projUid: 'p1', name: 'Demo', description: '', workspacePath: '/work/demo',
      archived: false, managerBotId: 10, stages: [], homeModulesOrder: [],
    }];
    clusterStore.nodes = [{
      deviceId: 'dev-mac', name: 'Mac Mini', osLabel: 'macOS', online: true, isPrimary: true,
      isLocal: false, rttMs: 5, deviceFormFactor: 'desktop', roleTier: ROLE_TIER.WORKSTATION,
      harnessCaps: {}, remoteControlAllowed: true,
    }];
    clusterStore.status = {
      ...clusterStore.status, role: 'FOLLOWER_SYNCED', localDeviceId: 'dev-phone', primaryDeviceId: 'dev-mac',
    };
  });

  afterEach(() => {
    cleanup();
    mockHostBridge(null);
    mockRpcTransport(null);
    globalThis.fetch = origFetch;
    window.bfHost = origHost;
    vi.restoreAllMocks();
  });

  it('extracts page count & readable text from uncompressed and FlateDecode PDF bytes and parses ZIP Central Directory', async () => {
    const plainPdf = buildMinimalPdf(['BotFlow Quarterly Report', 'Revenue +42%'], false);
    const plainSummary = await inspectPdfBytes(plainPdf);
    expect(plainSummary.validPdf).toBe(true);
    expect(plainSummary.pageCount).toBe(2);
    expect(plainSummary.text).toBe('BotFlow Quarterly Report\nRevenue +42%');
    // BF-967: 0 2x duplication & preserved line breaks between Td/Tj operators
    expect(plainSummary.text.match(/BotFlow Quarterly Report/g)).toHaveLength(1);

    const flatePdf = buildMinimalPdf(['Compressed Flate PDF Text', 'HarmonyOS Ready'], true);
    const flateSummary = await inspectPdfBytes(flatePdf);
    expect(flateSummary.validPdf).toBe(true);
    expect(flateSummary.pageCount).toBe(2);
    expect(flateSummary.text).toBe('Compressed Flate PDF Text\nHarmonyOS Ready');

    const innerZip = buildMinimalZip([{ name: 'nested/inside.txt', content: 'inner' }]);
    const zipBytes = buildMinimalZip([
      { name: 'docs/README.md', content: '# Hello BotFlow' },
      { name: 'report.pdf', content: '%PDF-1.4 mock' },
      { name: 'sub/inner.zip', content: innerZip },
    ]);
    const entries = parseZipCentralDirectory(zipBytes);
    expect(entries).toEqual([
      { name: 'docs/README.md', size: 15, isDir: false },
      { name: 'report.pdf', size: 13, isDir: false },
      { name: 'sub/inner.zip', size: innerZip.byteLength, isDir: false },
      { name: 'sub/inner.zip/nested/inside.txt', size: 5, isDir: false },
    ]);
    expect(parseZipCentralDirectory(new Uint8Array([1, 2, 3]))).toEqual([]);
  });

  it('renders readable inline PDF Document Reader (0 iframe) on Android & HarmonyOS with 401 token renewal and 1-tap system reader CTA', async () => {
    const pdfBytes = buildMinimalPdf(['Android HarmonyOS PDF Content', 'Line Two'], true);
    const shareSpy = vi.fn().mockResolvedValue({ ok: true });
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'harmonyos',
      apiBaseUrl: 'http://192.168.50.7:41688',
      wsUrl: 'ws://192.168.50.7:41688/ws',
      authToken: 'tok_ohos',
      mobileSixBridges: { shareSystem: shareSpy },
    };

    let fetchCount = 0;
    vi.stubGlobal('fetch', vi.fn(async (input: RequestInfo | URL, init?: RequestInit) => {
      const url = String(input);
      if (url.includes('/rpc')) {
        return new Response(JSON.stringify({ ok: true, result: { token: 'fresh_pdf', url: '/file/fresh_pdf' } }), { status: 200 });
      }
      fetchCount += 1;
      if (fetchCount === 1) return new Response('expired', { status: 401 });
      return new Response(pdfBytes.slice(), { status: 200, headers: { 'content-type': 'application/pdf' } });
    }));

    const view = render(MediaPreviewTab, {
      file: {
        path: '/work/demo/spec.pdf',
        name: 'spec.pdf',
        kind: 'pdf',
        url: 'http://192.168.50.7:41688/file/stale_pdf',
        mimeType: 'application/pdf',
        deviceId: 'dev-mac',
      },
      projId: 1,
    });

    const reader = await screen.findByTestId('media-preview-pdf-reader');
    expect(screen.queryByTestId('media-preview-pdf')).toBeNull();
    expect(reader.textContent).toContain('spec.pdf');
    expect(reader.textContent).toContain('2');
    expect(screen.getByTestId('media-preview-pdf-text').textContent).toContain('Android HarmonyOS PDF Content');
    expect(fetchCount).toBe(2);

    await fireEvent.click(screen.getByTestId('media-preview-pdf-open-system-btn'));
    await waitFor(() => {
      expect(shareSpy).toHaveBeenCalledWith(expect.objectContaining({ kind: 'file', title: 'spec.pdf' }));
    });
    view.unmount();
  });

  it('preflights iOS/Desktop PDF with bounded renewal before rendering native iframe and lists ZIP entries when URL is fetchable', async () => {
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'ios',
      apiBaseUrl: 'http://192.168.50.7:41688',
      wsUrl: 'ws://192.168.50.7:41688/ws',
      authToken: 'tok_ios',
    };
    const headUrls: string[] = [];
    const zipBytes = buildMinimalZip([{ name: 'manifest.json', content: '{"ok":true}' }]);

    vi.stubGlobal('fetch', vi.fn(async (input: RequestInfo | URL, init?: RequestInit) => {
      const url = String(input);
      const method = (init?.method ?? 'GET').toUpperCase();
      if (url.includes('/rpc')) {
        return new Response(JSON.stringify({ ok: true, result: { token: 'ios_pdf_2', url: '/file/ios_pdf_2' } }), { status: 200 });
      }
      if (method === 'HEAD') {
        headUrls.push(url);
        if (url.includes('ios_pdf_1')) return new Response('preview token invalid or expired', { status: 403 });
        return new Response('', { status: 200 });
      }
      return new Response(zipBytes.slice(), { status: 200 });
    }));

    const pdfView = render(MediaPreviewTab, {
      file: {
        path: '/work/demo/guide.pdf',
        name: 'guide.pdf',
        kind: 'pdf',
        url: 'http://192.168.50.7:41688/file/ios_pdf_1',
        mimeType: 'application/pdf',
        deviceId: 'dev-mac',
      },
      projId: 1,
    });

    const iframe = await screen.findByTestId('media-preview-pdf') as HTMLIFrameElement;
    expect(headUrls).toHaveLength(2);
    expect(iframe.getAttribute('src')).toContain('/file/ios_pdf_2#navpanes=0&view=FitH');
    expect(screen.queryByTestId('media-preview-pdf-reader')).toBeNull();
    pdfView.unmount();

    // BF-970 / BF-982: Cross-origin mobile ZIP with empty url='' mints preview token & renders nested tree
    const zipView = render(MediaPreviewTab, {
      file: {
        path: '/work/demo/bundle.zip',
        name: 'bundle.zip',
        kind: 'external',
        url: '',
        mimeType: 'application/zip',
        deviceId: 'dev-mac',
      },
      projId: 1,
    });

    const list = await screen.findByTestId('media-preview-zip-entries');
    expect(list.textContent).toContain('manifest.json');
    expect(list.textContent).toContain('11 B');
    zipView.unmount();
  });

  it('keeps Stage 1 [全屏] button visible even while connecting and enforces 2-row 360px preview toolbar & Afar Stage 1 portrait CSS proportions', async () => {
    const mpCss = fs.readFileSync(
      path.resolve(__dirname, '../components/workbench/workbench/media_preview_tab.css'),
      'utf8',
    );
    expect(mpCss).toMatch(/@media\s*\(max-width:\s*640px\)/);
    expect(mpCss).toMatch(/@media\s*\(max-width:\s*1180px\)/);
    expect(mpCss).toContain('@container bf-mp (max-width: 560px)');
    expect(mpCss).toContain('.bf-mp-top');
    expect(mpCss).toContain('flex-wrap: wrap');
    expect(mpCss).not.toMatch(/backdrop-filter/i);

    const afarCss = fs.readFileSync(
      path.resolve(__dirname, '../components/workbench/workbench/afar_stage.css'),
      'utf8',
    );
    expect(afarCss).toContain('var(--ph-scrim-bg');
    expect(afarCss).toContain('width: min(92vw, 420px)');
    expect(afarCss).toContain('height: min(56dvh, 380px)');
    expect(afarCss).toContain('max-height: 60dvh');

    // Simulate Stage 1 connecting state (transport='escalating_afar') -> [全屏] button MUST still be visible!
    remoteDeskStore.state = {
      ...remoteDeskStore.state,
      targetDeviceId: 'dev-mac',
      hostDeviceName: 'Mac Mini',
      transport: 'escalating_afar',
      presentation: 'mini_centered',
      afarState: 'starting',
    };

    const view = render(AfarRemoteHost);
    await tick();

    const fsBtn = screen.getByTestId('afar-hud-presentation-toggle');
    expect(fsBtn).toBeTruthy();
    expect(fsBtn.textContent).toContain('全屏');
    expect(screen.getByTestId('afar-remote-host').querySelector('.afar-stage-frame')?.getAttribute('data-overlay-phase')).toBe('connecting');
    view.unmount();
  });
});
