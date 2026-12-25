import { VENDORS, type VendorId, type VendorPermMode, type VendorSpec } from '../gen/vendors.gen';
import { clientDiagRing } from '../lib/client-diag-ring';
import { rpcClient } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';

export interface RawHarnessDiagItem {
  vendor: string;
  cli?: string;
  path?: string;
  binPath?: string;
  status?: string;
  logged_in?: boolean;
  installed?: boolean;
  enabled?: boolean;
  version?: string;
  loginShell?: string;
  error?: string;
}

export interface HarnessDiagItem {
  vendor: VendorId;
  cli?: string;
  installed: boolean;
  ready: boolean;
  unauthenticated: boolean;
  status: 'ok' | 'unauthenticated' | 'missing';
  loggedIn: boolean;
  enabled: boolean;
  version: string;
  binPath: string;
  loginShell?: string;
  error?: string;
}

export function normalizeHarnessDiagItem(item: RawHarnessDiagItem): HarnessDiagItem {
  const binPath = (item.path || item.binPath || '').trim();
  const unauthenticated =
    item.status === 'unauthenticated' || (item.logged_in === false && Boolean(binPath));
  const ready =
    item.status === 'ok' ||
    (item.status === undefined && Boolean(item.installed) && !unauthenticated);
  const status: 'ok' | 'unauthenticated' | 'missing' = ready
    ? 'ok'
    : unauthenticated
      ? 'unauthenticated'
      : 'missing';
  return {
    vendor: item.vendor as VendorId,
    cli: item.cli,
    installed: ready || unauthenticated,
    ready,
    unauthenticated,
    status,
    loggedIn: ready && !unauthenticated,
    enabled: item.enabled ?? ready,
    version: (item.version || '').trim(),
    binPath,
    loginShell: item.loginShell,
    error: item.error,
  };
}

export interface LiveModelOption {
  id: string;
  display_name: string;
  context_window?: number;
}

export type CatalogSource = 'local' | 'peer_proxy' | 'primary_fallback' | 'static_fallback';

export interface DeviceCatalogBucket {
  deviceId: string;
  modelsByVendor: Record<string, LiveModelOption[]>;
  defaultModelByVendor: Record<string, string>;
  thoughtLevelsByVendor: Record<string, string[]>;
  currentThoughtByVendor: Record<string, string>;
  modelsLiveByVendor: Record<string, boolean>;
  supportsSteerByVendor: Record<string, boolean>;
  catalogSource: CatalogSource;
  targetOffline: boolean;
  fetchedAt: number;
}

export interface DeviceVendorCapability {
  readonly id: VendorId;
  readonly label: string;
  readonly shortLabel: string;
  readonly reserved: boolean;
  readonly exeAvailable: boolean;
  readonly modelsLive: boolean;
  readonly models: readonly string[];
  readonly modelLabels: Readonly<Record<string, string>>;
  readonly defaultModel: string;
  readonly reasoningTiers: readonly string[];
  readonly defaultTier: string;
  readonly permModes: readonly VendorPermMode[];
  readonly defaultPermMode: string;
  readonly supportsFast: boolean;
  readonly supportsSteer?: boolean;
  readonly capAudio: boolean;
}

function normalizeCatalogSource(raw: unknown, fallback: CatalogSource): CatalogSource {
  const s = typeof raw === 'string' ? raw.trim().toLowerCase() : '';
  if (s === 'local' || s === 'peer_proxy' || s === 'primary_fallback' || s === 'static_fallback') {
    return s;
  }
  return fallback;
}

interface RawCatalogVendor {
  id?: string;
  vendor?: string;
  default_model?: string;
  models_live?: boolean;
  thought_levels?: string[];
  current_thought_level?: string;
  cap_extra_dirs?: boolean;
  cap_audio?: boolean;
  cap_resume?: boolean;
  supports_steer?: boolean;
  steer_mode?: string;
  updated_ms?: number;
  stale?: boolean;
  probing?: boolean;
  throttled?: boolean;
  retry_after_ms?: number;
}

export interface ForceRefreshModelsResult {
  ok: boolean;
  newCount: number;
  throttled: boolean;
  retryAfterMs: number;
  probing: boolean;
}

const MODEL_REFRESH_FALLBACK_TIMEOUT_MS = 15_000;

