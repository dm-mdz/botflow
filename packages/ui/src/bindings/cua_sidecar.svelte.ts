import { rpcClient, RpcError } from '../rpc/client';
import { hostBridge, type CuaBorderToastPayload } from '../rpc/host_bridge';
import { pushRouter, TOPICS } from '../rpc/push_router';

export type CuaTccState = 'granted' | 'denied' | 'unknown' | 'na';
export type CuaSourceKind = 'override' | 'managed' | 'bundled' | 'external' | 'missing';
export type CuaDisplayBackend = 'macos_quartz' | 'win32' | 'wayland' | 'x11' | 'headless';
export type CuaUpgradeMode = 'hot_sidecar' | 'host_app_update' | 'manual';

export interface CuaStatusSnapshot {
  deviceId: string; ok: boolean; installed: boolean; source: CuaSourceKind; path: string;
  version: string; bundledVersion: string; latestVersion: string; updateAvailable: boolean; compatOk: boolean;
  tccAccessibility: CuaTccState; tccScreenRecording: CuaTccState; displayBackend: CuaDisplayBackend;
  upgradeMode: CuaUpgradeMode; releaseNotesUrl: string; sha256: string; teamId: string; probedAtMs: number; error?: string;
}

export interface CuaLeaseStatusSnapshot {
  held: boolean; projId: number; botId: number; turnId: number; holderDev: string; expireMs: number;
  takeoverPaused: boolean; controlMode: 'foreground' | 'background'; cuaBorderState: 'active' | 'paused_human' | 'none';
  preemptCount: number; retryBaseSec: number; nextRetryAtMs: number; autoExited: boolean;
}

export interface CuaUpgradeProgress {
  deviceId: string; state: 'starting' | 'done' | 'failed'; pct: number; version: string; detail: string;
}

export interface CuaUpgradeResult {
  ok: boolean; rollbackOk: boolean; action: 'upgrade' | 'rollback'; upgradeMode: CuaUpgradeMode;
  prevVersion: string; newVersion: string; activePath: string; sha256: string; error?: string;
}

export const DEFAULT_CUA_RETRY_BASE_SEC = 3;
export const DM_PERM_CODE = -100008;

const SOURCES = new Set<CuaSourceKind>(['override', 'managed', 'bundled', 'external', 'missing']);
const BACKENDS = new Set<CuaDisplayBackend>(['macos_quartz', 'win32', 'wayland', 'x11', 'headless']);
const UPGRADE_MODES = new Set<CuaUpgradeMode>(['hot_sidecar', 'host_app_update', 'manual']);

const str = (v: unknown): string => (typeof v === 'string' ? v.trim() : '');
const posNum = (v: unknown): number => Math.max(0, Number(v ?? 0) || 0);
const parseTcc = (v: unknown): CuaTccState =>
  v === 'granted' || v === 'authorized' ? 'granted' : v === 'denied' || v === 'restricted' ? 'denied' : v === 'na' ? 'na' : 'unknown';
const parseMode = (v: unknown): CuaUpgradeMode => (UPGRADE_MODES.has(v as CuaUpgradeMode) ? (v as CuaUpgradeMode) : 'hot_sidecar');

export function clampRetryBaseSec(raw: unknown): number {
  const n = Number(raw);
  return Number.isFinite(n) ? Math.min(30, Math.max(1, Math.round(n))) : DEFAULT_CUA_RETRY_BASE_SEC;
}

export function parseCuaStatus(deviceId: string, raw: unknown): CuaStatusSnapshot {
  const r = raw && typeof raw === 'object' ? (raw as Record<string, unknown>) : {};
  const installed = Boolean(r.installed);
  const error = str(r.error);
  return {
    deviceId, ok: r.ok !== false, installed,
    source: SOURCES.has(r.source as CuaSourceKind) ? (r.source as CuaSourceKind) : installed ? 'bundled' : 'missing',
    path: str(r.path), version: str(r.version), bundledVersion: str(r.bundled_version), latestVersion: str(r.latest_version),
    updateAvailable: Boolean(r.update_available), compatOk: Boolean(r.compat_ok),
    tccAccessibility: parseTcc(r.tcc_accessibility), tccScreenRecording: parseTcc(r.tcc_screen_recording),
    displayBackend: BACKENDS.has(r.display_backend as CuaDisplayBackend) ? (r.display_backend as CuaDisplayBackend) : 'headless',
    upgradeMode: parseMode(r.upgrade_mode), releaseNotesUrl: str(r.release_notes_url),
    sha256: str(r.sha256), teamId: str(r.team_id), probedAtMs: posNum(r.probed_at_ms),
    ...(error ? { error } : {}),
  };
}

