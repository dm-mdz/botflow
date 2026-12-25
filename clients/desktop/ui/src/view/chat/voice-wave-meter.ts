export type VoiceVisualPhase = 'idle' | 'listening' | 'speaking' | 'transcribing';

export type VoiceWaveBars5 = readonly [number, number, number, number, number];

export interface VoiceVisualState {
  phase: VoiceVisualPhase;
  recording: boolean;
  inFlight: number;
  commitSeq: number;
}

export interface VoiceWaveMeterOptions {
  onBars: (bars: VoiceWaveBars5) => void;
  isReducedMotion?: () => boolean;
}

export interface VoiceWaveMeterController {
  setActive(active: boolean): void;
  pushLevel(level0to100: number): void;
  destroy(): void;
}

export const MAX_INFLIGHT_SEGMENTS = 3;
export const IDLE_BARS: VoiceWaveBars5 = [0.16, 0.19, 0.22, 0.19, 0.16];
const BAR_WEIGHTS: readonly [number, number, number, number, number] = [0.54, 0.84, 1.0, 0.84, 0.54];
const FRAME_INTERVAL_MS = 16;

function defaultReducedMotion(): boolean {
  if (typeof window === 'undefined' || typeof window.matchMedia !== 'function') return false;
  return window.matchMedia('(prefers-reduced-motion: reduce)').matches;
}

function clampBar(v: number): number {
  if (!Number.isFinite(v)) return 0.16;
  return Math.max(0.1, Math.min(1.0, v));
}

export function createVoiceWaveMeter(opts: VoiceWaveMeterOptions): VoiceWaveMeterController {
  const checkReduced = opts.isReducedMotion ?? defaultReducedMotion;
  let active = false;
  let destroyed = false;
  let rafId: number | null = null;
  let lastFrameMs = 0;
  let latestLevel = 0;
  let env = 0;
  let wavePhase = 0;

  function resetToIdle(): void {
    if (rafId !== null && typeof cancelAnimationFrame === 'function') {
      cancelAnimationFrame(rafId);
    }
    rafId = null;
    lastFrameMs = 0;
    latestLevel = 0;
    env = 0;
    wavePhase = 0;
    opts.onBars(IDLE_BARS);
  }

  function step(now: number): void {
    rafId = null;
    if (destroyed || !active || checkReduced() || (typeof document !== 'undefined' && document.hidden)) {
      resetToIdle();
      return;
    }
    if (lastFrameMs > 0 && now - lastFrameMs < FRAME_INTERVAL_MS) {
      schedule();
      return;
    }
    const dtSec = lastFrameMs > 0 ? Math.min(0.05, Math.max(0.004, (now - lastFrameMs) / 1000)) : 0.016;
    lastFrameMs = now;

    const target = Math.pow(Math.max(0, Math.min(1, latestLevel / 100)), 0.85);
    const attack = 1 - Math.exp(-dtSec * 22);
    const release = 1 - Math.exp(-dtSec * 9.5);
    env += (target - env) * (target > env ? attack : release);
    if (env < 0.002) env = 0;

    wavePhase += dtSec * (3.2 + env * 6.8);

    const out: [number, number, number, number, number] = [0.16, 0.19, 0.22, 0.19, 0.16];
    for (let idx = 0; idx < 5; idx += 1) {
      const w = BAR_WEIGHTS[idx]!;
      const wave = 0.5 + 0.5 * Math.sin(wavePhase - idx * 0.82);
      const harmonic = 0.5 + 0.5 * Math.sin(wavePhase * 1.65 - idx * 1.35 + 0.7);
      const activeAmp = env * w * (0.48 + 0.38 * wave + 0.14 * harmonic);
      const idleRipple = (0.14 + 0.11 * wave) * (0.72 + 0.28 * w);
      out[idx] = clampBar(idleRipple + activeAmp * 0.92);
    }
    opts.onBars(out);
    schedule();
  }

  function schedule(): void {
    if (destroyed || !active || rafId !== null) return;
    if (checkReduced() || (typeof document !== 'undefined' && document.hidden)) return;
    if (typeof requestAnimationFrame !== 'function') return;
    rafId = requestAnimationFrame(step);
  }

  const onVisibilityChange = (): void => {
    if (destroyed) return;
    if (typeof document !== 'undefined' && document.hidden) {
      resetToIdle();
    } else if (active && !checkReduced()) {
      schedule();
    }
  };
  const onTabletBackground = (): void => {
    if (destroyed) return;
    resetToIdle();
  };

  if (typeof document !== 'undefined') {
    document.addEventListener('visibilitychange', onVisibilityChange);
  }
  if (typeof window !== 'undefined') {
    window.addEventListener('bf-tablet-background', onTabletBackground);
  }

  return {
    setActive(next: boolean): void {
      if (destroyed) return;
      active = next;
      if (!next) {
        resetToIdle();
        return;
      }
      if (checkReduced() || (typeof document !== 'undefined' && document.hidden)) {
        opts.onBars(IDLE_BARS);
        return;
      }
      schedule();
    },
    pushLevel(level0to100: number): void {
      if (destroyed || !active) return;
      latestLevel = Number.isFinite(level0to100) ? Math.max(0, Math.min(100, level0to100)) : 0;
    },
    destroy(): void {
      if (destroyed) return;
      destroyed = true;
      active = false;
      if (typeof document !== 'undefined') {
        document.removeEventListener('visibilitychange', onVisibilityChange);
      }
      if (typeof window !== 'undefined') {
        window.removeEventListener('bf-tablet-background', onTabletBackground);
      }
      resetToIdle();
    },
  };
}

export function portalNodeToBody(node: HTMLElement): { destroy: () => void } {
  if (typeof document !== 'undefined' && document.body && node.parentNode !== document.body) {
    document.body.appendChild(node);
  }
  return {
    destroy() {
      node.remove();
    },
  };
}

export function positionAnchoredTip(
  anchorEl: HTMLElement | undefined,
  tipEl: HTMLElement | undefined,
): void {
  if (!anchorEl || !tipEl || typeof window === 'undefined') return;
  const btnRect = anchorEl.getBoundingClientRect();
  const tipRect = tipEl.getBoundingClientRect();
  const vw = window.innerWidth || 1280;
  const vh = window.innerHeight || 800;
  const margin = 8;
  const tipW = Math.min(tipRect.width || tipEl.offsetWidth || 280, Math.max(180, vw - margin * 2));
  const tipH = tipRect.height || tipEl.offsetHeight || 40;
  const rawLeft = btnRect.width > 0 ? btnRect.right - tipW : vw - tipW - margin;
  const left = Math.max(margin, Math.min(rawLeft, vw - tipW - margin));
  const prefTop = btnRect.height > 0 ? btnRect.top - tipH - 8 : vh - tipH - 72;
  const fallTop = btnRect.height > 0 ? btnRect.bottom + 8 : margin;
  const top = prefTop >= margin ? prefTop : Math.max(margin, Math.min(fallTop, vh - tipH - margin));
  tipEl.style.left = `${Math.round(left)}px`;
  tipEl.style.top = `${Math.round(top)}px`;
}