interface RawCatalogListResponse {
  device_id?: string;
  target_device_id?: string;
  catalog_source?: string;
  target_offline?: boolean;
  vendors?: RawCatalogVendor[];
  models?: RawCatalogModel[];
  hidden_model_keys?: string[];
  refresh_triggered?: boolean;
  probing?: boolean;
  throttled?: boolean;
  retry_after_ms?: number;
}

const DEFAULT_NATIVE_STEER_VENDORS: ReadonlySet<string> = new Set([
  'agy', 'claude', 'codex', 'opencode',
]);

function parseRawSupportsSteer(rv: RawCatalogVendor): boolean | undefined {
  if (typeof rv.supports_steer === 'boolean') return rv.supports_steer;
  if (typeof rv.steer_mode === 'string') {
    const mode = rv.steer_mode.trim().toLowerCase();
    if (mode === 'none' || mode === 'false' || mode === '0') return false;
    if (mode.length > 0) return true;
  }
  return undefined;
}

interface RawCatalogModel {
  vendor: string;
  id: string;
  display_name?: string;
  context_window?: number;
}

class CatalogStore {
  vendors = $state<VendorSpec[]>([...VENDORS]);
  harnessDiag = $state<Record<string, HarnessDiagItem>>({});
  liveModelsByVendor = $state<Record<string, LiveModelOption[]>>({});
  liveDefaultModelByVendor = $state<Record<string, string>>({});
  liveThoughtLevelsByVendor = $state<Record<string, string[]>>({});
  liveCurrentThoughtByVendor = $state<Record<string, string>>({});
  modelsLiveByVendor = $state<Record<string, boolean>>({});
  supportsSteerByVendor = $state<Record<string, boolean>>({});
  byDeviceId = $state<Record<string, DeviceCatalogBucket>>({});
  hiddenModelKeys = $state<string[]>([]);
  loading = $state<boolean>(false);
  lastRefreshedAt = $state<number>(0);
  refreshingKey = $state<string | null>(null);
  refreshNotice = $state<string | null>(null);
  refreshError = $state<string | null>(null);
  private unsubAcct: (() => void) | null = null;
  private pendingRefresh = false;
  private refreshFallbackTimer: ReturnType<typeof setTimeout> | null = null;
  private pendingForceScope: {
    deviceId: string;
    vendor: string;
    prevKeys: Set<string>;
  } | null = null;

  private clearRefreshFallbackTimer(): void {
    if (this.refreshFallbackTimer !== null) {
      clearTimeout(this.refreshFallbackTimer);
      this.refreshFallbackTimer = null;
    }
  }

  private collectModelKeySet(deviceId?: string, vendor?: string): Set<string> {
    const out = new Set<string>();
    const targetVendor = (vendor ?? '').trim().toLowerCase();
    const bucket = this.getDeviceBucket(deviceId);
    const map = bucket ? bucket.modelsByVendor : this.liveModelsByVendor;
    for (const [vid, list] of Object.entries(map)) {
      if (targetVendor && vid !== targetVendor) continue;
      for (const m of list ?? []) {
        if (m?.id) out.add(`${vid}:${m.id}`);
      }
    }
    return out;
  }

  reset(): void {
    this.clearRefreshFallbackTimer();
    this.refreshingKey = null;
    this.refreshNotice = null;
    this.refreshError = null;
    this.pendingForceScope = null;
    this.pendingRefresh = false;
  }

  private finalizeForceRefresh(scope: { deviceId: string; vendor: string; prevKeys: Set<string> }): void {
    const nextKeys = this.collectModelKeySet(scope.deviceId || undefined, scope.vendor || undefined);
    let added = 0;
    for (const k of nextKeys) {
      if (!scope.prevKeys.has(k)) added += 1;
    }
    this.refreshingKey = null;
    this.refreshNotice = added > 0 ? `发现 ${added} 个新模型` : '模型列表已是最新';
  }

  init(): void {
    if (this.unsubAcct) return;
    this.unsubAcct = pushRouter.onTopic(TOPICS.TOPIC_ACCT, (payload) => {
      const ev = String(payload?.event ?? payload?.action ?? '').trim();
      if (ev !== 'catalog_models_updated' && ev !== 'catalog.models_updated') return;
      const devId = String(payload?.device_id ?? payload?.exec_device_id ?? '').trim();
      const scope = this.pendingForceScope;
      if (scope && (!scope.deviceId || !devId || scope.deviceId === devId)) {
        this.clearRefreshFallbackTimer();
        this.pendingForceScope = null;
        void this.refreshCatalog(false, scope.deviceId || devId || undefined).finally(() => {
          this.finalizeForceRefresh(scope);
        });
        return;
      }
      if (devId) void this.refreshCatalog(false, devId);
      else if (this.loading) this.pendingRefresh = true;
      else void this.refreshCatalog(false);
    });
  }

