import { VENDORS, type VendorId, type VendorPermMode } from '@botflow/core/protocol';
import { t } from '../../../lib/i18n/index.svelte';
import { callSettingsRpc } from '../../../bindings/actions/settings_rpc_actions';
import { buildLiveVendorCatalogForDevice, catalogStore } from '../../../bindings/catalog.svelte';
import { workspaceStore, type BotItem } from '../../../bindings/workspace.svelte';
import { normalizeModelTierSelection, resolveModelTierOptions, type CodexServiceTier, type ComposerVendorCapability } from '../../chat';

const VENDOR_SET: ReadonlySet<string> = new Set(VENDORS.map((v) => v.id));
const isVendorId = (v: unknown): v is VendorId => typeof v === 'string' && VENDOR_SET.has(v);
const toIntProjId = (projId?: number | null): number => (typeof projId === 'number' && Number.isSafeInteger(projId) && projId > 0 ? projId : 0);

export interface ProjectBotBucket { projId: number; projName: string; workdir: string; bots: BotItem[]; }
export interface BotModelSelection { vendor: VendorId; model: string; tier: string; serviceTier?: CodexServiceTier; }
export type BrowserAclMode = 'whitelist' | 'blacklist';
export interface BrowserAclRule { id: number; projId: number; mode: BrowserAclMode; pattern: string; action: 'allow' | 'block'; enabled: boolean; }
export interface SaveBrowserAclRuleInput { id?: number; projId: number; mode: BrowserAclMode; pattern: string; enabled?: boolean; }

export const getVendorPermModes = (vendor: VendorId): readonly VendorPermMode[] => catalogStore.getVendor(vendor)?.perm_modes ?? [];

export function resolveBotEffectivePermMode(bot: BotItem): string {
  const cap = catalogStore.getVendor(bot.vendor);
  const modes = cap?.perm_modes ?? [];
  if (bot.permMode && modes.some((m) => m.id === bot.permMode)) return bot.permMode;
  return cap?.default_perm_mode ?? modes[0]?.id ?? bot.permMode ?? 'default';
}

export async function applyBotPermUpdate(bot: BotItem, permMode: string): Promise<void> {
  await workspaceStore.updateBot(bot.id, { permMode });
}

export function groupBotsByProject(projId?: number | null): ProjectBotBucket[] {
  const buckets = new Map<number, ProjectBotBucket>();
  for (const proj of workspaceStore.projects) {
    if (!projId || proj.id === projId) {
      buckets.set(proj.id, { projId: proj.id, projName: proj.name, workdir: proj.workspacePath, bots: [] });
    }
  }
  const sourceBots = projId ? workspaceStore.botsByProject(projId, false) : workspaceStore.bots.filter((b) => !b.hidden);
  for (const bot of sourceBots) {
    let bucket = buckets.get(bot.projId);
    if (!bucket) {
      const p = workspaceStore.getProject(bot.projId);
      bucket = { projId: bot.projId, projName: p?.name ?? t('项目 #{id}', { id: bot.projId }), workdir: p?.workspacePath ?? '', bots: [] };
      buckets.set(bot.projId, bucket);
    }
    bucket.bots.push(bot);
  }
  return Array.from(buckets.values());
}

export const resolveBotGroupLabel = (bot: BotItem): string =>
  (bot.groupId && workspaceStore.groups.find((item) => item.id === bot.groupId)?.name) || t('默认');

export function resolveBotModel(bot: BotItem): BotModelSelection {
  const meta = buildLiveVendorCatalogForDevice(bot.execDeviceId).find((v) => v.id === bot.vendor);
  const resolved = resolveModelTierOptions({ vendor: bot.vendor, model: bot.model || meta?.defaultModel || '', tier: bot.reasoningTier, meta });
  return {
    vendor: bot.vendor, model: resolved.modelId, tier: resolved.effectiveTier,
    serviceTier: bot.vendor === 'codex' ? ((bot.serviceTier as CodexServiceTier) ?? '') : '',
  };
}

export function buildModelOptions(currentModel: string, meta?: ComposerVendorCapability): string[] {
  const base = meta?.models ? [...meta.models] : [];
  if (currentModel && !base.includes(currentModel)) return [currentModel, ...base];
  return base.length > 0 ? base : currentModel ? [currentModel] : [];
}

export async function applyBotModelUpdate(bot: BotItem, next: BotModelSelection, changed?: 'model' | 'tier' | 'vendor'): Promise<'live'> {
  const safeVendor: VendorId = isVendorId(next.vendor) ? next.vendor : bot.vendor;
  const meta = buildLiveVendorCatalogForDevice(bot.execDeviceId).find((v) => v.id === safeVendor) ?? null;
  const norm = normalizeModelTierSelection({ vendor: safeVendor, model: next.model, tier: next.tier, changed, meta });
  await workspaceStore.updateBot(bot.id, {
    vendor: safeVendor, model: norm.model, reasoningTier: norm.tier,
    serviceTier: safeVendor === 'codex' ? (next.serviceTier ?? '') : '',
  });
  return 'live';
}

export async function batchApplyBotModels(bots: readonly BotItem[], override: BotModelSelection): Promise<void> {
  for (const bot of bots) await applyBotModelUpdate(bot, override);
}

