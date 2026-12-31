import {
  clamp, PortalSplashEngine, SPLASH_CAST, SPLASH_EXIT_SAFETY_TIMEOUT_MS,
  type PortalActorSnapshot, type PortalSide, type PortalSplashSnapshot,
} from './portal_splash_engine';

interface SplashPalette { readonly bg: string; readonly hole: string; readonly depth: string; readonly rim: string; readonly ao: string; readonly shadow: string; readonly ink: string; }
interface BootSplashWindow extends Window { __bfBootSplashExit?: (() => void) | null; }
const LIGHT_PALETTE: SplashPalette = { bg: '#f8f9fa', hole: '#000000', depth: '#0c0d11', rim: 'rgba(0, 0, 0, 0.28)', ao: 'rgba(0, 0, 0, 0.14)', shadow: 'rgba(0, 0, 0, 0.24)', ink: '#6B7079' };
const DARK_PALETTE: SplashPalette = { bg: '#0d0d0d', hole: '#000000', depth: '#0c0d11', rim: 'rgba(255, 255, 255, 0.16)', ao: 'rgba(0, 0, 0, 0.42)', shadow: 'rgba(0, 0, 0, 0.52)', ink: '#9A9EA9' };

export interface BootSplashRunnerHandle {
  readonly triggerExit: () => void;
  readonly destroy: (removeSplash?: boolean) => void;
  readonly isDestroyed: () => boolean;
}

function resolvePalette(doc: Document): SplashPalette {
  const theme = doc.documentElement?.getAttribute('data-theme');
  if (theme === 'dark') return DARK_PALETTE;
  if (theme === 'light') return LIGHT_PALETTE;
  return typeof window !== 'undefined' && window.matchMedia?.('(prefers-color-scheme: dark)').matches ? DARK_PALETTE : LIGHT_PALETTE;
}

function drawSlit(ctx: CanvasRenderingContext2D, x: number, y: number, s: number, prog: number, side: PortalSide, pal: SplashPalette, fade: number): void {
  const p = clamp(prog, 0, 2);
  if (p <= 0.005) return;
  const rx = Math.max(0.5, s * 0.13 * p);
  const ry = Math.max(0.5, s * 0.64 * p);
  const a0 = side === 'left' ? -Math.PI / 2 : Math.PI / 2;
  const a1 = side === 'left' ? Math.PI / 2 : (Math.PI * 3) / 2;
  ctx.save();
  ctx.globalAlpha = fade;
  // Soft outer monochrome AO halo
  ctx.beginPath();
  ctx.ellipse(x, y, rx + 2.2, ry + 2.2, 0, a0, a1, false);
  ctx.strokeStyle = pal.ao;
  ctx.lineWidth = 3;
  ctx.stroke();
  // Elliptical radial obsidian void fill (unit-circle radial gradient scaled to rx x ry)
  ctx.save();
  ctx.translate(x, y);
  ctx.scale(rx, ry);
  ctx.beginPath();
  ctx.arc(0, 0, 1, a0, a1, false);
  ctx.closePath();
  let fill: string | CanvasGradient = pal.hole;
  if (typeof ctx.createRadialGradient === 'function') {
    const grad = ctx.createRadialGradient(side === 'left' ? -0.18 : 0.18, 0, 0.08, 0, 0, 1);
    grad.addColorStop(0, pal.hole);
    grad.addColorStop(0.68, pal.hole);
    grad.addColorStop(1, pal.depth);
    fill = grad;
  }
  ctx.fillStyle = fill;
  ctx.shadowColor = pal.shadow;
  ctx.shadowBlur = 5;
  ctx.fill();
  ctx.restore();
  // Crisp monochrome inner rim (unscaled stroke)
  ctx.beginPath();
  ctx.ellipse(x, y, rx, ry, 0, a0, a1, false);
  ctx.closePath();
  ctx.strokeStyle = pal.rim;
  ctx.lineWidth = 1.2;
  ctx.stroke();
  ctx.restore();
}

