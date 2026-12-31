import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import {
  BOOT_SPLASH_EXIT_MS,
  BOOT_SPLASH_FALLBACK_MS,
  claimBootSplashReadinessGate,
  dismissBootSplash,
  evaluateBootSplashReadiness,
} from '../lib/boot_splash';
import { mountBootSplashRunner } from '../lib/boot_splash_runner';
import {
  computePortalSplashLayout,
  PortalSplashEngine,
  SPLASH_CAST,
  SPLASH_EXIT_DURATION_MS,
  SPLASH_EXIT_SAFETY_TIMEOUT_MS,
  SPLASH_MAX_QUEUE,
} from '../lib/portal_splash_engine';
import ActivityRailBrandBtn from '../shells/wide/sidebar/ActivityRailBrandBtn.svelte';
import type { RailLeadSlide } from '../shells/wide/sidebar/rail_items';

const UI_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../..');
const SRC_ROOT = path.join(UI_ROOT, 'src');

function readUiText(relPath: string): string {
  return fs.readFileSync(path.join(UI_ROOT, relPath), 'utf8');
}

function readUiBytes(relPath: string): Uint8Array {
  return fs.readFileSync(path.join(UI_ROOT, relPath));
}

function makeFakeCanvasCtx(): CanvasRenderingContext2D {
  return {
    save: vi.fn(),
    restore: vi.fn(),
    clearRect: vi.fn(),
    fillRect: vi.fn(),
    beginPath: vi.fn(),
    closePath: vi.fn(),
    ellipse: vi.fn(),
    arc: vi.fn(),
    rect: vi.fn(),
    roundRect: vi.fn(),
    clip: vi.fn(),
    fill: vi.fn(),
    stroke: vi.fn(),
    translate: vi.fn(),
    rotate: vi.fn(),
    scale: vi.fn(),
    drawImage: vi.fn(),
    fillText: vi.fn(),
    setTransform: vi.fn(),
    globalAlpha: 1,
    fillStyle: '',
    strokeStyle: '',
    lineWidth: 1,
    font: '',
    textAlign: 'center',
    textBaseline: 'middle',
  } as unknown as CanvasRenderingContext2D;
}

function makeLeadSlides(): RailLeadSlide[] {
  return [
    {
      projId: 1,
      projName: 'Alpha',
      bot: {
        id: 101,
        projId: 1,
        groupId: null,
        roleId: null,
        role: 'director',
        name: 'Lead-A',
        vendor: 'claude',
        model: 'claude-sonnet-4-6',
        reasoningTier: 'medium',
        permMode: 'default',
        isManager: true,
        execDeviceId: '',
        sortOrder: 0,
        pinned: false,
        hidden: false,
        handoffSummary: '',
        handoffSummaryEnabled: true,
        bindEpoch: 1,
        extraDirs: [],
      },
      status: 'idle',
      statusLabel: '空闲',
      statusTitle: '空闲',
    },
    {
      projId: 2,
      projName: 'Beta',
      bot: {
        id: 102,
        projId: 2,
        groupId: null,
        roleId: null,
        role: 'director',
        name: 'Lead-B',
        vendor: 'codex',
        model: 'gpt-5',
        reasoningTier: 'medium',
        permMode: 'default',
        isManager: true,
        execDeviceId: '',
        sortOrder: 0,
        pinned: false,
        hidden: false,
        handoffSummary: '',
        handoffSummaryEnabled: true,
        bindEpoch: 1,
        extraDirs: [],
      },
      status: 'idle',
      statusLabel: '执行中',
      statusTitle: '执行中',
    },
  ];
}