export function parseModelImportJson(rawText: string): Array<{ botId: string; override: BotModelSelection }> {
  const parsed: unknown = JSON.parse(rawText);
  const out: Array<{ botId: string; override: BotModelSelection }> = [];
  const pushRow = (botId: string, rec: Record<string, unknown>): void => {
    if (!botId) return;
    const rawVendor = typeof rec.vendor === 'string' && rec.vendor.trim() ? rec.vendor.trim() : 'agy';
    const vendor: VendorId = isVendorId(rawVendor) ? rawVendor : 'agy';
    const model = typeof rec.model === 'string' && rec.model.trim() ? rec.model.trim() : catalogStore.getLiveDefaultModel(vendor);
    const tier = typeof rec.tier === 'string' && rec.tier.trim() ? rec.tier.trim() : 'medium';
    out.push({ botId, override: { vendor, model, tier } });
  };
  const rows = Array.isArray(parsed)
    ? parsed
    : parsed && typeof parsed === 'object' && Array.isArray((parsed as Record<string, unknown>).bots)
      ? ((parsed as Record<string, unknown>).bots as unknown[])
      : null;
  if (rows) {
    for (const item of rows) {
      if (item && typeof item === 'object') {
        const rec = item as Record<string, unknown>;
        pushRow(String(rec.bot_id ?? rec.botId ?? rec.id ?? ''), rec);
      }
    }
    return out;
  }
  if (parsed && typeof parsed === 'object') {
    for (const [k, v] of Object.entries(parsed as Record<string, unknown>)) {
      if (v && typeof v === 'object' && !Array.isArray(v)) pushRow(k, v as Record<string, unknown>);
    }
  }
  return out;
}

export async function importBotModelsFromJson(rawText: string): Promise<{ total: number; applied: number }> {
  const entries = parseModelImportJson(rawText);
  let applied = 0;
  for (const entry of entries) {
    const bot = workspaceStore.getBot(Number(entry.botId));
    if (bot) {
      await applyBotModelUpdate(bot, entry.override);
      applied += 1;
    }
  }
  return { total: entries.length, applied };
}

export function buildModelTemplateJson(bots: readonly BotItem[]): string {
  const entries = bots.length > 0
    ? bots.map((b) => {
        const cur = resolveBotModel(b);
        return { bot_id: b.id, name: b.name, vendor: cur.vendor, model: cur.model, tier: cur.tier };
      })
    : [{ bot_id: 101, name: t('示例 Bot'), vendor: 'agy', model: catalogStore.getLiveDefaultModel('agy'), tier: 'medium' }];
  return JSON.stringify({ bots: entries }, null, 2);
}

export function triggerJsonDownload(filename: string, content: string): void {
  if (typeof document === 'undefined' || typeof URL === 'undefined' || typeof URL.createObjectURL !== 'function') return;
  const url = URL.createObjectURL(new Blob([content], { type: 'application/json;charset=utf-8' }));
  const a = document.createElement('a');
  a.href = url;
  a.download = filename;
  a.click();
  if (typeof URL.revokeObjectURL === 'function') URL.revokeObjectURL(url);
}

export async function fetchBrowserAclRules(projId?: number | null): Promise<BrowserAclRule[]> {
  const pid = toIntProjId(projId);
  const res = await callSettingsRpc<{ rules?: Record<string, unknown>[]; items?: Record<string, unknown>[] }>('tool.browser.acl.list', pid > 0 ? { proj_id: pid } : {});
  const rows = Array.isArray(res?.rules) ? res.rules : Array.isArray(res?.items) ? res.items : [];
  return rows.filter((r) => typeof r.pattern === 'string' && r.pattern.length > 0).map((r) => {
    const m = typeof r.mode === 'string' ? r.mode.trim().toLowerCase() : '';
    const eff = typeof r.effect === 'string' ? r.effect.trim().toLowerCase() : '';
    const isBlock = m === 'blacklist' || m === 'deny' || eff === 'deny' || (!m && r.action === 'block');
    const isAllow = !isBlock && (m === 'whitelist' || m === 'allow' || (!m && r.action === 'allow'));
    return {
      id: typeof r.id === 'number' && Number.isSafeInteger(r.id) && r.id > 0 ? r.id : 0,
      projId: typeof r.proj_id === 'number' && Number.isSafeInteger(r.proj_id) && r.proj_id > 0 ? r.proj_id : pid,
      mode: isAllow ? 'whitelist' : 'blacklist', pattern: String(r.pattern), action: isAllow ? 'allow' : 'block', enabled: r.enabled !== false,
    };
  });
}

export async function saveBrowserAclRule(params: SaveBrowserAclRuleInput): Promise<number> {
  const pid = toIntProjId(params.projId);
  const pattern = params.pattern.trim();
  if (pid <= 0) throw new Error(t('请先选择项目'));
  if (!pattern) throw new Error(t('请输入 URL 或域名规则模式'));
  const res = await callSettingsRpc<{ ok?: boolean; id?: number }>('tool.browser.acl.set', {
    proj_id: pid, mode: params.mode, pattern, enabled: params.enabled !== false,
    ...(typeof params.id === 'number' && Number.isSafeInteger(params.id) && params.id > 0 ? { id: params.id } : {}),
  });
  return typeof res?.id === 'number' && Number.isFinite(res.id) ? res.id : (params.id ?? 0);
}

export async function deleteBrowserAclRule(id: number, projId?: number | null): Promise<void> {
  if (!Number.isSafeInteger(id) || id <= 0) throw new Error(t('无效的 ACL 规则 ID'));
  const pid = toIntProjId(projId);
  await callSettingsRpc('tool.browser.acl.delete', pid > 0 ? { id, proj_id: pid } : { id });
}

export {
  applyBotExecDeviceSwitch, batchApplyBotExecDevices, normalizeNodeOsFamily, resetExecSwitchGuardThrottle,
  resolveBotExecDeviceId, type BatchExecDeviceResult, type BotExecDeviceSwitchResult, type BusyExecDevicePlan,
  type NodeOsFamily, type PendingBusyExecSwitch,
} from './bot_exec_switch';