  isModelVisible(vendorId: string, baseId: string): boolean {
    const key = `${vendorId}:${baseId}`;
    return !this.hiddenModelKeys.includes(key);
  }

  async setHiddenModelKeys(keys: readonly string[]): Promise<void> {
    const seen = new Set<string>();
    const next: string[] = [];
    for (const raw of keys) {
      const clean = String(raw ?? '').trim();
      if (!clean || seen.has(clean)) continue;
      seen.add(clean);
      next.push(clean);
    }
    const prev = [...this.hiddenModelKeys];
    this.hiddenModelKeys = next;
    try {
      await rpcClient.call('catalog.hidden_models.set', { keys: next });
    } catch (err) {
      this.hiddenModelKeys = prev;
      throw err;
    }
  }

  async setModelVisible(vendorId: string, baseId: string, visible: boolean): Promise<void> {
    const key = `${vendorId}:${baseId}`;
    const next = new Set(this.hiddenModelKeys);
    if (visible) next.delete(key);
    else next.add(key);
    await this.setHiddenModelKeys(Array.from(next));
  }

  getVendor(id: VendorId): VendorSpec | undefined {
    return this.vendors.find((v) => v.id === id);
  }
  getDeviceBucket(execDeviceId?: string | null): DeviceCatalogBucket | null {
    const key = (execDeviceId ?? '').trim();
    return key ? (this.byDeviceId[key] ?? null) : null;
  }
  isDeviceCatalogOffline(execDeviceId?: string | null): boolean {
    return Boolean(this.getDeviceBucket(execDeviceId)?.targetOffline);
  }
  getDeviceCatalogSource(execDeviceId?: string | null): CatalogSource {
    return this.getDeviceBucket(execDeviceId)?.catalogSource ?? 'local';
  }
  getLiveModels(id: VendorId, execDeviceId?: string | null): LiveModelOption[] {
    const bucket = this.getDeviceBucket(execDeviceId);
    return bucket ? (bucket.modelsByVendor[id] ?? []) : (this.liveModelsByVendor[id] ?? []);
  }
  hasLiveModels(id: VendorId, execDeviceId?: string | null): boolean {
    return this.getLiveModels(id, execDeviceId).length > 0;
  }
  getLiveDefaultModel(id: VendorId, execDeviceId?: string | null): string {
    const bucket = this.getDeviceBucket(execDeviceId);
    const def = bucket ? bucket.defaultModelByVendor[id] : this.liveDefaultModelByVendor[id];
    const list = this.getLiveModels(id, execDeviceId);
    return def && list.some((m) => m.id === def) ? def : (list[0]?.id ?? def ?? '');
  }
  getLiveThoughtLevels(id: VendorId, execDeviceId?: string | null): string[] {
    const bucket = this.getDeviceBucket(execDeviceId);
    return (bucket ? bucket.thoughtLevelsByVendor[id] : this.liveThoughtLevelsByVendor[id]) ?? [];
  }
  getLiveCurrentThought(id: VendorId, execDeviceId?: string | null): string {
    const bucket = this.getDeviceBucket(execDeviceId);
    return (bucket ? bucket.currentThoughtByVendor[id] : this.liveCurrentThoughtByVendor[id]) ?? '';
  }
  supportsExtraDirs(id: VendorId): boolean {
    return this.getVendor(id)?.cap_extra_dirs ?? false;
  }
  supportsAudio(id: VendorId): boolean {
    return this.getVendor(id)?.cap_audio ?? false;
  }

  supportsSteer(id: VendorId | string | null | undefined, execDeviceId?: string | null): boolean {
    const key = String(id ?? '').trim().toLowerCase();
    if (!key) return false;
    const bucket = this.getDeviceBucket(execDeviceId);
    const map = bucket ? bucket.supportsSteerByVendor : this.supportsSteerByVendor;
    if (key in map) return Boolean(map[key]);
    return DEFAULT_NATIVE_STEER_VENDORS.has(key);
  }

