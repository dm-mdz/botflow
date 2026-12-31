import { fireEvent, render } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { mediaPreviewStore, type MediaPreviewTarget } from '../bindings/media_preview.svelte';
import SafeMarkdown from '../components/common/SafeMarkdown.svelte';
import {
  appendDownloadQuery,
  HTTP_DIRECT_DOWNLOAD_MAX_BYTES,
  savePreviewFileToHost,
} from '../components/common/local_media';
import {
  clearMarkdownBlockCache,
  parseMarkdownBlocks,
  parseMarkdownBlocksIncremental,
} from '../components/common/markdown_blocks';
import {
  getNormalizedCoreApiBaseUrl,
  isSafeImageUrl,
  sanitizeStrictHtml,
} from '../components/common/markdown_sanitize';
import {
  isDesktopRestrictedExternalImageUrl,
  routeMarkdownContainerClick,
} from '../components/common/safe_markdown_helpers';

describe('BF-848/850 Shared Contracts, M4 50MiB/+1B Save & M2 SafeMarkdown Image Routing', () => {
  const origBfHost = window.bfHost;
  const origFetch = globalThis.fetch;

  afterEach(() => {
    window.bfHost = origBfHost;
    globalThis.fetch = origFetch;
    clearMarkdownBlockCache();
    mediaPreviewStore.closeLightbox();
    mediaPreviewStore.clearWorkbenchFile();
    vi.restoreAllMocks();
  });

  it('MediaPreviewTarget supports BF-848/850 optional gallery & video metadata fields', () => {
    const slide: MediaPreviewTarget = {
      path: '/tmp/bf-fixture/clip.mp4',
      name: 'clip.mp4',
      kind: 'video',
      url: 'http://127.0.0.1:41688/file/tok_vid',
      originalUrl: 'http://127.0.0.1:41688/file/tok_vid',
      preferOriginal: true,
      posterUrl: 'data:image/jpeg;base64,AAAA',
      durationSec: 15,
      width: 1920,
      height: 1080,
      sizeBytes: 12_345_678,
    };
    const parent: MediaPreviewTarget = {
      ...slide,
      gallery: [slide],
      galleryIndex: 0,
    };
    mediaPreviewStore.openLightbox(parent);
    expect(mediaPreviewStore.lightbox?.preferOriginal).toBe(true);
    expect(mediaPreviewStore.lightbox?.gallery).toHaveLength(1);
    expect(mediaPreviewStore.lightbox?.galleryIndex).toBe(0);
    expect(mediaPreviewStore.lightbox?.posterUrl).toBe('data:image/jpeg;base64,AAAA');
    expect(mediaPreviewStore.lightbox?.durationSec).toBe(15);
    expect(mediaPreviewStore.lightbox?.width).toBe(1920);
    expect(mediaPreviewStore.lightbox?.height).toBe(1080);
    expect(mediaPreviewStore.lightbox?.sizeBytes).toBe(12_345_678);
  });

  it('M4 appendDownloadQuery preserves data:/blob: URLs untouched and strips thumb/max on HTTP file URLs', () => {
    expect(HTTP_DIRECT_DOWNLOAD_MAX_BYTES).toBe(50 * 1024 * 1024);
    const dataUrl = 'data:image/png;base64,iVBORw0KGgo=';
    const blobUrl = 'blob:http://127.0.0.1:41688/abc-123';
    expect(appendDownloadQuery(dataUrl, 'shot.png')).toBe(dataUrl);
    expect(appendDownloadQuery(blobUrl, 'shot.png')).toBe(blobUrl);

    const httpUrl = appendDownloadQuery(
      'http://127.0.0.1:41688/file/tok_1?thumb=1&max=640',
      'photo.png',
    );
    expect(httpUrl).toBe('http://127.0.0.1:41688/file/tok_1?download=1&filename=photo.png');
  });

  it('M4 savePreviewFileToHost: pre-flights >50MiB (+1B) with 0 fetch/Blob, handles 413 (0 retry) & 503 (SERVER_BUSY), and allows exact 50MiB', async () => {
    const fetchSpy = vi.fn();
    globalThis.fetch = fetchSpy as unknown as typeof fetch;
    const origCreate = URL.createObjectURL;
    const origRevoke = URL.revokeObjectURL;
    const createObjSpy = vi.fn(() => 'blob:ok');
    URL.createObjectURL = createObjSpy;
    URL.revokeObjectURL = vi.fn();
    const clickSpy = vi.spyOn(HTMLAnchorElement.prototype, 'click').mockImplementation(() => {});

    try {
      // 1) 50 MiB + 1 B pre-flight fails fast with DIRECT_DOWNLOAD_EXCEEDS_50MIB (0 fetch, 0 Blob)
      const overRes = await savePreviewFileToHost({
        tokenUrl: 'http://127.0.0.1:41688/file/huge_tok',
        fileName: 'huge.mp4',
        sizeBytes: HTTP_DIRECT_DOWNLOAD_MAX_BYTES + 1,
      });
      expect(overRes.ok).toBe(false);
      expect(overRes.errorCode).toBe('DIRECT_DOWNLOAD_EXCEEDS_50MIB');
      expect(fetchSpy).not.toHaveBeenCalled();
      expect(createObjSpy).not.toHaveBeenCalled();

      // 2) HTTP 413 fails with DIRECT_DOWNLOAD_EXCEEDS_50MIB and 0 reissueToken retry loop
      fetchSpy.mockResolvedValueOnce(new Response('too large', { status: 413 }));
      const reissue413 = vi.fn(async () => 'http://127.0.0.1:41688/file/should_not_mint');
      const res413 = await savePreviewFileToHost({
        tokenUrl: 'http://127.0.0.1:41688/file/big_tok',
        fileName: 'big.mp4',
        reissueToken: reissue413,
      });
      expect(res413.ok).toBe(false);
      expect(res413.errorCode).toBe('DIRECT_DOWNLOAD_EXCEEDS_50MIB');
      expect(reissue413).not.toHaveBeenCalled();
      expect(fetchSpy).toHaveBeenCalledTimes(1);

      // 3) HTTP 503 fails with SERVER_BUSY and 0 retry loop / 0 false ok:true
      fetchSpy.mockResolvedValueOnce(new Response('busy', { status: 503 }));
      const reissue503 = vi.fn(async () => 'http://127.0.0.1:41688/file/should_not_mint');
      const res503 = await savePreviewFileToHost({
        tokenUrl: 'http://127.0.0.1:41688/file/busy_tok',
        fileName: 'clip.mp4',
        reissueToken: reissue503,
      });
      expect(res503.ok).toBe(false);
      expect(res503.errorCode).toBe('SERVER_BUSY');
      expect(reissue503).not.toHaveBeenCalled();
      expect(fetchSpy).toHaveBeenCalledTimes(2);

      // 4) Exact 50 MiB boundary succeeds via verified non-empty Blob download
      fetchSpy.mockResolvedValueOnce(new Response(new Uint8Array([9, 8, 7]), { status: 200 }));
      const exactRes = await savePreviewFileToHost({
        tokenUrl: 'http://127.0.0.1:41688/file/exact_tok',
        fileName: 'exact.mp4',
        sizeBytes: HTTP_DIRECT_DOWNLOAD_MAX_BYTES,
      });
      expect(exactRes.ok).toBe(true);
      expect(clickSpy).toHaveBeenCalledTimes(1);

      // 5) 0-byte empty HTTP 200 body fails honestly (0 false ok:true)
      fetchSpy.mockResolvedValueOnce(new Response(new Uint8Array([]), { status: 200 }));
      const emptyRes = await savePreviewFileToHost({
        tokenUrl: 'http://127.0.0.1:41688/file/empty_tok',
        fileName: 'empty.png',
      });
      expect(emptyRes.ok).toBe(false);
      expect(emptyRes.errorCode).toBe('EMPTY_DOWNLOAD_BODY');
    } finally {
      URL.createObjectURL = origCreate;
      URL.revokeObjectURL = origRevoke;
    }
  });

  it('M4 savePreviewFileToHost routes isControlOnlyHost() (phone) to native downloadAndShareFile with data:/blob: reissueToken upgrade and honors native failure', async () => {
    const downloadSpy = vi.fn(async (_req: unknown): Promise<{ ok: boolean; error?: string }> => ({ ok: true }));
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'android',
      downloadAndShareFile: downloadSpy,
    };

    // 1) data: URL upgraded via reissueToken before native downloadAndShareFile
    const reissueSpy = vi.fn(async () => 'http://100.64.0.1:41688/file/minted_orig?thumb=1&max=640');
    const okRes = await savePreviewFileToHost({
      tokenUrl: 'data:image/jpeg;base64,/9j/4AAQ',
      fileName: 'pic.jpg',
      mimeType: 'image/jpeg',
      reissueToken: reissueSpy,
    });
    expect(okRes.ok).toBe(true);
    expect(reissueSpy).toHaveBeenCalledTimes(1);
    expect(downloadSpy).toHaveBeenCalledWith({
      url: 'http://100.64.0.1:41688/file/minted_orig?download=1&filename=pic.jpg',
      fileName: 'pic.jpg',
      mimeType: 'image/jpeg',
    });

    // 2) Un-upgradable blob: URL refuses to pass unusable blob: URI to native shell
    const blobFail = await savePreviewFileToHost({
      tokenUrl: 'blob:http://100.64.0.1:41688/local-only',
      fileName: 'unsent.png',
    });
    expect(blobFail.ok).toBe(false);
    expect(downloadSpy).toHaveBeenCalledTimes(1);

    // 3) Native bridge failure returns honest ok:false (0 false ok:true)
    downloadSpy.mockResolvedValueOnce({ ok: false, error: 'disk_full' });
    const nativeFail = await savePreviewFileToHost({
      tokenUrl: 'http://100.64.0.1:41688/file/tok_fail',
      fileName: 'pic.jpg',
    });
    expect(nativeFail.ok).toBe(false);
    expect(nativeFail.error).toBe('disk_full');
  });

  it('M2 SafeMarkdown routes /file/<tok>?thumb=1 to full-res original lightbox/onOpenImage and routes restricted external https:// images on Desktop Electron to explicit external fallback without claiming rendered image', async () => {
    // 1) Desktop Electron host
    window.bfHost = { isControlOnly: false, hostPlatform: 'desktop' };
    expect(isDesktopRestrictedExternalImageUrl('https://cdn.example.com/pic.png')).toBe(true);
    expect(isDesktopRestrictedExternalImageUrl('http://127.0.0.1:41688/file/tok_a?thumb=1&max=640')).toBe(false);

    const onOpenExternal = vi.fn();
    const onOpenImage = vi.fn();
    const md = [
      '![CoreThumb](http://127.0.0.1:41688/file/tok_abc?thumb=1&max=640)',
      '',
      '![RemotePic](https://cdn.example.com/photo.png)',
    ].join('\n');

    const { container, unmount } = render(SafeMarkdown, {
      props: { source: md, onOpenExternal, onOpenImage },
    });
    const imgs = container.querySelectorAll('img');
    expect(imgs).toHaveLength(2);

    // Clicking /file/<tok>?thumb=1&max=640 strips ?thumb=1&max=640 and opens full-res via onOpenImage
    await fireEvent.click(imgs[0]!);
    expect(onOpenImage).toHaveBeenCalledWith({
      src: 'http://127.0.0.1:41688/file/tok_abc',
      name: 'CoreThumb',
    });

    // Clicking restricted external https:// on Desktop Electron routes to explicit external fallback (NEVER onOpenImage or openLightbox!)
    onOpenImage.mockClear();
    await fireEvent.click(imgs[1]!);
    expect(onOpenImage).not.toHaveBeenCalled();
    expect(mediaPreviewStore.lightbox).toBeNull();
    expect(onOpenExternal).toHaveBeenCalledWith('https://cdn.example.com/photo.png');
    unmount();

    // 2) Desktop Electron without onOpenImage -> /file/<tok>?thumb=1 opens mediaPreviewStore.openLightbox with preferOriginal:true & stripped URL
    const r2 = render(SafeMarkdown, {
      props: { source: '![Shot](http://127.0.0.1:41688/file/tok_xyz?thumb=1&max=640)' },
    });
    await fireEvent.click(r2.container.querySelector('img')!);
    expect(mediaPreviewStore.lightbox).toMatchObject({
      kind: 'image',
      url: 'http://127.0.0.1:41688/file/tok_xyz',
      originalUrl: 'http://127.0.0.1:41688/file/tok_xyz',
      preferOriginal: true,
      name: 'Shot',
    });
    r2.unmount();

    // 3) Mobile controlOnly host -> external https:// image is allowed to open via onOpenImage (not blocked by Desktop Electron CSP)
    window.bfHost = { isControlOnly: true, hostPlatform: 'ios' };
    expect(isDesktopRestrictedExternalImageUrl('https://cdn.example.com/pic.png')).toBe(false);
    const mobileOpenImg = vi.fn();
    const r3 = render(SafeMarkdown, {
      props: { source: '![MobPic](https://cdn.example.com/pic.png)', onOpenImage: mobileOpenImg },
    });
    await fireEvent.click(r3.container.querySelector('img')!);
    expect(mobileOpenImg).toHaveBeenCalledWith({
      src: 'https://cdn.example.com/pic.png',
      name: 'MobPic',
    });
    r3.unmount();

    // 4) Static check: packages/ui/index.html CSP untouched (no https: in img-src) & SafeMarkdown.svelte has cursor: zoom-in on :global(img)
    const fsMod = await import(/* @vite-ignore */ ['node', 'fs'].join(':'));
    const pathMod = await import(/* @vite-ignore */ ['node', 'path'].join(':'));
    const cwd = (globalThis as unknown as { process: { cwd: () => string } }).process.cwd();
    const indexHtml = fsMod.readFileSync(pathMod.resolve(cwd, 'index.html'), 'utf8');
    expect(indexHtml).toContain("img-src 'self' data: blob: file: http://127.0.0.1:*;");
    const safeMdSrc = fsMod.readFileSync(pathMod.resolve(cwd, 'src/components/common/SafeMarkdown.svelte'), 'utf8');
    expect(safeMdSrc).toMatch(/\.bf-md-block\s*:global\(img\)\s*\{[^}]*cursor:\s*zoom-in/);
  });

  it('S5A-T3B-FE-02 SafeMarkdown resolves relative /file/<tok>?thumb=1 against core apiBaseUrl, falls back when empty, rejects non-http(s) base, and invalidates caches on port/host switch', async () => {
    window.bfHost = { isControlOnly: false, hostPlatform: 'desktop', apiBaseUrl: 'http://127.0.0.1:41688/' };
    const tinyPng =
      'data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=';
    const md = [
      `![InlinePng](${tinyPng})`,
      '',
      '![RelTok](/file/tok_rel_99?thumb=1&max=640)',
    ].join('\n');

    const { container, unmount } = render(SafeMarkdown, { props: { source: md } });
    const imgs = container.querySelectorAll('img');
    expect(imgs).toHaveLength(2);
    expect(imgs[0]!.getAttribute('src')).toBe(tinyPng);
    expect(imgs[1]!.getAttribute('src')).toBe('http://127.0.0.1:41688/file/tok_rel_99?thumb=1&max=640');

    // Click raster data:image/png -> opens lightbox directly
    await fireEvent.click(imgs[0]!);
    expect(mediaPreviewStore.lightbox).toMatchObject({
      kind: 'image',
      url: tinyPng,
      originalUrl: tinyPng,
      preferOriginal: true,
      name: 'InlinePng',
    });

    // Click resolved /file/<tok>?thumb=1&max=640 -> strips thumb/max & opens full-res absolute lightbox
    mediaPreviewStore.closeLightbox();
    await fireEvent.click(imgs[1]!);
    expect(mediaPreviewStore.lightbox).toMatchObject({
      kind: 'image',
      url: 'http://127.0.0.1:41688/file/tok_rel_99',
      originalUrl: 'http://127.0.0.1:41688/file/tok_rel_99',
      preferOriginal: true,
      name: 'RelTok',
    });
    unmount();

    // Port/host switch WITHOUT clearing cache must NEVER serve stale 41688 URL
    window.bfHost = { isControlOnly: false, hostPlatform: 'desktop', apiBaseUrl: 'http://127.0.0.1:49999' };
    const switchedBlocks = parseMarkdownBlocks('![RelTok](/file/tok_rel_99?thumb=1&max=640)', 'light', false);
    expect(switchedBlocks[0]?.html).toContain('http://127.0.0.1:49999/file/tok_rel_99?thumb=1&amp;max=640');
    expect(switchedBlocks[0]?.html).not.toContain('41688');

    // Incremental stream cache also invalidates on apiBaseUrl switch
    window.bfHost = { isControlOnly: false, hostPlatform: 'desktop', apiBaseUrl: 'http://127.0.0.1:41688' };
    const inc1 = parseMarkdownBlocksIncremental('stream-base-test', '![S](/file/tok_inc?thumb=1)\n\nNext', 'light', true);
    expect(inc1[0]?.html).toContain('http://127.0.0.1:41688/file/tok_inc?thumb=1');
    window.bfHost = { isControlOnly: false, hostPlatform: 'desktop', apiBaseUrl: 'http://127.0.0.1:49999' };
    const inc2 = parseMarkdownBlocksIncremental('stream-base-test', '![S](/file/tok_inc?thumb=1)\n\nNext', 'light', true);
    expect(inc2[0]?.html).toContain('http://127.0.0.1:49999/file/tok_inc?thumb=1');
    expect(inc2[0]?.html).not.toContain('41688');

    // Empty apiBaseUrl falls back cleanly to relative /file/<tok>
    window.bfHost = { isControlOnly: false, hostPlatform: 'desktop', apiBaseUrl: '' };
    const rEmpty = render(SafeMarkdown, { props: { source: '![RelEmpty](/file/tok_empty?thumb=1&max=640)' } });
    expect(rEmpty.container.querySelector('img')?.getAttribute('src')).toBe('/file/tok_empty?thumb=1&max=640');
    mediaPreviewStore.closeLightbox();
    await fireEvent.click(rEmpty.container.querySelector('img')!);
    expect(mediaPreviewStore.lightbox?.url).toBe('/file/tok_empty');
    rEmpty.unmount();

    // Non-http(s) apiBaseUrl is strictly rejected (never emitted on <img src>)
    for (const badBase of ['javascript:alert(1)', 'file:///etc/passwd', 'data:text/html,evil']) {
      window.bfHost = { isControlOnly: false, hostPlatform: 'desktop', apiBaseUrl: badBase };
      expect(getNormalizedCoreApiBaseUrl()).toBe('');
      expect(sanitizeStrictHtml('<img src="/file/tok_badbase?thumb=1">')).toContain('src="/file/tok_badbase?thumb=1"');
    }
  });

  it('S5A-T3B-FE-02 click routing & savePreviewFileToHost resolve relative /file/<tok> against core apiBaseUrl', async () => {
    window.bfHost = { isControlOnly: false, hostPlatform: 'desktop', apiBaseUrl: 'http://127.0.0.1:41699' };
    const relImg = document.createElement('img');
    relImg.setAttribute('src', '/file/tok_click_rel?thumb=1&max=640');
    relImg.setAttribute('alt', 'RelClick');
    routeMarkdownContainerClick({ target: relImg, preventDefault: vi.fn() } as unknown as MouseEvent, {
      blocks: [],
      onToggleSourceMode: vi.fn(),
      onToggleWrap: vi.fn(),
      onCopyCode: vi.fn(),
    });
    expect(mediaPreviewStore.lightbox).toMatchObject({
      kind: 'image',
      url: 'http://127.0.0.1:41699/file/tok_click_rel',
      originalUrl: 'http://127.0.0.1:41699/file/tok_click_rel',
      preferOriginal: true,
      name: 'RelClick',
    });

    // Desktop savePreviewFileToHost resolves relative /file/<tok> before fetch
    const fetchSpy = vi.fn().mockResolvedValueOnce(new Response(new Uint8Array([1, 2, 3]), { status: 200 }));
    globalThis.fetch = fetchSpy as unknown as typeof fetch;
    const origCreate = URL.createObjectURL;
    const origRevoke = URL.revokeObjectURL;
    URL.createObjectURL = vi.fn(() => 'blob:rel-save');
    URL.revokeObjectURL = vi.fn();
    vi.spyOn(HTMLAnchorElement.prototype, 'click').mockImplementation(() => {});
    try {
      const saveRes = await savePreviewFileToHost({
        tokenUrl: '/file/tok_save_rel?thumb=1&max=640',
        fileName: 'snap.png',
      });
      expect(saveRes.ok).toBe(true);
      expect(fetchSpy).toHaveBeenCalledWith(
        'http://127.0.0.1:41699/file/tok_save_rel?download=1&filename=snap.png',
        expect.objectContaining({ method: 'GET' }),
      );
    } finally {
      URL.createObjectURL = origCreate;
      URL.revokeObjectURL = origRevoke;
    }

    // Mobile savePreviewFileToHost resolves relative /file/<tok> before native downloadAndShareFile
    const downloadSpy = vi.fn(async (_req: unknown): Promise<{ ok: boolean }> => ({ ok: true }));
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'ios',
      apiBaseUrl: 'http://100.64.0.2:41699/',
      downloadAndShareFile: downloadSpy,
    };
    const mobRes = await savePreviewFileToHost({
      tokenUrl: '/file/tok_mob_rel?thumb=1',
      fileName: 'mob.png',
      mimeType: 'image/png',
    });
    expect(mobRes.ok).toBe(true);
    expect(downloadSpy).toHaveBeenCalledWith({
      url: 'http://100.64.0.2:41699/file/tok_mob_rel?download=1&filename=mob.png',
      fileName: 'mob.png',
      mimeType: 'image/png',
    });
  });

  it('S5A-T3B-FE-02 XSS guard: blocks data:image/svg+xml, data:text/html, non-base64 data:, malformed /file/ query, and ALL /file/ or data: on <a href> / non-<img> tags', () => {
    const tinyPng = 'data:image/png;base64,iVBORw0KGgo=';
    const svgData = 'data:image/svg+xml;base64,PHN2ZyBvbmxvYWQ9YWxlcnQoMSk+PC9zdmc+';
    const htmlData = 'data:text/html;base64,PHNjcmlwdD5hbGVydCgxKTwvc2NyaXB0Pg==';
    const nonB64Png = 'data:image/png,raw-not-base64';

    // Direct predicate checks
    expect(isSafeImageUrl(tinyPng)).toBe(true);
    expect(isSafeImageUrl('data:image/jpeg;base64,/9j/4AAQ')).toBe(true);
    expect(isSafeImageUrl('data:image/jpg;base64,AAAA')).toBe(true);
    expect(isSafeImageUrl('data:image/webp;base64,UklGR')).toBe(true);
    expect(isSafeImageUrl('data:image/gif;base64,R0lGODlh')).toBe(true);
    expect(isSafeImageUrl('/file/tok_abc?thumb=1&max=640')).toBe(true);
    expect(isSafeImageUrl('/file/tok_abc?bad=<script>')).toBe(false);
    expect(isSafeImageUrl('/file/tok_abc?')).toBe(false);
    expect(isSafeImageUrl(svgData)).toBe(false);
    expect(isSafeImageUrl(htmlData)).toBe(false);
    expect(isSafeImageUrl(nonB64Png)).toBe(false);

    // Sanitizer strips SVG, HTML, non-base64 data:, malformed /file/ on <img> AND strips ALL /file/ & data: on <a href> & non-<img>
    const dirty = [
      `<img alt="ok" src="${tinyPng}">`,
      `<img alt="svg" src="${svgData}">`,
      `<img alt="html" src="${htmlData}">`,
      `<img alt="raw" src="${nonB64Png}">`,
      `<img alt="badq" src="/file/tok_abc?bad=&lt;script&gt;">`,
      `<a href="/file/tok_abc?thumb=1">bad-a-file</a>`,
      `<a href="${tinyPng}">bad-a-png</a>`,
      `<a href="${svgData}">bad-a-svg</a>`,
      `<a href="${htmlData}">bad-a-html</a>`,
      `<div src="${tinyPng}" href="${tinyPng}">bad-div</div>`,
    ].join('');
    const clean = sanitizeStrictHtml(dirty);
    const wrap = document.createElement('div');
    wrap.innerHTML = clean;

    const imgs = Array.from(wrap.querySelectorAll('img'));
    expect(imgs).toHaveLength(5);
    expect(imgs[0]!.getAttribute('src')).toBe(tinyPng);
    expect(imgs[1]!.getAttribute('src')).toBeNull();
    expect(imgs[2]!.getAttribute('src')).toBeNull();
    expect(imgs[3]!.getAttribute('src')).toBeNull();
    expect(imgs[4]!.getAttribute('src')).toBeNull();

    const anchors = Array.from(wrap.querySelectorAll('a'));
    expect(anchors).toHaveLength(4);
    for (const a of anchors) {
      expect(a.getAttribute('href')).toBeNull();
      expect(a.getAttribute('src')).toBeNull();
    }

    const div = wrap.querySelector('div');
    expect(div?.getAttribute('src')).toBeNull();
    expect(div?.getAttribute('href')).toBeNull();

    // Click-router defense-in-depth: forged svg+xml <img src> must NOT open lightbox/onOpenImage
    const forgedImg = document.createElement('img');
    forgedImg.setAttribute('src', svgData);
    const onOpenImage = vi.fn();
    routeMarkdownContainerClick({ target: forgedImg, preventDefault: vi.fn() } as unknown as MouseEvent, {
      blocks: [],
      onToggleSourceMode: vi.fn(),
      onToggleWrap: vi.fn(),
      onCopyCode: vi.fn(),
      onOpenImage,
    });
    expect(onOpenImage).not.toHaveBeenCalled();
    expect(mediaPreviewStore.lightbox).toBeNull();
  });
});
