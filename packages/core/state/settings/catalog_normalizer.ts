/** Pure catalog payload normalization (L1 pure TS, BF-871 canonical snake_case). */
import type { VendorId } from '@botflow/core/protocol';

export interface RawHarnessDiagItem {
  vendor: string; cli?: string; path?: string; binPath?: string; status?: string;
  logged_in?: boolean; installed?: boolean; enabled?: boolean; version?: string; loginShell?: string; error?: string;
}
export interface HarnessDiagItem {
  vendor: VendorId; cli?: string; installed: boolean; ready: boolean; unauthenticated: boolean;
  status: 'ok' | 'unauthenticated' | 'missing'; loggedIn: boolean; enabled: boolean;
  version: string; binPath: string; loginShell?: string; error?: string;
}
export interface LiveModelOption { id: string; display_name: string; context_window?: number; }
export type CatalogSource = 'local' | 'peer_proxy' | 'primary_fallback' | 'static_fallback';
export interface RawCatalogModelItem { vendor?: string; id?: string; display_name?: string; context_window?: number; }
export interface RawCatalogVendorItem {
  id?: string; vendor?: string; models_live?: boolean; default_model?: string; tier_options?: unknown[];
  thought_levels?: unknown[]; current_thought_level?: string; supports_steer?: boolean; supportsSteer?: boolean;
  steer?: boolean; steer_mode?: string; throttled?: boolean; retry_after_ms?: number; probing?: boolean;
}
export interface RawCatalogListPayload {
  models?: RawCatalogModelItem[]; vendors?: RawCatalogVendorItem[]; target_device_id?: string; device_id?: string;
  catalog_source?: string; target_offline?: boolean; hidden_model_keys?: unknown[];
  throttled?: boolean; retry_after_ms?: number; refresh_triggered?: boolean; probing?: boolean;
}
export interface ParsedCatalogPayload {
  modelsByVendor: Record<string, LiveModelOption[]>; defaultModelByVendor: Record<string, string>;
  thoughtLevelsByVendor: Record<string, string[]>; currentThoughtByVendor: Record<string, string>;
  modelsLiveByVendor: Record<string, boolean>; supportsSteerByVendor: Record<string, boolean>;
  modelCount: number; bucketDev: string; catalogSource: CatalogSource; targetOffline: boolean;
  shouldMirrorTopLevel: boolean; hiddenModelKeys: string[] | null;
}

const VALID_SOURCES = new Set<CatalogSource>(['local', 'peer_proxy', 'primary_fallback', 'static_fallback']);

export function normalizeHarnessDiagItem(item: RawHarnessDiagItem): HarnessDiagItem {
  const binPath = (item.path || item.binPath || '').trim();
  const unauthenticated = item.status === 'unauthenticated' || (item.logged_in === false && Boolean(binPath));
  const ready = item.status === 'ok' || (item.status === undefined && Boolean(item.installed) && !unauthenticated);
  const status: 'ok' | 'unauthenticated' | 'missing' = ready ? 'ok' : unauthenticated ? 'unauthenticated' : 'missing';
  return {
    vendor: item.vendor as VendorId, cli: item.cli, installed: ready || unauthenticated, ready, unauthenticated, status,
    loggedIn: ready && !unauthenticated, enabled: item.enabled ?? ready, version: (item.version || '').trim(),
    binPath, loginShell: item.loginShell, error: item.error,
  };
}

export const normalizeCatalogSource = (raw: unknown, fallback: CatalogSource): CatalogSource =>
  typeof raw === 'string' && VALID_SOURCES.has(raw.trim().toLowerCase() as CatalogSource) ? (raw.trim().toLowerCase() as CatalogSource) : fallback;

export function parseRawSupportsSteer(rv: RawCatalogVendorItem | null | undefined): boolean | undefined {
  if (!rv || typeof rv !== 'object') return undefined;
  const direct = rv.supports_steer ?? rv.supportsSteer ?? rv.steer;
  if (typeof direct === 'boolean') return direct;
  if (typeof rv.steer_mode !== 'string') return undefined;
  const mode = rv.steer_mode.trim().toLowerCase();
  return mode === 'none' || mode === 'false' || mode === '0' ? false : mode.length > 0 ? true : undefined;
}