function drawActor(ctx: CanvasRenderingContext2D, a: PortalActorSnapshot, snap: PortalSplashSnapshot, imgs: ReadonlyArray<HTMLImageElement | null>): void {
  const img = imgs[a.castIdx];
  if (!img || !img.complete || img.naturalWidth <= 0) return;
  const { layout, fade } = snap;
  const s = layout.botSize;
  if (a.clip === null) {
    const al = 0.16 * Math.max(0, 1 - a.up / (s * 0.8)) * fade;
    if (al > 0.004) {
      ctx.save();
      ctx.fillStyle = `rgba(0, 0, 0, ${al.toFixed(3)})`;
      ctx.beginPath();
      ctx.ellipse(a.x, layout.groundY + 1.5, s * 0.36 * (1 - Math.min(0.5, a.up / s)), s * 0.06, 0, 0, Math.PI * 2);
      ctx.fill();
      ctx.restore();
    }
  }
  ctx.save();
  if (a.clip === 'left') {
    ctx.beginPath();
    ctx.rect(layout.leftPortalX, 0, layout.width - layout.leftPortalX, layout.height);
    ctx.clip();
  } else if (a.clip === 'right') {
    ctx.beginPath();
    ctx.rect(0, 0, layout.rightPortalX, layout.height);
    ctx.clip();
  }
  ctx.globalAlpha = fade;
  ctx.translate(a.x, layout.groundY - a.up);
  ctx.rotate(a.rot);
  ctx.scale(a.sxEff, a.syEff);
  ctx.drawImage(img, -0.5 * s, -0.94 * s, s, s);
  ctx.restore();
}

function renderFrame(ctx: CanvasRenderingContext2D, snap: PortalSplashSnapshot, pal: SplashPalette, imgs: ReadonlyArray<HTMLImageElement | null>): void {
  const { layout, fade } = snap;
  ctx.clearRect(0, 0, layout.width, layout.height);
  ctx.fillStyle = pal.bg;
  ctx.globalAlpha = fade;
  ctx.fillRect(0, 0, layout.width, layout.height);
  drawSlit(ctx, layout.leftPortalX, layout.slitY, layout.botSize, snap.leftPortal, 'left', pal, fade);
  drawSlit(ctx, layout.rightPortalX, layout.slitY, layout.botSize, snap.rightPortal, 'right', pal, fade);
  for (const a of snap.actors) drawActor(ctx, a, snap, imgs);
  ctx.save();
  ctx.globalAlpha = 0.5 * fade;
  ctx.fillStyle = pal.ink;
  ctx.textAlign = 'center';
  ctx.textBaseline = 'middle';
  ctx.font = `600 ${layout.wordmarkFontSize}px -apple-system, BlinkMacSystemFont, "Segoe UI", Inter, Roboto, sans-serif`;
  ctx.fillText('BotFlow', layout.width / 2, layout.wordmarkY);
  ctx.restore();
}