export function parseCuaLeaseStatus(raw: unknown): CuaLeaseStatusSnapshot {
  const r = raw && typeof raw === 'object' ? (raw as Record<string, unknown>) : {};
  return {
    held: Boolean(r.held), projId: posNum(r.proj_id), botId: posNum(r.bot_id), turnId: posNum(r.turn_id),
    holderDev: str(r.holder_dev), expireMs: posNum(r.expire_ms), takeoverPaused: Boolean(r.takeover_paused),
    controlMode: r.control_mode === 'background' ? 'background' : 'foreground',
    cuaBorderState: r.cua_border_state === 'active' || r.cua_border_state === 'paused_human' ? r.cua_border_state : 'none',
    preemptCount: posNum(r.preempt_count), retryBaseSec: clampRetryBaseSec(r.retry_base_sec ?? DEFAULT_CUA_RETRY_BASE_SEC),
    nextRetryAtMs: posNum(r.next_retry_at_ms), autoExited: Boolean(r.auto_exited),
  };
}

export function isCuaHostAppUpdatePermError(err: unknown): boolean {
  if (err instanceof RpcError && (err.code === DM_PERM_CODE || err.errorName === 'DM_PERM' || err.details?.upgrade_mode === 'host_app_update')) return true;
  const rec = err && typeof err === 'object' ? (err as Record<string, unknown>) : null;
  return rec?.code === DM_PERM_CODE || rec?.upgrade_mode === 'host_app_update';
}

class CuaSidecarStore {
  statusByDevice = $state<Record<string, CuaStatusSnapshot>>({});
  leaseStatus = $state<CuaLeaseStatusSnapshot>(parseCuaLeaseStatus({}));
  progressByDevice = $state<Record<string, CuaUpgradeProgress>>({});
  loadingByDevice = $state<Record<string, boolean>>({});
  retryBaseSec = $state<number>(DEFAULT_CUA_RETRY_BASE_SEC);
  hostAppUpdateRequiredByDevice = $state<Record<string, boolean>>({});
  lastPreemptToast = $state<CuaBorderToastPayload | null>(null);
  private activeDeviceKey = 'local';
  private subscribed = false;
  private toastUnsub: (() => void) | null = null;

  ensureSubscribed(): void {
    if (!this.subscribed) {
      this.subscribed = true;
      pushRouter.onTopic(TOPICS.TOPIC_TOOL_STATE, (p) => {
        if (p.kind !== 'cua_upgrade_progress') return;
        const deviceId = String(p.device_id ?? p.target_device_id ?? this.activeDeviceKey).trim() || 'local';
        const state = p.state === 'done' || p.state === 'failed' ? p.state : 'starting';
        const pct = Math.min(100, Math.max(0, Math.round(Number(p.pct ?? 0) || 0)));
        this.progressByDevice = { ...this.progressByDevice, [deviceId]: { deviceId, state, pct, version: String(p.version ?? ''), detail: String(p.detail ?? '') } };
      });
    }
    if (!this.toastUnsub) this.toastUnsub = hostBridge.onCuaBorderToast?.((t) => { this.lastPreemptToast = t; }) ?? null;
  }

  setRetryBaseSec(nextSec: number): number {
    this.retryBaseSec = clampRetryBaseSec(nextSec);
    return this.retryBaseSec;
  }

  dismissPreemptToast(): void { this.lastPreemptToast = null; }
  getStatus(deviceId: string): CuaStatusSnapshot | undefined { return this.statusByDevice[deviceId || 'local']; }
  getProgress(deviceId: string): CuaUpgradeProgress | undefined { return this.progressByDevice[deviceId || 'local']; }

  async refreshLeaseStatus(): Promise<CuaLeaseStatusSnapshot> {
    this.ensureSubscribed();
    const raw = await rpcClient.call<Record<string, unknown>>('tool.cu.lease.status', {});
    const parsed = parseCuaLeaseStatus(raw);
    this.leaseStatus = parsed;
    if (typeof raw?.retry_base_sec === 'number' && Number.isFinite(raw.retry_base_sec)) this.retryBaseSec = parsed.retryBaseSec;
    return parsed;
  }

  async applyRetryBaseSec(nextSec: number, opts?: { projId?: number; controlMode?: 'foreground' | 'background' }): Promise<number> {
    const clamped = this.setRetryBaseSec(nextSec);
    await rpcClient.call('tool.cu.action', {
      action: 'configure_backoff', control_mode: opts?.controlMode ?? this.leaseStatus.controlMode, retry_base_sec: clamped,
      ...(opts?.projId ? { proj_id: opts.projId } : {}),
    });
    return clamped;
  }

