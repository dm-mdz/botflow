/**
 * L0 Transport diagnostic & locale hook bridge (BF-ARCH-21 unidirectional inversion).
 * Keeps `packages/ui/src/rpc/*` (L0) free of upward imports into `packages/ui/src/lib/*`.
 * `lib/client_diag_ring.ts`, `lib/frame_jank_observer.ts`, `lib/i18n/index.svelte.ts`, and
 * `bindings/prefs.svelte.ts` register concrete implementations on module load.
 */

export type RpcDiagMod = 'CLI_WS' | 'CLI_IPC' | 'CLI_PUSH' | 'CLI_STRM' | 'CLI_JANK' | 'CLI_ASR';
export type RpcDiagLvl = 3 | 4 | 6;
export type RpcDiagFieldValue = string | number | boolean | null | undefined;
export type RpcDiagFields = Record<string, RpcDiagFieldValue>;

export interface RpcDiagRecordOptions {
  coalesceKey?: string;
  nowMs?: number;
}

export interface RpcDiagBridge {
  record(
    mod: RpcDiagMod,
    lvl: RpcDiagLvl,
    ev: string,
    fields?: RpcDiagFields,
    opts?: RpcDiagRecordOptions,
  ): void;
  diagRpcOutcome(method: string, ms: number, err?: unknown): void;
  extractDiagErr(err: unknown, fallbackName?: string): { rc: number; err_name: string };
}

export type ActiveWorkStallReporter = (
  src: 'stream_flush' | 'push_dispatch',
  durationMs: number,
  nowMs?: number,
) => void;

const fallbackBridge: RpcDiagBridge = {
  record: () => {
    return;
  },
  diagRpcOutcome: () => {
    return;
  },
  extractDiagErr: (err: unknown, fallbackName = 'ERR') => {
    if (err && typeof err === 'object') {
      const rec = err as Record<string, unknown>;
      const rc = typeof rec.code === 'number' && Number.isFinite(rec.code) ? rec.code : -1;
      const name =
        typeof rec.errorName === 'string' && rec.errorName.trim()
          ? rec.errorName.trim()
          : fallbackName;
      return { rc, err_name: name };
    }
    return { rc: -1, err_name: fallbackName };
  },
};

let activeDiagBridge: RpcDiagBridge = fallbackBridge;
let activeStallReporter: ActiveWorkStallReporter = () => {
  return;
};
let activeIsEnglishProvider: () => boolean = () => false;

export function registerRpcDiagBridge(bridge: RpcDiagBridge): void {
  activeDiagBridge = bridge;
}

export function registerActiveWorkStallReporter(reporter: ActiveWorkStallReporter): void {
  activeStallReporter = reporter;
}

export function registerRpcLocaleProvider(isEnglish: () => boolean): void {
  activeIsEnglishProvider = isEnglish;
}

export function recordRpcDiag(
  mod: RpcDiagMod,
  lvl: RpcDiagLvl,
  ev: string,
  fields?: RpcDiagFields,
  opts?: RpcDiagRecordOptions,
): void {
  activeDiagBridge.record(mod, lvl, ev, fields, opts);
}

export function diagRpcOutcomeHook(method: string, ms: number, err?: unknown): void {
  activeDiagBridge.diagRpcOutcome(method, ms, err);
}

export function extractDiagErrHook(
  err: unknown,
  fallbackName?: string,
): { rc: number; err_name: string } {
  return activeDiagBridge.extractDiagErr(err, fallbackName);
}

export function reportActiveWorkStallHook(
  src: 'stream_flush' | 'push_dispatch',
  durationMs: number,
  nowMs?: number,
): void {
  activeStallReporter(src, durationMs, nowMs);
}

export function isRpcEnglishLocale(): boolean {
  return activeIsEnglishProvider();
}
