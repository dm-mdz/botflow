// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { hostBridge } from '../app/host_platform_adapter';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { routerStore } from '../bindings/router.svelte';
import ComposerAttachmentsBar from '../components/chat/ComposerAttachmentsBar.svelte';
import type { MsgAttachmentView } from '../components/chat/composer_attachments';
import MediaPreviewTab from '../components/workbench/workbench/MediaPreviewTab.svelte';
import {
  ensureUtf8TextMime,
  mediaPreviewTextCache,
} from '../components/workbench/workbench/media_preview_fetch';
import { BACK_PRIORITY, registerCompactBackHandler } from '../shells/compact/compact_back_stack';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

function makeUtf8Response(text: string, contentType: string): Response {
  const bytes = new TextEncoder().encode(text);
  return {
    ok: true,
    status: 200,
    headers: new Headers({ 'Content-Type': contentType }),
    arrayBuffer: async () => bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength),
    // Simulate a broken Latin-1 .text() fallback to prove probePreviewOnce ALWAYS decodes raw bytes via TextDecoder('utf-8')
    text: async () => Array.from(bytes, (b) => String.fromCharCode(b)).join(''),
  } as unknown as Response;
}

describe('BF-1166 (#1499): .md/.txt/.json UTF-8 decoding & standalone fullscreen rendered Markdown preview', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    mediaPreviewTextCache.clear();
    mediaPreviewStore.clearWorkbenchFile();
    routerStore.openWorkbenchTab('library');
    mockHostBridge({
      apiBaseUrl: 'http://127.0.0.1:41688',
      formFactor: 'phone',
      nativePreviewWebView: { open: vi.fn(), close: vi.fn() } as never,
    });
  });

  afterEach(() => {
    cleanup();
    mediaPreviewTextCache.clear();
    mediaPreviewStore.clearWorkbenchFile();
    mockHostBridge(null);
    mockRpcTransport(null);
    vi.restoreAllMocks();
    vi.unstubAllGlobals();
  });

  it('ensureUtf8TextMime appends charset=utf-8 to text/*, application/json, application/xml without duplicating existing charset', () => {
    expect(ensureUtf8TextMime('text/markdown')).toBe('text/markdown; charset=utf-8');
    expect(ensureUtf8TextMime('text/plain')).toBe('text/plain; charset=utf-8');
    expect(ensureUtf8TextMime('application/json')).toBe('application/json; charset=utf-8');
    expect(ensureUtf8TextMime('application/xml')).toBe('application/xml; charset=utf-8');
    expect(ensureUtf8TextMime('text/markdown; charset=utf-8')).toBe('text/markdown; charset=utf-8');
    expect(ensureUtf8TextMime('text/plain; charset=UTF-8')).toBe('text/plain; charset=UTF-8');
    expect(ensureUtf8TextMime('image/png')).toBe('image/png');
    expect(ensureUtf8TextMime('application/pdf')).toBe('application/pdf');
  });

  it('ComposerAttachmentsBar routes .md/.txt/.json (both CAS sha256 AND previewUrl-only) into MediaPreviewTab instead of raw onOpenNonImageUrl', async () => {
    const onOpenNonImageUrl = vi.fn();
    const items: MsgAttachmentView[] = [
      {
        id: 'att-md-url',
        name: '产品验收方案.md',
        kind: 'file',
        mime: 'text/markdown',
        size: 2048,
        previewUrl: 'https://lan.local:41688/file/tok_md_url',
      },
      {
        id: 'att-md-cas',
        name: '架构说明.md',
        kind: 'file',
        mime: 'text/markdown',
        size: 4096,
        sha256: 'a'.repeat(64),
      },
      {
        id: 'att-json-url',
        name: '配置清单.json',
        kind: 'file',
        mime: 'application/json',
        size: 512,
        previewUrl: 'https://lan.local:41688/file/tok_json_url',
      },
    ];

    render(ComposerAttachmentsBar, {
      props: {
        items,
        variant: 'bubble',
        projId: 9,
        convId: 901,
        onOpenNonImageUrl,
      },
    });

    // 1) previewUrl-only .md attachment opens MediaPreviewTab (NEVER raw onOpenNonImageUrl)
    await fireEvent.click(screen.getByTestId('msg-att-preview-att-md-url'));
    await tick();
    expect(onOpenNonImageUrl).not.toHaveBeenCalled();
    expect(routerStore.workbenchTab).toBe('preview');
    expect(mediaPreviewStore.workbenchFile?.kind).toBe('markdown');
    expect(mediaPreviewStore.workbenchFile?.name).toBe('产品验收方案.md');
    expect(mediaPreviewStore.workbenchFile?.mimeType).toBe('text/markdown');
    expect(mediaPreviewStore.workbenchFile?.url).toBe('https://lan.local:41688/file/tok_md_url');

    // 2) CAS sha256 .md attachment routes into MediaPreviewTab
    mediaPreviewStore.clearWorkbenchFile();
    routerStore.openWorkbenchTab('library');
    await fireEvent.click(screen.getByTestId('msg-att-preview-att-md-cas'));
    await tick();
    expect(onOpenNonImageUrl).not.toHaveBeenCalled();
    expect(routerStore.workbenchTab).toBe('preview');
    expect(mediaPreviewStore.workbenchFile?.kind).toBe('markdown');
    expect(mediaPreviewStore.workbenchFile?.sha256).toBe('a'.repeat(64));

    // 3) previewUrl-only .json attachment routes into MediaPreviewTab
    mediaPreviewStore.clearWorkbenchFile();
    routerStore.openWorkbenchTab('library');
    await fireEvent.click(screen.getByTestId('msg-att-preview-att-json-url'));
    await tick();
    expect(onOpenNonImageUrl).not.toHaveBeenCalled();
    expect(routerStore.workbenchTab).toBe('preview');
    expect(mediaPreviewStore.workbenchFile?.kind).toBe('code');
    expect(mediaPreviewStore.workbenchFile?.mimeType).toBe('application/json');
  });

  it('MediaPreviewTab decodes UTF-8 Chinese .md without charset header, renders headings/tables/code, and opens in-app standalone fullscreen overlay without native WebView', async () => {
    const mdSource = [
      '# 移动端附件预览测试报告',
      '',
      '| 模块 | 状态 | 说明 |',
      '| --- | --- | --- |',
      '| 中文解码 | 通过 | 零乱码 |',
      '',
      '```ts',
      'const status = "中文正常渲染";',
      '```',
    ].join('\n');

    let mintedMime = '';
    vi.stubGlobal(
      'fetch',
      vi.fn(async (input: RequestInfo | URL, init?: RequestInit) => {
        const url = typeof input === 'string' ? input : input instanceof URL ? input.toString() : input.url;
        if (url.includes('/rpc')) {
          const rawBody = typeof init?.body === 'string' ? init.body : new TextDecoder().decode(init?.body as Uint8Array);
          const parsed = JSON.parse(rawBody) as {
            method?: string;
            params?: { mime_type?: string };
          };
          if (parsed.method === 'tool.file.preview_token') {
            mintedMime = parsed.params?.mime_type ?? '';
            return { ok: true, status: 200, json: async () => ({ ok: true, result: { url: '/file/tok_utf8_md' } }) } as Response;
          }
        }
        if (url.includes('/file/tok_utf8_md')) {
          // Deliberately omit charset=utf-8 to verify byte-level UTF-8 decoding
          return makeUtf8Response(mdSource, 'text/markdown');
        }
        return { ok: false, status: 404, text: async () => 'not found' } as Response;
      }),
    );

    const z2Spy = vi.spyOn(remoteDeskStore, 'openPreviewUrl').mockResolvedValue({ ok: true });
    const openSafeSpy = vi.spyOn(hostBridge, 'openPathSafe').mockResolvedValue(undefined as never);

    render(MediaPreviewTab, {
      props: {
        file: {
          path: '',
          name: '测试报告.md',
          kind: 'markdown',
          mimeType: 'text/markdown',
          sha256: 'b'.repeat(64),
          url: '',
        },
        projId: 9,
      },
    });

    const mdRoot = await screen.findByTestId('media-preview-markdown');
    expect(mintedMime).toBe('text/markdown; charset=utf-8');
    expect(mdRoot.querySelector('h1')?.textContent).toContain('移动端附件预览测试报告');
    expect(mdRoot.querySelector('table')?.textContent).toContain('中文解码');
    expect(mdRoot.textContent).toContain('中文正常渲染');
    expect(mdRoot.textContent).not.toContain('ç§'); // 0 Latin-1 mojibake

    // Click 独立全屏预览 -> opens in-app standalone fullscreen rendered Markdown modal (NEVER raw WebView/openPathSafe!)
    await fireEvent.click(screen.getByTestId('media-preview-z2-btn'));
    await tick();
    expect(z2Spy).not.toHaveBeenCalled();
    expect(openSafeSpy).not.toHaveBeenCalled();

    const fsOverlay = screen.getByTestId('media-preview-text-fullscreen');
    const fsMd = screen.getByTestId('media-preview-fullscreen-markdown');
    const mpRoot = screen.getByTestId('workbench-media-preview');
    expect(fsOverlay).toBeTruthy();
    // QA R2 P0-1: .bf-mp-fs is portaled directly to document.body (never trapped inside container-type: inline-size .bf-mp)
    expect(fsOverlay.parentElement).toBe(document.body);
    expect(mpRoot.contains(fsOverlay)).toBe(false);
    expect(fsMd.querySelector('h1')?.textContent).toContain('移动端附件预览测试报告');
    expect(fsMd.querySelector('table')?.textContent).toContain('零乱码');

    // Close button cleanly dismisses fullscreen overlay & removes portaled DOM node from document.body
    await fireEvent.click(screen.getByTestId('media-preview-fullscreen-close'));
    await tick();
    expect(screen.queryByTestId('media-preview-text-fullscreen')).toBeNull();
    expect(document.body.querySelector('[data-testid="media-preview-text-fullscreen"]')).toBeNull();

    // QA R2 P1-1: Escape (isComposing=true) must NOT close; Escape (!isComposing) closes with preventDefault & stopPropagation
    await fireEvent.click(screen.getByTestId('media-preview-z2-btn'));
    await tick();
    expect(screen.getByTestId('media-preview-text-fullscreen')).toBeTruthy();

    const bubbleKeySpy = vi.fn();
    window.addEventListener('keydown', bubbleKeySpy, false);
    const composingEsc = new KeyboardEvent('keydown', { key: 'Escape', isComposing: true, cancelable: true, bubbles: true });
    window.dispatchEvent(composingEsc);
    await tick();
    expect(screen.getByTestId('media-preview-text-fullscreen')).toBeTruthy();

    bubbleKeySpy.mockClear();
    const escEv = new KeyboardEvent('keydown', { key: 'Escape', isComposing: false, cancelable: true, bubbles: true });
    window.dispatchEvent(escEv);
    await tick();
    expect(escEv.defaultPrevented).toBe(true);
    expect(bubbleKeySpy).not.toHaveBeenCalled();
    expect(screen.queryByTestId('media-preview-text-fullscreen')).toBeNull();
    window.removeEventListener('keydown', bubbleKeySpy, false);

    // QA R3 P1-1: pre-registered compact_back_stack (TAB_SHEET) must yield to fullscreen preview via Symbol.for('bf.lightbox.phoneBack')
    const parentCloseSpy = vi.fn(() => true);
    const unregParentBack = registerCompactBackHandler(BACK_PRIORITY.TAB_SHEET, 'compact_workbench', parentCloseSpy);
    try {
      await fireEvent.click(screen.getByTestId('media-preview-z2-btn'));
      await tick();
      expect(screen.getByTestId('media-preview-text-fullscreen')).toBeTruthy();

      const backEv1 = new CustomEvent('bf:phone-back', {
        cancelable: true,
        detail: { source: 'android_back', handled: false, layer: '' },
      });
      window.dispatchEvent(backEv1);
      await tick();
      expect(backEv1.defaultPrevented).toBe(true);
      expect(backEv1.detail.handled).toBe(true);
      expect(backEv1.detail.layer).toBe('media_preview_fullscreen');
      expect(parentCloseSpy).not.toHaveBeenCalled();
      expect(screen.queryByTestId('media-preview-text-fullscreen')).toBeNull();

      // Second bf:phone-back after fullscreen closed now reaches parent CompactWorkbenchOverlay (TAB_SHEET)
      const backEv2 = new CustomEvent('bf:phone-back', {
        cancelable: true,
        detail: { source: 'android_back', handled: false, layer: '' },
      });
      window.dispatchEvent(backEv2);
      await tick();
      expect(parentCloseSpy).toHaveBeenCalledTimes(1);
      expect(backEv2.defaultPrevented).toBe(true);
      expect(backEv2.detail.handled).toBe(true);
      expect(backEv2.detail.layer).toBe('compact_workbench');
    } finally {
      unregParentBack();
    }

    // QA R2 P0-1 unmount cleanup: portaled overlay removed from document.body when MediaPreviewTab unmounts
    await fireEvent.click(screen.getByTestId('media-preview-z2-btn'));
    await tick();
    expect(document.body.querySelector('[data-testid="media-preview-text-fullscreen"]')).toBeTruthy();
    cleanup();
    expect(document.body.querySelector('[data-testid="media-preview-text-fullscreen"]')).toBeNull();
  });

  it('QA R2 P0-2 & P1-1 CSS guards: media_preview_tab.css scopes width:100% strictly to .bf-mp-head .bf-mp-acts, preserves .bf-mp-fs-head .bf-mp-id, z-index > --z-modal, and >=36px close target', () => {
    const cssPath = path.resolve(__dirname, '../components/workbench/workbench/media_preview_tab.css');
    const css = fs.readFileSync(cssPath, 'utf8');
    // Zero unscoped `.bf-mp-acts { ... width: 100%` rules
    const unscopedActsWidth100 = /(?:^|[\n}])\s*(?:\.is-portrait\s+)?\.bf-mp-acts\s*\{[^}]*width\s*:\s*100%/m;
    expect(css).not.toMatch(unscopedActsWidth100);
    expect(css).toMatch(/\.bf-mp-head\s+\.bf-mp-acts\s*\{[^}]*width\s*:\s*100%/);
    expect(css).toMatch(/\.bf-mp-fs-head\s+\.bf-mp-acts\s*\{[^}]*width\s*:\s*auto/);
    expect(css).toMatch(/\.bf-mp-fs-head\s+\.bf-mp-id\s*\{[^}]*min-width\s*:\s*0/);
    expect(css).toMatch(/\.bf-mp-fs\s*\{[^}]*z-index\s*:\s*calc\(var\(--z-modal,\s*1000\)\s*\+\s*20\)/);
    expect(css).toMatch(/\.bf-mp-fs-close\s*\{[^}]*min-width\s*:\s*36px[^}]*min-height\s*:\s*36px/s);
    expect(css).toMatch(/\.bf-mp-fs-close\s*\{[^}]*touch-action\s*:\s*manipulation/s);
    // Zero hardcoded hex colors
    expect(css).not.toMatch(/#[0-9a-fA-F]{3,8}\b/);
  });

  it('MediaPreviewTab decodes UTF-8 Chinese .txt and .json cleanly with zero mojibake via both fetch and nativeHttpRequest bodyBase64', async () => {
    const txtSample = '第一行：鸿蒙与iOS中文日志\n第二行：无乱码验收通过';
    const jsonSample = JSON.stringify({ title: '中文配置项', status: '已完成', items: ['甲', '乙'] }, null, 2);

    vi.stubGlobal(
      'fetch',
      vi.fn(async (input: RequestInfo | URL) => {
        const url = typeof input === 'string' ? input : input instanceof URL ? input.toString() : input.url;
        if (url.includes('sample.txt')) return makeUtf8Response(txtSample, 'text/plain');
        if (url.includes('sample.json')) return makeUtf8Response(jsonSample, 'application/json');
        return { ok: false, status: 404, text: async () => 'not found' } as Response;
      }),
    );

    const txtView = render(MediaPreviewTab, {
      props: {
        file: {
          path: '',
          name: '日志.txt',
          kind: 'text',
          mimeType: 'text/plain',
          url: 'http://127.0.0.1:41688/file/sample.txt',
        },
        projId: 9,
      },
    });
    const txtCode = await screen.findByTestId('media-preview-code');
    expect(txtCode.textContent).toContain('鸿蒙与iOS中文日志');
    expect(txtCode.textContent).toContain('无乱码验收通过');
    txtView.unmount();

    // Native bridge bodyBase64 UTF-8 path on touch tablet/mobile host
    const jsonBytes = new TextEncoder().encode(jsonSample);
    const jsonB64 = btoa(Array.from(jsonBytes, (b) => String.fromCharCode(b)).join(''));
    mockHostBridge({
      apiBaseUrl: 'http://127.0.0.1:41688',
      formFactor: 'tablet',
      hostPlatform: 'ipad',
      nativeHttpRequest: vi.fn(async () => ({
        ok: true,
        status: 200,
        bodyBase64: jsonB64,
        bodyText: 'GARBLED_FALLBACK_MUST_NOT_BE_USED',
      })) as never,
    });

    const jsonView = render(MediaPreviewTab, {
      props: {
        file: {
          path: '',
          name: '配置.json',
          kind: 'code',
          mimeType: 'application/json',
          url: 'http://127.0.0.1:41688/file/sample.json',
        },
        projId: 9,
      },
    });
    const jsonCode = await screen.findByTestId('media-preview-code');
    expect(jsonCode.textContent).toContain('中文配置项');
    expect(jsonCode.textContent).toContain('已完成');
    expect(jsonCode.textContent).not.toContain('GARBLED_FALLBACK_MUST_NOT_BE_USED');
    jsonView.unmount();

    // QA R2 P2: malformed bodyBase64 falls back safely to resp.bodyText without throwing
    mediaPreviewTextCache.clear();
    mockHostBridge({
      apiBaseUrl: 'http://127.0.0.1:41688',
      formFactor: 'tablet',
      hostPlatform: 'ipad',
      nativeHttpRequest: vi.fn(async () => ({
        ok: true,
        status: 200,
        bodyBase64: '%%%malformed-base64!!!',
        bodyText: '安全降级中文文本',
      })) as never,
    });
    const fallbackView = render(MediaPreviewTab, {
      props: {
        file: {
          path: '',
          name: '降级测试.txt',
          kind: 'text',
          mimeType: 'text/plain',
          url: 'http://127.0.0.1:41688/file/bad_b64.txt',
        },
        projId: 9,
      },
    });
    const fbCode = await screen.findByTestId('media-preview-code');
    expect(fbCode.textContent).toContain('安全降级中文文本');
    fallbackView.unmount();
  });
});