  buildLiveVendorCatalogForDevice(execDeviceId?: string | null): DeviceVendorCapability[] {
    const bucket = this.getDeviceBucket(execDeviceId);
    return this.vendors.map((v) => {
      const liveModels = this.getLiveModels(v.id, execDeviceId);
      const diag = this.harnessDiag[v.id];
      const modelLabels: Record<string, string> = {};
      const modelIds: string[] = [];
      for (const m of liveModels) {
        modelIds.push(m.id);
        if (m.display_name) modelLabels[m.id] = m.display_name;
      }
      const defaultModel = this.getLiveDefaultModel(v.id, execDeviceId);
      const liveThoughts = this.getLiveThoughtLevels(v.id, execDeviceId);
      const liveCurrentThought = this.getLiveCurrentThought(v.id, execDeviceId);
      const reasoningTiers = liveThoughts.length > 0 ? liveThoughts : v.reasoning_tiers;
      const defaultTier =
        liveCurrentThought && reasoningTiers.includes(liveCurrentThought)
          ? liveCurrentThought
          : liveThoughts.length > 0
            ? liveThoughts[0]!
            : v.default_tier;
      const modelsLiveMap = bucket ? bucket.modelsLiveByVendor : this.modelsLiveByVendor;
      return {
        id: v.id,
        label: v.label,
        shortLabel: v.short_label,
        reserved: v.reserved,
        exeAvailable: diag ? diag.installed : true,
        modelsLive: modelsLiveMap[v.id] === true || modelIds.length > 0,
        models: modelIds,
        modelLabels,
        defaultModel,
        reasoningTiers,
        defaultTier,
        permModes: v.perm_modes,
        defaultPermMode: v.default_perm_mode,
        supportsFast: v.supports_fast,
        supportsSteer: this.supportsSteer(v.id, execDeviceId),
        capAudio: v.cap_audio,
      };
    });
  }

  async refreshCatalog(force = false, execDeviceId?: string): Promise<void> {
    const targetDev = (execDeviceId ?? '').trim();
    const isScoped = targetDev.length > 0;
    if (!isScoped) this.loading = true;
    const reqParams = isScoped ? { device_id: targetDev, exec_device_id: targetDev } : {};
    try {
      const [catRes, diagRes, agentVendorRes] = await Promise.allSettled([
        rpcClient.call<RawCatalogListResponse>('catalog.list', reqParams),
        isScoped
          ? Promise.resolve(null)
          : rpcClient.call<{ harnesses?: RawHarnessDiagItem[]; items?: RawHarnessDiagItem[] }>(
              'tool.diag.harness', force ? { force: true } : {},
            ),
        rpcClient.call<{ vendors?: RawCatalogVendor[]; items?: RawCatalogVendor[] }>('agent.vendor.list', reqParams),
      ]);
      const extraSteer: Record<string, boolean> = {};
      if (agentVendorRes.status === 'fulfilled') {
        for (const rv of agentVendorRes.value.vendors ?? agentVendorRes.value.items ?? []) {
          const vid = (rv?.id ?? rv?.vendor ?? '').trim().toLowerCase();
          const steer = vid ? parseRawSupportsSteer(rv) : undefined;
          if (vid && steer !== undefined) extraSteer[vid] = steer;
        }
      }
      let shouldMirrorTopLevel = !isScoped;
      if (catRes.status === 'fulfilled') {
        const applied = this.applyCatalogPayload(catRes.value, targetDev, extraSteer);
        shouldMirrorTopLevel = applied.shouldMirrorTopLevel;
        clientDiagRing.record('CLI_PUSH', 6, 'CATALOG_DEVICE_SYNC', {
          exec_dev: applied.bucketDev || 'local',
          count: applied.modelCount,
          src: applied.catalogSource,
          state: applied.targetOffline ? 'offline' : 'online',
        });
      } else if (shouldMirrorTopLevel) {
        if (Object.keys(extraSteer).length > 0) {
          this.supportsSteerByVendor = { ...this.supportsSteerByVendor, ...extraSteer };
        }
        this.lastRefreshedAt = Date.now();
      }
      if (!isScoped && diagRes.status === 'fulfilled' && diagRes.value) {
        const rawList = diagRes.value.harnesses ?? diagRes.value.items;
        if (Array.isArray(rawList)) {
          const map: Record<string, HarnessDiagItem> = {};
          for (const raw of rawList) { const norm = normalizeHarnessDiagItem(raw); map[norm.vendor] = norm; }
          this.harnessDiag = map;
        }
      }
    } finally {
      if (!isScoped) {
        this.loading = false;
        if (this.pendingRefresh) { this.pendingRefresh = false; void this.refreshCatalog(false); }
      }
    }
  }

