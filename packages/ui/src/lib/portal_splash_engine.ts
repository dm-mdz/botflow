/** BF-837: Pure deterministic f03e761b BF-090 portal-queue plushie squeeze splash engine (0 DOM / 0 timers). */
export const SPLASH_MAX_QUEUE = 3;
export const SPLASH_EXIT_DURATION_MS = 190;
export const SPLASH_EXIT_SAFETY_TIMEOUT_MS = 210;

export interface SplashCastEntry { readonly id: string; readonly asset: string; readonly color: string; }
export const SPLASH_CAST: readonly SplashCastEntry[] = [
  { id: 'b0', asset: './splash/b0.webp', color: '#3A82F6' },
  { id: 'b1', asset: './splash/b1.webp', color: '#F2762B' },
  { id: 'b2', asset: './splash/b2.webp', color: '#B648F0' },
  { id: 'b3', asset: './splash/b3.webp', color: '#74C13C' },
  { id: 'b4', asset: './splash/b4.webp', color: '#18B8A4' },
  { id: 'b5', asset: './splash/b5.webp', color: '#36A8F0' },
  { id: 'b6', asset: './splash/b6.webp', color: '#F5BE24' },
];

export type PortalSide = 'left' | 'right';
export type EaseFn = (t: number) => number;
export const clamp = (v: number, min: number, max: number): number => (v < min ? min : v > max ? max : v);
export const lerp = (a: number, b: number, t: number): number => a + (b - a) * t;
export const easeLinear: EaseFn = (t) => t;
export const easeOut: EaseFn = (t) => 1 - (1 - t) ** 3;
export const easeIn: EaseFn = (t) => t ** 3;
export const easeInOut: EaseFn = (t) => (t < 0.5 ? 4 * t * t * t : 1 - ((-2 * t + 2) ** 3) / 2);
export const easeBack: EaseFn = (t) => 1 + 2.9 * (t - 1) ** 3 + 1.9 * (t - 1) ** 2;

export interface PortalSplashLayout {
  readonly width: number; readonly height: number; readonly groundY: number; readonly botSize: number;
  readonly leftPortalX: number; readonly rightPortalX: number; readonly slitY: number;
  readonly wordmarkY: number; readonly wordmarkFontSize: number; readonly slotXs: readonly number[];
}

export function computePortalSplashLayout(width: number, height: number): PortalSplashLayout {
  const w = Math.max(1, width), h = Math.max(1, height);
  const botSize = clamp(Math.min(w * 0.165, h * 0.12), w < 291 ? 36 : 48, 72);
  const groundY = h * 0.56, cx = w / 2, half = (SPLASH_MAX_QUEUE - 1) / 2;
  const slotXs = Array.from({ length: SPLASH_MAX_QUEUE }, (_, i) => cx + (i - half) * botSize * 1.12);
  return {
    width: w, height: h, groundY, botSize, slotXs,
    leftPortalX: slotXs[0]! - botSize * 1.45, rightPortalX: slotXs[SPLASH_MAX_QUEUE - 1]! + botSize * 1.45,
    slitY: groundY - botSize * 0.5, wordmarkY: groundY + botSize * 0.55,
    wordmarkFontSize: Math.max(13, botSize * 0.16),
  };
}

export interface PortalActorSnapshot {
  readonly uid: number; readonly castIdx: number; readonly asset: string; readonly color: string;
  readonly x: number; readonly up: number; readonly sx: number; readonly sy: number;
  readonly sxEff: number; readonly syEff: number; readonly rot: number; readonly clip: PortalSide | null;
}

export interface PortalSplashSnapshot {
  readonly layout: PortalSplashLayout; readonly leftPortal: number; readonly rightPortal: number;
  readonly fade: number; readonly exiting: boolean; readonly completed: boolean;
  readonly departedCount: number; readonly hasActiveAnimation: boolean; readonly queueSize: number;
  readonly actors: readonly PortalActorSnapshot[];
}

interface PortalActor {
  readonly uid: number; readonly castIdx: number; readonly phase: number;
  x: number; up: number; sx: number; sy: number; rot: number; clip: PortalSide | null; moving: boolean;
}
interface TweenTask {
  elapsedMs: number; readonly delayMs: number; readonly durationMs: number;
  readonly ease: EaseFn; readonly onUpdate?: (v: number) => void; readonly onDone?: () => void;
}

export class PortalSplashEngine {
  private layout: PortalSplashLayout;
  private readonly reduceMotion: boolean;
  private clockMs = 0;
  private order = 0;
  private leftPortal = 0;
  private rightPortal = 0;
  private fade = 1;
  private exiting = false;
  private completed = false;
  private departedCount = 0;
  private queue: PortalActor[] = [];
  private extra: PortalActor[] = [];
  private tweens: TweenTask[] = [];