  async refreshStatus(targetDeviceId?: string, forceRefresh = false): Promise<CuaStatusSnapshot> {
    this.ensureSubscribed();
    const key = (targetDeviceId ?? '').trim() || 'local';
    this.activeDeviceKey = key;
    this.loadingByDevice = { ...this.loadingByDevice, [key]: true };
    try {
      const res = await rpcClient.call<Record<string, unknown>>('tool.cua.status', {
        ...(targetDeviceId ? { target_device_id: targetDeviceId } : {}),
        ...(forceRefresh ? { force_refresh: true } : {}),
      });
      const snap = parseCuaStatus(key, res);
      this.statusByDevice = { ...this.statusByDevice, [key]: snap };
      this.hostAppUpdateRequiredByDevice = { ...this.hostAppUpdateRequiredByDevice, [key]: snap.upgradeMode === 'host_app_update' };
      return snap;
    } finally {
      this.loadingByDevice = { ...this.loadingByDevice, [key]: false };
    }
  }

  async triggerUpgrade(
    action: 'upgrade' | 'rollback',
    opts?: { targetDeviceId?: string; sourcePath?: string; expectedSha256?: string; targetVersion?: string; allowMacSignedFeed?: boolean },
  ): Promise<CuaUpgradeResult> {
    this.ensureSubscribed();
    const targetDeviceId = (opts?.targetDeviceId ?? '').trim();
    const key = targetDeviceId || 'local';
    this.activeDeviceKey = key;
    const snap = this.statusByDevice[key];
    const params: Record<string, unknown> = { action, ...(targetDeviceId ? { target_device_id: targetDeviceId } : {}) };
    if (action === 'upgrade') {
      const sourcePath = (opts?.sourcePath ?? '').trim();
      const expectedSha256 = (opts?.expectedSha256 ?? '').trim();
      if (!sourcePath || !expectedSha256) throw new Error('缺少显式升级包路径或 SHA-256 校验值，已拒绝自覆盖升级');
      params.source_path = sourcePath;
      params.expected_sha256 = expectedSha256;
      const targetVer = (opts?.targetVersion ?? snap?.latestVersion ?? '').trim();
      if (targetVer) params.target_version = targetVer;
      if (typeof opts?.allowMacSignedFeed === 'boolean') params.allow_mac_signed_feed = opts.allowMacSignedFeed;
    }
    try {
      const raw = await rpcClient.call<Record<string, unknown>>('tool.cua.upgrade', params);
      const result: CuaUpgradeResult = {
        ok: raw?.ok !== false, rollbackOk: Boolean(raw?.rollback_ok), action,
        upgradeMode: parseMode(raw?.upgrade_mode ?? snap?.upgradeMode),
        prevVersion: String(raw?.prev_version ?? ''), newVersion: String(raw?.new_version ?? ''),
        activePath: String(raw?.active_path ?? ''), sha256: String(raw?.sha256 ?? ''),
        ...(typeof raw?.error === 'string' && raw.error ? { error: raw.error } : {}),
      };
      if (result.upgradeMode === 'host_app_update') this.hostAppUpdateRequiredByDevice = { ...this.hostAppUpdateRequiredByDevice, [key]: true };
      this.progressByDevice = {
        ...this.progressByDevice,
        [key]: { deviceId: key, state: result.ok ? 'done' : 'failed', pct: 100, version: result.newVersion || snap?.latestVersion || '', detail: result.error ?? '' },
      };
      void this.refreshStatus(targetDeviceId || undefined, true).catch(() => undefined);
      return result;
    } catch (err) {
      if (isCuaHostAppUpdatePermError(err)) this.hostAppUpdateRequiredByDevice = { ...this.hostAppUpdateRequiredByDevice, [key]: true };
      throw err;
    }
  }

  reset(): void {
    this.statusByDevice = {};
    this.leaseStatus = parseCuaLeaseStatus({});
    this.progressByDevice = {};
    this.loadingByDevice = {};
    this.retryBaseSec = DEFAULT_CUA_RETRY_BASE_SEC;
    this.hostAppUpdateRequiredByDevice = {};
    this.lastPreemptToast = null;
    this.activeDeviceKey = 'local';
    this.toastUnsub?.();
    this.toastUnsub = null;
  }
}

export const cuaSidecarStore = new CuaSidecarStore();