  async forceRefreshModels(opts?: { deviceId?: string; vendor?: string }): Promise<ForceRefreshModelsResult> {
    const targetDev = (opts?.deviceId ?? '').trim();
    const targetVendor = (opts?.vendor ?? '').trim().toLowerCase();
    const scopeKey = `${targetDev || 'local'}:${targetVendor || 'all'}`;
    if (this.refreshingKey) {
      return { ok: true, newCount: 0, throttled: false, retryAfterMs: 0, probing: true };
    }
    const prevKeys = this.collectModelKeySet(targetDev || undefined, targetVendor || undefined);
    this.refreshingKey = scopeKey;
    this.refreshNotice = null;
    this.refreshError = null;
    this.clearRefreshFallbackTimer();
    try {
      const reqParams: Record<string, unknown> = {
        force: true,
        ...(targetDev ? { device_id: targetDev, exec_device_id: targetDev } : {}),
        ...(targetVendor ? { vendor: targetVendor } : {}),
      };
      const res = await rpcClient.call<RawCatalogListResponse>('catalog.list', reqParams);
      if (Array.isArray(res?.models) || Array.isArray(res?.vendors)) {
        this.applyCatalogPayload(res, targetDev);
      }
      const vendorMeta = targetVendor
        ? (res?.vendors ?? []).find((v) => (v?.id ?? v?.vendor ?? '').trim().toLowerCase() === targetVendor)
        : undefined;
      const throttled = Boolean(res?.throttled ?? vendorMeta?.throttled);
      const retryAfterMs = Number(res?.retry_after_ms ?? vendorMeta?.retry_after_ms ?? 0) || 0;
      const probing = Boolean(res?.refresh_triggered || res?.probing || vendorMeta?.probing);
      if (throttled) {
        this.refreshingKey = null;
        this.pendingForceScope = null;
        this.refreshNotice = `刷新过快，约 ${Math.max(1, Math.ceil(retryAfterMs / 1000))} 秒后可重试`;
        return { ok: true, newCount: 0, throttled: true, retryAfterMs, probing: false };
      }
      const nextKeys = this.collectModelKeySet(targetDev || undefined, targetVendor || undefined);
      let newCount = 0;
      for (const k of nextKeys) {
        if (!prevKeys.has(k)) newCount += 1;
      }
      if (probing) {
        this.pendingForceScope = { deviceId: targetDev, vendor: targetVendor, prevKeys };
        this.refreshFallbackTimer = setTimeout(() => {
          this.refreshFallbackTimer = null;
          const pending = this.pendingForceScope;
          this.pendingForceScope = null;
          if (!pending) {
            this.refreshingKey = null;
            return;
          }
          void this.refreshCatalog(false, pending.deviceId || undefined).finally(() => {
            this.finalizeForceRefresh(pending);
          });
        }, MODEL_REFRESH_FALLBACK_TIMEOUT_MS);
        return { ok: true, newCount, throttled: false, retryAfterMs: 0, probing: true };
      }
      this.refreshingKey = null;
      this.pendingForceScope = null;
      this.refreshNotice = newCount > 0 ? `发现 ${newCount} 个新模型` : '模型列表已是最新';
      return { ok: true, newCount, throttled: false, retryAfterMs: 0, probing: false };
    } catch (err) {
      this.clearRefreshFallbackTimer();
      this.refreshingKey = null;
      this.pendingForceScope = null;
      this.refreshError = err instanceof Error ? err.message : '刷新模型列表失败';
      return { ok: false, newCount: 0, throttled: false, retryAfterMs: 0, probing: false };
    }
  }

