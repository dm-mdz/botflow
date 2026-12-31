/** Event-driven follower-redirect controller (0 setInterval, 0 chained setTimeout; BF-ARCH-20 == 0). */
export const FOLLOWER_POLL_MS = 20_000;
export interface FollowerPollHooks {
  isEligible: () => boolean; isHidden: () => boolean;
  onPollTick: () => void | Promise<void>; onPollError?: (err: unknown) => void; intervalMs?: number;
}
export interface FollowerPollController {
  start(): void; stop(): void; restart(): void; setHidden(hidden: boolean): void;
  sync(): void; triggerNow(): void; isRunning(): boolean;
}

export function createFollowerPollController(hooks: FollowerPollHooks): FollowerPollController {
  let started = false;
  let hidden = false;
  let armed = false;
  const sync = (): void => { armed = started && !hidden && hooks.isEligible() && !hooks.isHidden(); };
  const stop = (): void => {
    started = false;
    armed = false;
  };
  const start = (): void => {
    started = true;
    sync();
  };
  return {
    start, stop,
    restart: () => {
      stop();
      start();
    },
    setHidden: (nextHidden: boolean) => {
      hidden = Boolean(nextHidden);
      sync();
    },
    sync,
    triggerNow: () => {
      sync();
      if (!armed) return;
      try { Promise.resolve(hooks.onPollTick()).catch((err: unknown) => hooks.onPollError?.(err)); } catch (err: unknown) { hooks.onPollError?.(err); }
    },
    isRunning: () => armed,
  };
}
