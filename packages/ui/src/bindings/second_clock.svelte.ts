export interface SecondClockDriver {
  onFirstSubscriber(): void;
  onSubscriberAdded(): void;
  onLastSubscriber(): void;
  setPowerHidden(hidden: boolean): void;
  setLifecycleInactive?(inactive: boolean): void;
  isRunning(): boolean;
}

/**
 * BF-670 / SCOPE-D1-2: Pure reactive $state shell for the ref-counted 1-second UI clock.
 * Browser visibility listeners and timer cadences are injected by app/ui_clock_driver.ts.
 */
class SecondClockStore {
  nowMs = $state<number>(Date.now());
  private subscribers = 0;
  private powerHidden = false;
  private lifecycleInactive = false;
  private driver: SecondClockDriver | null = null;

  get subscriberCount(): number {
    return this.subscribers;
  }

  get isRunning(): boolean {
    return this.driver?.isRunning() ?? false;
  }

  tickNow(explicitMs?: number): void {
    this.nowMs = explicitMs ?? Date.now();
  }

  setPowerHidden(hidden: boolean): void {
    const next = Boolean(hidden);
    if (this.powerHidden === next) return;
    this.powerHidden = next;
    this.driver?.setPowerHidden(next);
  }

  setLifecycleInactive(inactive: boolean): void {
    const next = Boolean(inactive);
    if (this.lifecycleInactive === next) return;
    this.lifecycleInactive = next;
    this.driver?.setLifecycleInactive?.(next);
  }

  attachDriver(driver: SecondClockDriver | null): void {
    if (this.driver === driver) return;
    if (this.driver && this.subscribers > 0) {
      this.driver.onLastSubscriber();
    }
    this.driver = driver;
    if (this.driver) {
      this.driver.setPowerHidden(this.powerHidden);
      this.driver.setLifecycleInactive?.(this.lifecycleInactive);
      if (this.subscribers > 0) {
        this.driver.onFirstSubscriber();
        this.driver.onSubscriberAdded();
      }
    }
  }

  subscribe(): () => void {
    if (this.subscribers === 0) {
      this.nowMs = Date.now();
    }
    this.subscribers += 1;
    if (this.subscribers === 1) {
      this.driver?.onFirstSubscriber();
    }
    this.driver?.onSubscriberAdded();
    let disposed = false;
    return () => {
      if (disposed) return;
      disposed = true;
      this.subscribers = Math.max(0, this.subscribers - 1);
      if (this.subscribers === 0) {
        this.driver?.onLastSubscriber();
      }
    };
  }
}

export const secondClock = new SecondClockStore();

export function attachSecondClockDriver(driver: SecondClockDriver | null): void {
  secondClock.attachDriver(driver);
}