  private applyCatalogPayload(
    catVal: RawCatalogListResponse,
    targetDev: string,
    extraSteer?: Record<string, boolean>,
  ): {
    bucketDev: string;
    modelCount: number;
    catalogSource: CatalogSource;
    targetOffline: boolean;
    shouldMirrorTopLevel: boolean;
  } {
    const isScoped = targetDev.length > 0;
    const nextSteer: Record<string, boolean> = {
      ...(isScoped
        ? (this.byDeviceId[targetDev]?.supportsSteerByVendor ?? this.supportsSteerByVendor)
        : this.supportsSteerByVendor),
      ...(extraSteer ?? {}),
    };
    const modelsByVendor: Record<string, LiveModelOption[]> = {};
    const defaultModelByVendor: Record<string, string> = {};
    const thoughtLevelsByVendor: Record<string, string[]> = {};
    const currentThoughtByVendor: Record<string, string> = {};
    const modelsLiveByVendor: Record<string, boolean> = {};
    let modelCount = 0;
    for (const m of catVal.models ?? []) {
      if (!m?.vendor || !m.id) continue;
      (modelsByVendor[m.vendor] ??= []).push({
        id: m.id,
        display_name: (m.display_name || m.id).trim(),
        context_window: typeof m.context_window === 'number' ? m.context_window : undefined,
      });
      modelCount += 1;
    }
    for (const rv of catVal.vendors ?? []) {
      const vid = (rv?.id ?? rv?.vendor ?? '').trim().toLowerCase();
      if (!vid) continue;
      const isLive = Boolean(rv.models_live) || (modelsByVendor[vid]?.length ?? 0) > 0;
      modelsLiveByVendor[vid] = isLive;
      if (isLive && rv.default_model) defaultModelByVendor[vid] = rv.default_model;
      if (Array.isArray(rv.thought_levels)) {
        const levels = rv.thought_levels.map((lv) => String(lv ?? '').trim().toLowerCase()).filter(Boolean);
        if (levels.length > 0) thoughtLevelsByVendor[vid] = levels;
      }
      if (typeof rv.current_thought_level === 'string' && rv.current_thought_level.trim()) {
        currentThoughtByVendor[vid] = rv.current_thought_level.trim().toLowerCase();
      }
      const steer = parseRawSupportsSteer(rv);
      if (steer !== undefined) nextSteer[vid] = steer;
    }
    const resolvedDev = String(catVal.target_device_id ?? catVal.device_id ?? targetDev).trim();
    const catalogSource = normalizeCatalogSource(catVal.catalog_source, isScoped ? 'peer_proxy' : 'local');
    const targetOffline = Boolean(catVal.target_offline);
    const shouldMirrorTopLevel =
      !isScoped || catalogSource === 'local' || (catalogSource === 'static_fallback' && !targetOffline);
    const bucketDev = resolvedDev || targetDev;
    if (bucketDev) {
      const bucket: DeviceCatalogBucket = {
        deviceId: bucketDev, modelsByVendor, defaultModelByVendor, thoughtLevelsByVendor,
        currentThoughtByVendor, modelsLiveByVendor, supportsSteerByVendor: nextSteer,
        catalogSource, targetOffline, fetchedAt: Date.now(),
      };
      this.byDeviceId = isScoped && targetDev !== bucketDev
        ? { ...this.byDeviceId, [targetDev]: bucket, [bucketDev]: bucket }
        : { ...this.byDeviceId, [bucketDev]: bucket };
    }
    if (shouldMirrorTopLevel) {
      this.liveModelsByVendor = modelsByVendor;
      this.liveDefaultModelByVendor = defaultModelByVendor;
      this.liveThoughtLevelsByVendor = thoughtLevelsByVendor;
      this.liveCurrentThoughtByVendor = currentThoughtByVendor;
      this.modelsLiveByVendor = modelsLiveByVendor;
      this.supportsSteerByVendor = nextSteer;
      this.lastRefreshedAt = Date.now();
      if (Array.isArray(catVal.hidden_model_keys)) {
        this.hiddenModelKeys = catVal.hidden_model_keys.map((k) => String(k ?? '').trim()).filter(Boolean);
      }
    }
    return { bucketDev, modelCount, catalogSource, targetOffline, shouldMirrorTopLevel };
  }

  /**
   * Resolve effective permission mode while preserving any already-configured
   * Bot permission mode (BF-268 guard: never downgrade turbo -> auto/default).
   */
  resolvePreservedPermMode(vendorId: VendorId, existingPermMode?: string): string {
    if (existingPermMode && existingPermMode.trim().length > 0) {
      return existingPermMode;
    }
    return this.getVendor(vendorId)?.default_perm_mode ?? 'default';
  }

}

export const catalogStore = new CatalogStore();

export function buildLiveVendorCatalogForDevice(execDeviceId?: string | null): DeviceVendorCapability[] {
  return catalogStore.buildLiveVendorCatalogForDevice(execDeviceId);
}