  constructor(width: number, height: number, reduceMotion = false) {
    this.layout = computePortalSplashLayout(width, height);
    this.reduceMotion = reduceMotion;
    if (reduceMotion) {
      for (let i = 0; i < SPLASH_MAX_QUEUE; i += 1) {
        const a = this.spawnActor(this.layout.slotXs[i]!);
        a.moving = false;
        this.queue.push(a);
      }
    } else {
      this.leftPortal = 1;
      this.rightPortal = 1;
      const lead = this.spawnActor(this.layout.slotXs[1]!);
      lead.moving = false;
      this.queue.push(lead);
      this.runLoop();
    }
  }

  resize(width: number, height: number): void {
    this.layout = computePortalSplashLayout(width, height);
    for (let i = 0; i < this.queue.length; i += 1) {
      if (!this.queue[i]!.moving) this.queue[i]!.x = this.layout.slotXs[i]!;
    }
  }

  advance(dtMs: number): PortalSplashSnapshot {
    if (dtMs > 0 && !this.completed) {
      const clampedDt = Math.min(dtMs, 100);
      this.clockMs += clampedDt;
      this.stepTweens(clampedDt);
    }
    return this.getSnapshot();
  }

  triggerExit(): void {
    if (this.exiting || this.completed) return;
    this.exiting = true;
    this.tweens = [];
    const sL = this.leftPortal, sR = this.rightPortal, s = this.layout.botSize;
    const snap = [...this.queue, ...this.extra].map((a) => ({ a, up: a.up, sx: a.sx, sy: a.sy }));
    this.addTween(SPLASH_EXIT_DURATION_MS, easeLinear, (t) => {
      const ck = easeIn(t);
      this.leftPortal = sL * (1 - ck);
      this.rightPortal = sR * (1 - ck);
      this.fade = 1 - ck;
      if (!this.reduceMotion) {
        const hk = Math.sin(Math.PI * t), sh = 1 - 0.25 * ck;
        for (const it of snap) {
          Object.assign(it.a, { up: it.up + hk * 0.24 * s, sx: it.sx * (1 - 0.16 * hk) * sh, sy: it.sy * (1 + 0.18 * hk) * sh });
        }
      }
    }, () => {
      this.leftPortal = 0;
      this.rightPortal = 0;
      this.fade = 0;
      this.completed = true;
      this.tweens = [];
    });
  }

  getSnapshot(): PortalSplashSnapshot {
    const actors: PortalActorSnapshot[] = [];
    for (const a of [...this.queue, ...this.extra]) {
      const e = SPLASH_CAST[a.castIdx]!;
      const breath = !a.moving && !this.reduceMotion && !this.exiting ? Math.sin(this.clockMs / 520 + a.phase) * 0.018 : 0;
      actors.push({
        uid: a.uid, castIdx: a.castIdx, asset: e.asset, color: e.color, x: a.x, up: a.up,
        sx: a.sx, sy: a.sy, sxEff: a.sx * (1 - breath * 0.5), syEff: a.sy * (1 + breath), rot: a.rot, clip: a.clip,
      });
    }
    return {
      layout: this.layout, leftPortal: this.leftPortal, rightPortal: this.rightPortal, fade: this.fade,
      exiting: this.exiting, completed: this.completed, departedCount: this.departedCount,
      hasActiveAnimation: !this.completed && (!this.reduceMotion || this.exiting),
      queueSize: this.queue.length, actors,
    };
  }

  private spawnActor(x: number): PortalActor {
    const uid = this.order++;
    return { uid, castIdx: uid % SPLASH_CAST.length, phase: (uid * 1.6180339887) % 6.0, x, up: 0, sx: 1, sy: 1, rot: 0, clip: null, moving: true };
  }

  private addTween(durationMs: number, ease: EaseFn, onUpdate?: (v: number) => void, onDone?: () => void, delayMs = 0): void {
    this.tweens.push({ elapsedMs: 0, delayMs, durationMs, ease, onUpdate, onDone });
  }

  private stepTweens(dtMs: number): void {
    const active = this.tweens, next: TweenTask[] = [], done: Array<() => void> = [];
    for (const tw of active) {
      tw.elapsedMs += dtMs;
      const runMs = tw.elapsedMs - tw.delayMs;
      if (runMs < 0) {
        next.push(tw);
        continue;
      }
      const rawT = tw.durationMs <= 0 ? 1 : clamp(runMs / tw.durationMs, 0, 1);
      tw.onUpdate?.(tw.ease(rawT));
      if (rawT >= 1) {
        if (tw.onDone) done.push(tw.onDone);
      } else {
        next.push(tw);
      }
    }
    this.tweens = next;
    for (const cb of done) {
      if (this.completed) break;
      cb();
    }
  }