describe('BF-837 (S1229-023528): Classic Plush Portal Splash restored & blurry .bf-splash-glow removed', () => {
  afterEach(() => {
    cleanup();
    document.getElementById('bf-boot-splash')?.remove();
    Object.defineProperty(document, 'hidden', { value: false, configurable: true });
    Object.defineProperty(document, 'visibilityState', { value: 'visible', configurable: true });
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('restores portal_splash_engine, boot_splash_runner & all 7 b0..b6.webp assets, removes .bf-splash-glow, and preserves LaunchScreen bg, anti-zoom & CSP', () => {
    expect(fs.existsSync(path.join(SRC_ROOT, 'lib/portal_splash_engine.ts'))).toBe(true);
    expect(fs.existsSync(path.join(SRC_ROOT, 'lib/boot_splash_runner.ts'))).toBe(true);
    expect(SPLASH_CAST).toHaveLength(7);
    for (let i = 0; i < 7; i += 1) {
      const bytes = readUiBytes(`public/splash/b${i}.webp`);
      expect(bytes.byteLength).toBeGreaterThan(10_000);
      const riff = String.fromCharCode(bytes[0]!, bytes[1]!, bytes[2]!, bytes[3]!);
      const webp = String.fromCharCode(bytes[8]!, bytes[9]!, bytes[10]!, bytes[11]!);
      expect(riff).toBe('RIFF');
      expect(webp).toBe('WEBP');
    }

    const html = readUiText('index.html');
    expect(html).toContain('rel="preload" as="image" href="./splash/b0.webp"');
    expect(html).toContain('rel="preload" as="image" href="./splash/b1.webp"');
    expect(html).toContain('id="bf-boot-canvas"');
    expect(html).toContain('class="bf-splash-canvas"');
    expect(html).not.toContain('bf-splash-glow');
    expect(html).not.toContain('bf-splash-breathe');
    expect(html).not.toContain('bf-splash-orb');
    expect(html).not.toContain('bf-splash-logo');
    expect(html).not.toContain('bf-splash-wordmark');
    expect(html).not.toContain('#F18A43');
    expect(html).not.toContain('drop-shadow');
    expect(html).not.toContain('backdrop-filter');
    expect(html).toContain("script-src 'self'");
    expect(html).not.toMatch(/<script[^>]*>[^<\s]/);
    expect(html).toContain('user-scalable=no, viewport-fit=cover');
    expect(html).toContain('--bf-boot-bg-light: #f8f9fa');
    expect(html).toContain('--bf-boot-bg-dark: #0d0d0d');

    const splashDivIdx = html.indexOf('id="bf-boot-splash"');
    const runnerIdx = html.indexOf('<script src="./boot-splash.js"></script>');
    const mainIdx = html.indexOf('/src/app/main.ts');
    expect(html).not.toContain('/src/lib/boot_splash_runner.ts');
    expect(runnerIdx).toBeGreaterThan(splashDivIdx);
    expect(mainIdx).toBeGreaterThan(runnerIdx);

    const runnerSrc = readUiText('src/lib/boot_splash_runner.ts');
    expect(runnerSrc).not.toContain('./boot_splash');
    expect(runnerSrc).toContain('__bfBootSplashExit');
    const bootSplashSrc = readUiText('src/lib/boot_splash.ts');
    expect(bootSplashSrc).toContain('registerBootSplashExitHook');
    expect(bootSplashSrc).toContain('__bfBootSplashExit');
    expect(BOOT_SPLASH_EXIT_MS).toBe(240);

    const viteCfg = readUiText('vite.config.ts');
    expect(viteCfg).toContain('boot-splash.js');
    expect(viteCfg).toContain('generateBundle');
    expect(viteCfg).toContain('configureServer');
  });

  it('PortalSplashEngine reproduces classic geometry, easeBack overshoot, squeeze, hop, jostle & 4th-bot depart', () => {
    const narrow = computePortalSplashLayout(280, 500);
    expect(narrow.botSize).toBeCloseTo(46.2, 1);
    expect(narrow.groundY).toBeCloseTo(280, 1);
    expect(narrow.slotXs).toHaveLength(SPLASH_MAX_QUEUE);
    expect(narrow.leftPortalX).toBeLessThan(narrow.slotXs[0]!);
    expect(narrow.rightPortalX).toBeGreaterThan(narrow.slotXs[2]!);

    const engine = new PortalSplashEngine(390, 844, false);
    // BF-961: symmetric portals + visible center plushie already seeded at t=0ms (0 lonely half-slit!)
    const t0 = engine.getSnapshot();
    expect(t0.leftPortal).toBe(1);
    expect(t0.rightPortal).toBe(1);
    expect(t0.actors.some((a) => a.clip === null && Math.abs(a.x - t0.layout.slotXs[1]!) < 1)).toBe(true);
    let maxLeftPortal = 0;
    let minSqueezeSx = 1;
    let maxSqueezeSy = 1;
    let maxHopUp = 0;
    let sawJostleRot = false;
    let maxRightPortal = 0;
    let departed = 0;

    for (let i = 0; i < 650; i += 1) {
      const snap = engine.advance(16);
      if (snap.leftPortal > maxLeftPortal) maxLeftPortal = snap.leftPortal;
      if (snap.rightPortal > maxRightPortal) maxRightPortal = snap.rightPortal;
      departed = snap.departedCount;
      for (const a of snap.actors) {
        if (a.clip === 'left') {
          if (a.sx < minSqueezeSx) minSqueezeSx = a.sx;
          if (a.sy > maxSqueezeSy) maxSqueezeSy = a.sy;
        }
        if (a.up > maxHopUp) maxHopUp = a.up;
        if (Math.abs(a.rot) > 0.085) sawJostleRot = true;
      }
      expect(snap.queueSize).toBeLessThanOrEqual(SPLASH_MAX_QUEUE);
    }

    expect(maxLeftPortal).toBeGreaterThan(1.05);
    expect(minSqueezeSx).toBeLessThan(0.72);
    expect(maxSqueezeSy).toBeGreaterThan(1.12);
    expect(maxHopUp).toBeGreaterThan(12);
    expect(sawJostleRot).toBe(true);
    expect(maxRightPortal).toBeGreaterThan(1.05);
    expect(departed).toBeGreaterThanOrEqual(1);
  });

  it('PortalSplashEngine supports reduced-motion static 3-bot pose and <=240ms elastic exit collapse', () => {
    const reduced = new PortalSplashEngine(390, 844, true);
    const rSnap = reduced.getSnapshot();
    expect(rSnap.actors).toHaveLength(3);
    expect(rSnap.hasActiveAnimation).toBe(false);

    const engine = new PortalSplashEngine(390, 844, false);
    engine.advance(100);
    engine.advance(100);
    engine.triggerExit();
    expect(engine.getSnapshot().exiting).toBe(true);
    expect(SPLASH_EXIT_DURATION_MS).toBeLessThanOrEqual(190);
    expect(SPLASH_EXIT_SAFETY_TIMEOUT_MS).toBeLessThanOrEqual(210);

    let prevFade = 1;
    for (let elapsed = 0; elapsed < 220; elapsed += 38) {
      const s = engine.advance(38);
      expect(s.fade).toBeLessThanOrEqual(prevFade + 1e-6);
      prevFade = s.fade;
    }
    const done = engine.getSnapshot();
    expect(done.completed).toBe(true);
    expect(done.fade).toBe(0);
    expect(done.leftPortal).toBe(0);
    expect(done.rightPortal).toBe(0);
    expect(done.hasActiveAnimation).toBe(false);
  });

  it('preserves mobile unpaired Pair Guide readiness gate and cleans up Canvas rAF, timers & DOM within <=240ms on dismiss', () => {
    vi.useFakeTimers();
    expect(BOOT_SPLASH_FALLBACK_MS).toBe(2500);

    expect(
      evaluateBootSplashReadiness({
        mounted: true,
        controlOnly: true,
        hasAuthToken: false,
        pairGuideOpen: false,
        hasWorkspaceData: false,
        coreState: 'running',
        fallbackElapsed: false,
      }),
    ).toBe(false);
    expect(
      evaluateBootSplashReadiness({
        mounted: true,
        controlOnly: true,
        hasAuthToken: false,
        pairGuideOpen: true,
        hasWorkspaceData: false,
        coreState: 'running',
        fallbackElapsed: false,
      }),
    ).toBe(true);

    let nextRafId = 1;
    const activeRafs = new Map<number, FrameRequestCallback>();
    vi.spyOn(window, 'requestAnimationFrame').mockImplementation((cb) => {
      const id = nextRafId++;
      activeRafs.set(id, cb);
      return id;
    });
    vi.spyOn(window, 'cancelAnimationFrame').mockImplementation((id) => {
      activeRafs.delete(id);
    });

    const splash = document.createElement('div');
    splash.id = 'bf-boot-splash';
    const canvas = document.createElement('canvas');
    canvas.id = 'bf-boot-canvas';
    const fakeCtx = makeFakeCanvasCtx();
    vi.spyOn(canvas, 'getContext').mockReturnValue(fakeCtx);
    splash.appendChild(canvas);
    document.body.appendChild(splash);

    const handle = mountBootSplashRunner(document);
    expect(handle).not.toBeNull();
    expect(splash.getAttribute('data-canvas-ready')).toBe('1');
    expect(typeof (window as Window & { __bfBootSplashExit?: unknown }).__bfBootSplashExit).toBe('function');
    expect(activeRafs.size).toBe(1);

    Object.defineProperty(document, 'hidden', { value: true, configurable: true });
    document.dispatchEvent(new Event('visibilitychange'));
    expect(activeRafs.size).toBe(0);

    Object.defineProperty(document, 'hidden', { value: false, configurable: true });
    document.dispatchEvent(new Event('visibilitychange'));
    expect(activeRafs.size).toBe(1);

    const releaseGate = claimBootSplashReadinessGate();
    expect(dismissBootSplash()).toBe(false);
    releaseGate();

    expect(dismissBootSplash(document)).toBe(true);
    expect(splash.classList.contains('is-hidden')).toBe(true);

    vi.advanceTimersByTime(240);
    expect(document.getElementById('bf-boot-splash')).toBeNull();
    expect(handle!.isDestroyed()).toBe(true);
    expect((window as Window & { __bfBootSplashExit?: unknown }).__bfBootSplashExit).toBeNull();
    expect(activeRafs.size).toBe(0);

    const drawCountAtDismiss = (fakeCtx.fillRect as ReturnType<typeof vi.fn>).mock.calls.length;
    vi.advanceTimersByTime(10_000);
    expect(activeRafs.size).toBe(0);
    expect((fakeCtx.fillRect as ReturnType<typeof vi.fn>).mock.calls.length).toBe(drawCountAtDismiss);
  });

  it('Item 7 P0 Permanent Guard: 0 legacy splash tokens in index.html & fresh dist/index.html, 0 roundRect vector fallback, skips undecoded actors & repaints on img.onload', () => {
    const legacyTokens = ['bf-splash-orb', 'bf-splash-logo', 'bf-splash-glow', 'bf-splash-wordmark', '#F18A43'];
    const srcHtmlPath = path.join(UI_ROOT, 'index.html');
    const srcHtml = fs.readFileSync(srcHtmlPath, 'utf8');
    for (const tok of legacyTokens) expect(srcHtml).not.toContain(tok);

    const distHtmlPath = path.join(UI_ROOT, 'dist/index.html');
    if (fs.existsSync(distHtmlPath) && fs.statSync(distHtmlPath).mtimeMs >= fs.statSync(srcHtmlPath).mtimeMs) {
      const distHtml = fs.readFileSync(distHtmlPath, 'utf8');
      for (const tok of legacyTokens) expect(distHtml).not.toContain(tok);
    }

    const runnerSrc = readUiText('src/lib/boot_splash_runner.ts');
    expect(runnerSrc).not.toContain('roundRect');
    expect(runnerSrc).toMatch(/function drawActor[\s\S]*?if\s*\(!img \|\| !img\.complete \|\| img\.naturalWidth <= 0\)\s*return;/);

    // Runtime proof: reduced-motion cold decode draws 0 vector blobs/shadows before decode, then paints real webp on onload
    const origMatchMedia = window.matchMedia;
    const origImage = globalThis.Image;
    const createdImgs: Array<{ complete: boolean; naturalWidth: number; src: string; decoding: string; onload: (() => void) | null }> = [];
    vi.stubGlobal('Image', class FakeImage {
      complete = false;
      naturalWidth = 0;
      decoding = '';
      onload: (() => void) | null = null;
      private _src = '';
      get src(): string { return this._src; }
      set src(v: string) { this._src = v; }
      constructor() { createdImgs.push(this); }
    });
    window.matchMedia = vi.fn().mockReturnValue({ matches: true }) as unknown as typeof window.matchMedia;

    try {
      const splash = document.createElement('div');
      splash.id = 'bf-boot-splash';
      const canvas = document.createElement('canvas');
      canvas.id = 'bf-boot-canvas';
      const fakeCtx = makeFakeCanvasCtx();
      vi.spyOn(canvas, 'getContext').mockReturnValue(fakeCtx);
      splash.appendChild(canvas);
      document.body.appendChild(splash);

      const handle = mountBootSplashRunner(document);
      expect(handle).not.toBeNull();
      expect(createdImgs).toHaveLength(SPLASH_CAST.length);
      expect((fakeCtx.roundRect as ReturnType<typeof vi.fn>).mock.calls.length).toBe(0);
      expect((fakeCtx.drawImage as ReturnType<typeof vi.fn>).mock.calls.length).toBe(0);
      expect((fakeCtx.ellipse as ReturnType<typeof vi.fn>).mock.calls.length).toBe(0);

      // Decode first image -> onload repaints immediately via drawImage (still 0 roundRect)
      for (const img of createdImgs) {
        img.complete = true;
        img.naturalWidth = 256;
      }
      createdImgs[0]!.onload?.();
      expect((fakeCtx.drawImage as ReturnType<typeof vi.fn>).mock.calls.length).toBeGreaterThanOrEqual(1);
      expect((fakeCtx.roundRect as ReturnType<typeof vi.fn>).mock.calls.length).toBe(0);

      handle!.destroy(true);
    } finally {
      window.matchMedia = origMatchMedia;
      vi.stubGlobal('Image', origImage);
    }
  });
});

describe('T1-TC-13 (P2): BF-838 4.2s brand carousel deleted; ActivityRailBrandBtn switches only on project change', () => {
  afterEach(() => {
    cleanup();
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('deletes rail_brand_carousel.ts and enforces 0 timers / 0 hover flip over 60s idle while keeping project-switch transition', async () => {
    expect(fs.existsSync(path.join(SRC_ROOT, 'shells/wide/sidebar/rail_brand_carousel.ts'))).toBe(false);
    const btnSrc = readUiText('src/shells/wide/sidebar/ActivityRailBrandBtn.svelte');
    expect(btnSrc).not.toContain('rail_brand_carousel');
    expect(btnSrc).not.toMatch(/\bsetInterval\s*\(/);

    vi.useFakeTimers();
    const view = render(ActivityRailBrandBtn, {
      leadSlides: makeLeadSlides(),
      effectiveProjId: 1,
      isHomeActive: true,
      onBrandClick: () => {},
    });
    const btn = screen.getByTestId('rail-project-avatar-btn');
    expect(btn.getAttribute('title')).toContain('Alpha');

    // Idle 60s -> 0 background auto-rotations
    await vi.advanceTimersByTimeAsync(60_000);
    expect(btn.getAttribute('title')).toContain('Alpha');
    expect(view.container.querySelector('.bf-brand-portal')).toBeNull();

    // Hover displays tooltip WITHOUT forcing slide flip
    await fireEvent.mouseEnter(btn.parentElement!);
    expect(screen.getByTestId('rail-brand-tooltip').textContent).toContain('Alpha');
    expect(btn.getAttribute('title')).toContain('Alpha');
    await fireEvent.mouseLeave(btn.parentElement!);

    // Switching effectiveProjId triggers portal transition and clears cleanly after 720ms
    await view.rerender({
      leadSlides: makeLeadSlides(),
      effectiveProjId: 2,
      isHomeActive: true,
      onBrandClick: () => {},
    });
    expect(btn.getAttribute('title')).toContain('Beta');
    expect(view.container.querySelector('.bf-brand-stage.is-switching')).toBeTruthy();
    await vi.advanceTimersByTimeAsync(720);
    expect(view.container.querySelector('.bf-brand-stage.is-switching')).toBeNull();
  });
});

describe('T1-TC-14 (P5/P6/P7): 51163d05 desktop visual parity & ModalShell desktop-only blur (mobile/tablet 0-blur)', () => {
  it('restores home_task_board semantic contrast, desktop-only ModalShell blur, 0-blur pair modal, clean vault CSS & desktop workbench pill padding', () => {
    const htbCss = readUiText('src/shells/wide/home/home_task_board.css');
    expect(htbCss).toMatch(/\.bf-htb-card\.is-review\s*\{[^}]*--color-warning-subtle/s);
    expect(htbCss).toMatch(/\.bf-htb-badge\.is-amber\s*\{[^}]*--color-warning/s);
    expect(htbCss).toMatch(/\.bf-htb-badge\.is-done\s*\{[^}]*--color-success-subtle/s);

    // ModalShell: desktop blur(6px) restored, ALL 5 mobile/tablet platforms + <=640px strictly backdrop-filter: none
    const modalSrc = readUiText('src/components/common/ModalShell.svelte');
    expect(modalSrc).toMatch(/\.bf-shell-backdrop\s*\{[^}]*backdrop-filter:\s*blur\(6px\)/s);
    for (const plat of ['android', 'ios', 'harmonyos', 'ipad', 'android_tablet']) {
      expect(modalSrc).toContain(`html[data-host-platform='${plat}']`);
    }
    expect(modalSrc).toMatch(
      /html\[data-host-platform='android_tablet'\][^}]*backdrop-filter:\s*none;\s*-webkit-backdrop-filter:\s*none;/s,
    );
    expect(modalSrc).toMatch(/@media\s*\(max-width:\s*640px\)\s*\{[\s\S]*?backdrop-filter:\s*none;/s);

    // control_only_pair_modal.css: zero blur() anywhere
    const pairCss = readUiText('src/components/modals/control_only_pair_modal.css');
    expect(pairCss).not.toMatch(/backdrop-filter:\s*blur\(/i);

    // vault_settings_pane.css: dead .bf-vsp-tabs / .bf-vsp-tab removed (preserve .bf-vsp-table)
    const vspCss = readUiText('src/components/settings/settings/vault_settings_pane.css');
    expect(vspCss).not.toMatch(/\.bf-vsp-tabs\b/);
    expect(vspCss).not.toMatch(/\.bf-vsp-tab\b/);

    // DeviceSquareCard footer level alignment & workbench_pane desktop pill padding
    const devCardSrc = readUiText('src/components/workbench/workbench/DeviceSquareCard.svelte');
    expect(devCardSrc).toMatch(/\.bf-dev-sq-foot\s*\{[^}]*margin-top:\s*auto/s);

    const wbCss = readUiText('src/components/workbench/workbench/workbench_pane.css');
    expect(wbCss).toMatch(/\.bf-wb-pill\s*\{[^}]*padding:\s*4px 14px;/s);
  });
});