export function parseCatalogListPayload(
  catVal: RawCatalogListPayload, targetDev: string,
  baseSteer: Readonly<Record<string, boolean>>, extraSteer?: Readonly<Record<string, boolean>>,
): ParsedCatalogPayload {
  const isScoped = targetDev.length > 0;
  const supportsSteerByVendor: Record<string, boolean> = { ...baseSteer, ...(extraSteer ?? {}) };
  const modelsByVendor: Record<string, LiveModelOption[]> = {};
  const defaultModelByVendor: Record<string, string> = {};
  const thoughtLevelsByVendor: Record<string, string[]> = {};
  const currentThoughtByVendor: Record<string, string> = {};
  const modelsLiveByVendor: Record<string, boolean> = {};
  let modelCount = 0;
  for (const m of catVal.models ?? []) {
    if (!m?.vendor || !m.id) continue;
    (modelsByVendor[m.vendor] ??= []).push({ id: m.id, display_name: (m.display_name || m.id).trim(), context_window: typeof m.context_window === 'number' ? m.context_window : undefined });
    modelCount += 1;
  }
  for (const rv of catVal.vendors ?? []) {
    const vid = (rv?.id ?? rv?.vendor ?? '').trim().toLowerCase();
    if (!vid) continue;
    const isLive = Boolean(rv.models_live) || (modelsByVendor[vid]?.length ?? 0) > 0;
    modelsLiveByVendor[vid] = isLive;
    if (isLive && rv.default_model) defaultModelByVendor[vid] = rv.default_model;
    const rawTiers = Array.isArray(rv.tier_options) && rv.tier_options.length > 0 ? rv.tier_options : rv.thought_levels;
    const levels = Array.isArray(rawTiers) ? rawTiers.map((lv) => String(lv ?? '').trim().toLowerCase()).filter(Boolean) : [];
    if (levels.length > 0) thoughtLevelsByVendor[vid] = levels;
    if (typeof rv.current_thought_level === 'string' && rv.current_thought_level.trim()) currentThoughtByVendor[vid] = rv.current_thought_level.trim().toLowerCase();
    const steer = parseRawSupportsSteer(rv);
    if (steer !== undefined) supportsSteerByVendor[vid] = steer;
  }
  const catalogSource = normalizeCatalogSource(catVal.catalog_source, isScoped ? 'peer_proxy' : 'local');
  const targetOffline = Boolean(catVal.target_offline);
  return {
    modelsByVendor, defaultModelByVendor, thoughtLevelsByVendor, currentThoughtByVendor, modelsLiveByVendor, supportsSteerByVendor,
    modelCount, bucketDev: String(catVal.target_device_id ?? catVal.device_id ?? targetDev).trim() || targetDev,
    catalogSource, targetOffline, shouldMirrorTopLevel: !isScoped || catalogSource === 'local' || (catalogSource === 'static_fallback' && !targetOffline),
    hiddenModelKeys: Array.isArray(catVal.hidden_model_keys) ? catVal.hidden_model_keys.map((k) => String(k ?? '').trim()).filter(Boolean) : null,
  };
}

export function buildVendorCapabilityItem<TVendor extends {
  readonly id: VendorId; readonly label: string; readonly short_label: string; readonly reserved: boolean;
  readonly reasoning_tiers: readonly string[]; readonly default_tier: string;
  readonly perm_modes: readonly unknown[]; readonly default_perm_mode: string; readonly supports_fast: boolean; readonly cap_audio: boolean;
}>(v: TVendor, opts: {
  liveModels: readonly LiveModelOption[]; diag?: HarnessDiagItem; defaultModel: string;
  liveThoughts: readonly string[]; liveCurrentThought: string; modelsLive: boolean; supportsSteer: boolean;
}) {
  const modelLabels: Record<string, string> = {};
  const modelIds = opts.liveModels.map((m) => (m.display_name && (modelLabels[m.id] = m.display_name), m.id));
  const reasoningTiers = opts.liveThoughts.length > 0 ? opts.liveThoughts : v.reasoning_tiers;
  const defaultTier = opts.liveCurrentThought && reasoningTiers.includes(opts.liveCurrentThought) ? opts.liveCurrentThought : (opts.liveThoughts[0] ?? v.default_tier);
  return {
    id: v.id, label: v.label, shortLabel: v.short_label, reserved: v.reserved, exeAvailable: opts.diag ? opts.diag.installed : true,
    modelsLive: opts.modelsLive || modelIds.length > 0, models: modelIds, modelLabels, defaultModel: opts.defaultModel,
    reasoningTiers, defaultTier, permModes: v.perm_modes, defaultPermMode: v.default_perm_mode,
    supportsFast: v.supports_fast, supportsSteer: opts.supportsSteer, capAudio: v.cap_audio,
  };
}