export function mountBootSplashRunner(doc: Document = document): BootSplashRunnerHandle | null {
  const splash = doc.getElementById('bf-boot-splash');
  const canvas = doc.getElementById('bf-boot-canvas') as HTMLCanvasElement | null;
  if (!splash || !canvas) return null;
  let ctx: CanvasRenderingContext2D | null = null;
  try { ctx = canvas.getContext('2d'); } catch (err) { void err; }
  if (!ctx) return null;
  const ctx2d = ctx;
  const win = (doc.defaultView ?? (typeof window !== 'undefined' ? window : null)) as BootSplashWindow | null;
  const reduceMotion = Boolean(win?.matchMedia?.('(prefers-reduced-motion: reduce)').matches);
  const readSize = () => ({ w: Math.max(1, splash.clientWidth || win?.innerWidth || 390), h: Math.max(1, splash.clientHeight || win?.innerHeight || 844) });
  let size = readSize();
  let destroyed = false;
  let rafId: number | null = null;
  let safetyTimer: ReturnType<typeof setTimeout> | null = null;
  let lastTs = 0;
  let engine: PortalSplashEngine | null = new PortalSplashEngine(size.w, size.h, reduceMotion);
  const imgs: Array<HTMLImageElement | null> = SPLASH_CAST.map((_, i) => (typeof Image === 'undefined' ? null : Object.assign(new Image(), { decoding: i < 2 ? 'sync' : 'async' })));

  const syncScale = (): void => {
    size = readSize();
    const dpr = clamp(win?.devicePixelRatio || 1, 1, 2);
    canvas.width = Math.round(size.w * dpr);
    canvas.height = Math.round(size.h * dpr);
    ctx2d.setTransform(dpr, 0, 0, dpr, 0, 0);
    engine?.resize(size.w, size.h);
  };
  const stopRaf = (): void => {
    if (rafId !== null && win) win.cancelAnimationFrame(rafId);
    rafId = null;
    lastTs = 0;
  };
  const paint = (dtMs: number): void => {
    if (destroyed || !engine) return;
    const snap = engine.advance(dtMs);
    renderFrame(ctx2d, snap, resolvePalette(doc), imgs);
    if (!splash.hasAttribute('data-canvas-ready')) splash.setAttribute('data-canvas-ready', '1');
    if (snap.completed) destroy(true);
    else if (!snap.hasActiveAnimation) stopRaf();
  };
  const tick = (ts: number): void => {
    rafId = null;
    if (destroyed || !engine || doc.hidden) return;
    const dt = lastTs > 0 ? ts - lastTs : 16;
    lastTs = ts;
    paint(dt);
    if (!destroyed && engine && engine.getSnapshot().hasActiveAnimation && !doc.hidden && win) rafId = win.requestAnimationFrame(tick);
  };
  const startRaf = (): void => {
    if (destroyed || !engine || rafId !== null || doc.hidden || !win || !engine.getSnapshot().hasActiveAnimation) return;
    lastTs = 0;
    rafId = win.requestAnimationFrame(tick);
  };
  const onVis = (): void => (doc.hidden ? stopRaf() : startRaf());
  const onResize = (): void => { syncScale(); if (!destroyed && engine) paint(0); };
  const resizeObs = typeof ResizeObserver !== 'undefined' ? new ResizeObserver(onResize) : null;
  resizeObs?.observe(splash);
  win?.addEventListener('resize', onResize);
  doc.addEventListener('visibilitychange', onVis);

  const destroy = (removeSplash = false): void => {
    if (destroyed) return;
    destroyed = true;
    stopRaf();
    if (safetyTimer !== null) { clearTimeout(safetyTimer); safetyTimer = null; }
    resizeObs?.disconnect();
    win?.removeEventListener('resize', onResize);
    doc.removeEventListener('visibilitychange', onVis);
    if (win && win.__bfBootSplashExit === triggerExit) win.__bfBootSplashExit = null;
    for (const img of imgs) if (img) img.onload = null;
    imgs.length = 0;
    engine = null;
    if (removeSplash) splash.remove();
  };
  const triggerExit = (): void => {
    if (destroyed || !engine) return;
    engine.triggerExit();
    if (safetyTimer === null) safetyTimer = setTimeout(() => destroy(true), SPLASH_EXIT_SAFETY_TIMEOUT_MS);
    if (doc.hidden) destroy(true);
    else startRaf();
  };
  for (let i = 0; i < imgs.length; i += 1) {
    const img = imgs[i];
    if (!img) continue;
    img.onload = () => {
      if (!destroyed && engine) paint(0);
    };
    img.src = SPLASH_CAST[i]!.asset;
  }
  if (win) win.__bfBootSplashExit = triggerExit;
  syncScale();
  paint(0);
  startRaf();
  return { triggerExit, destroy, isDestroyed: () => destroyed };
}

if (typeof document !== 'undefined' && document.getElementById('bf-boot-splash')) mountBootSplashRunner(document);