  private runLoop(): void {
    if (this.exiting || this.completed) return;
    const fresh = this.spawnActor(this.layout.leftPortalX - 0.62 * this.layout.botSize);
    this.extra.push(fresh);
    this.emerge(fresh, () => {
      if (this.exiting || this.completed) return;
      let pending = 0;
      const onDone = (): void => {
        if (--pending === 0 && !this.exiting && !this.completed) {
          this.addTween(350, easeLinear, undefined, () => this.runLoop());
        }
      };
      if (this.queue.length >= SPLASH_MAX_QUEUE) {
        const dep = this.queue.pop()!;
        this.extra.push(dep);
        pending += 1;
        this.leave(dep, onDone);
      }
      for (let i = 0; i < this.queue.length; i += 1) {
        const q = this.queue[i]!, tx = this.layout.slotXs[i + 1]!;
        pending += 1;
        this.addTween(0, easeLinear, undefined, () => this.hop(q, tx, 16, 330, onDone), 70 * i);
      }
      this.extra = this.extra.filter((a) => a !== fresh);
      this.queue.unshift(fresh);
      pending += 1;
      this.hop(fresh, this.layout.slotXs[0]!, 30, 400, () => {
        if (this.queue[1] && !this.exiting) this.jostle(this.queue[1]!);
        onDone();
      });
    });
  }

  private emerge(a: PortalActor, onDone: () => void): void {
    const s = this.layout.botSize, x0 = this.layout.leftPortalX - 0.62 * s, x1 = this.layout.leftPortalX + 0.58 * s, lp0 = this.leftPortal;
    Object.assign(a, { x: x0, clip: 'left' as PortalSide, moving: true });
    this.addTween(260, easeBack, (v) => { this.leftPortal = lp0 + (1 - lp0) * v + (lp0 > 0.5 ? Math.max(0, v - 1) : 0); }, () => {
      this.addTween(460, easeLinear, (t) => {
        const k = Math.sin(Math.PI * Math.min(1, t * 1.15));
        Object.assign(a, { x: lerp(x0, x1, easeInOut(t)), sx: 1 - 0.32 * k, sy: 1 + 0.16 * k });
      }, () => {
        a.clip = null;
        const c0 = this.leftPortal;
        this.addTween(220, easeIn, (v) => { this.leftPortal = c0 * (1 - v); });
        this.addTween(260, easeOut, (t) => {
          const k = Math.sin(Math.PI * t) * (1 - t);
          Object.assign(a, { sx: 1 + 0.22 * k, sy: 1 - 0.18 * k, up: Math.sin(Math.PI * t) * 0.12 * s });
        }, () => {
          Object.assign(a, { sx: 1, sy: 1, up: 0, rot: 0 });
          onDone();
        });
      });
    });
  }

  private hop(a: PortalActor, toX: number, hPct: number, ms: number, onDone: () => void): void {
    const s = this.layout.botSize, fromX = a.x, dir = toX > fromX ? 1 : -1;
    a.moving = true;
    this.addTween(90, easeOut, (t) => {
      Object.assign(a, { sx: lerp(1, 1.14, t), sy: lerp(1, 0.86, t) });
    }, () => {
      this.addTween(ms, easeLinear, (t) => {
        const st = Math.sin(Math.PI * t), sT = Math.min(1, t * 3);
        Object.assign(a, { x: lerp(fromX, toX, easeInOut(t)), up: (st * hPct * s) / 100, sx: lerp(1.14, 1, sT) - 0.08 * st, sy: lerp(0.86, 1, sT) + 0.10 * st, rot: dir * st * 0.08 });
      }, () => {
        Object.assign(a, { up: 0, rot: 0 });
        this.addTween(150, easeOut, (t) => {
          const k = Math.sin(Math.PI * t);
          Object.assign(a, { sx: 1 + 0.16 * k, sy: 1 - 0.14 * k });
        }, () => {
          Object.assign(a, { sx: 1, sy: 1, moving: false });
          onDone();
        });
      });
    });
  }

  private jostle(a: PortalActor): void {
    this.addTween(320, easeOut, (t) => {
      const k = Math.sin(Math.PI * t) * (1 - 0.4 * t);
      Object.assign(a, { rot: 0.12 * k, sx: 1 - 0.10 * k, sy: 1 + 0.08 * k });
    }, () => { Object.assign(a, { rot: 0, sx: 1, sy: 1 }); });
  }

  private leave(a: PortalActor, onDone: () => void): void {
    const s = this.layout.botSize;
    let ready = 0;
    const squeezeOut = (): void => {
      if (++ready < 2 || this.exiting || this.completed) return;
      Object.assign(a, { clip: 'right' as PortalSide, moving: true });
      const x0 = a.x, x1 = this.layout.rightPortalX + 0.66 * s;
      this.addTween(420, easeLinear, (t) => {
        const k = Math.sin(Math.PI * Math.min(1, t * 1.2));
        Object.assign(a, { x: lerp(x0, x1, easeIn(t) * 0.4 + t * 0.6), sx: 1 - 0.34 * k, sy: 1 + 0.16 * k });
      }, () => {
        this.extra = this.extra.filter((x) => x !== a);
        this.departedCount += 1;
        const c0 = this.rightPortal;
        this.addTween(220, easeIn, (v) => { this.rightPortal = c0 * (1 - v); }, onDone);
      });
    };
    const rp0 = this.rightPortal;
    this.addTween(260, easeBack, (v) => { this.rightPortal = rp0 + (1 - rp0) * v + (rp0 > 0.5 ? Math.max(0, v - 1) : 0); }, squeezeOut);
    this.hop(a, this.layout.rightPortalX - 0.60 * s, 26, 360, squeezeOut);
  }
}
