import { BF_ERRORS } from '../../gen/rpc.gen';
import { VENDORS, type VendorId, type VendorPermMode } from '../../gen/vendors.gen';
import { clientDiagRing } from '../../lib/client-diag-ring';
import { t } from '../../lib/i18n/index.svelte';
import { rpcClient, RpcError } from '../../rpc/client';
import { buildLiveVendorCatalogForDevice, catalogStore } from '../../stores/catalog.svelte';
import {
  clusterStore,
  formatDeviceLabel,
  isNodeHarnessReady,
  mapExecSwitchError,
  type ClusterNode,
} from '../../stores/cluster.svelte';
import { presenceStore } from '../../stores/presence.svelte';
import { workspaceStore, type BotItem } from '../../stores/workspace.svelte';
import {
  normalizeModelTierSelection,
  resolveModelTierOptions,
  type CodexServiceTier,
  type ComposerVendorCapability,
} from '../chat/composer-selection';

const VENDOR_SET: ReadonlySet<string> = new Set(VENDORS.map((v) => v.id));

function isVendorId(v: unknown): v is VendorId {
  return typeof v === 'string' && VENDOR_SET.has(v);
}

export interface ProjectBotBucket { projId: number; projName: string; workdir: string; bots: BotItem[]; }
export interface BotModelSelection { vendor: VendorId; model: string; tier: string; serviceTier?: CodexServiceTier; }
export type BrowserAclMode = 'whitelist' | 'blacklist';
export interface BrowserAclRule { id: number; projId: number; mode: BrowserAclMode; pattern: string; action: 'allow' | 'block'; enabled: boolean; }
export interface BudgetSummary { scopeType: 'proj' | 'daily_global' | 'task'; scopeId: number; warnUsd: number; blockUsd: number; warnTokens: number; enabled: boolean; }
export interface SaveBudgetInput { warnUsd: number; blockUsd: number; warnTokens?: number; enabled: boolean; }

export function getVendorPermModes(vendor: VendorId): readonly VendorPermMode[] {
  return catalogStore.getVendor(vendor)?.perm_modes ?? [];
}

export function resolveBotEffectivePermMode(bot: BotItem): string {
  const cap = catalogStore.getVendor(bot.vendor);
  const modes = cap?.perm_modes ?? [];
  if (bot.permMode && modes.some((m) => m.id === bot.permMode)) {
    return bot.permMode;
  }
  return cap?.default_perm_mode ?? modes[0]?.id ?? bot.permMode ?? 'default';
}

export async function applyBotPermUpdate(bot: BotItem, permMode: string): Promise<void> {
  await workspaceStore.updateBot(bot.id, { permMode });
}

export function groupBotsByProject(projId?: number | null): ProjectBotBucket[] {
  const buckets = new Map<number, ProjectBotBucket>();
  for (const proj of workspaceStore.projects) {
    if (projId && proj.id !== projId) continue;
    buckets.set(proj.id, {
      projId: proj.id,
      projName: proj.name,
      workdir: proj.workspacePath,
      bots: [],
    });
  }
  const sourceBots = projId
    ? workspaceStore.botsByProject(projId, false)
    : workspaceStore.bots.filter((b) => !b.hidden);
  for (const bot of sourceBots) {
    const existing = buckets.get(bot.projId);
    if (existing) {
      existing.bots.push(bot);
    } else {
      const p = workspaceStore.getProject(bot.projId);
      buckets.set(bot.projId, {
        projId: bot.projId,
        projName: p?.name ?? t('项目 #{id}', { id: bot.projId }),
        workdir: p?.workspacePath ?? '',
        bots: [bot],
      });
    }
  }
  return Array.from(buckets.values());
}

export function resolveBotGroupLabel(bot: BotItem): string {
  if (!bot.groupId) return t('默认');
  const g = workspaceStore.groups.find((item) => item.id === bot.groupId);
  return g?.name || t('默认');
}

export function resolveBotModel(bot: BotItem): BotModelSelection {
  const catalog = buildLiveVendorCatalogForDevice(bot.execDeviceId);
  const meta = catalog.find((v) => v.id === bot.vendor);
  const rawModel = bot.model || meta?.defaultModel || '';
  const resolved = resolveModelTierOptions({
    vendor: bot.vendor,
    model: rawModel,
    tier: bot.reasoningTier,
    meta,
  });
  const serviceTier: CodexServiceTier =
    bot.vendor === 'codex' ? ((bot.serviceTier as CodexServiceTier) ?? '') : '';
  return {
    vendor: bot.vendor,
    model: resolved.modelId,
    tier: resolved.effectiveTier,
    serviceTier,
  };
}

export function buildModelOptions(
  currentModel: string,
  meta?: ComposerVendorCapability,
): string[] {
  const base = meta?.models ? [...meta.models] : [];
  if (currentModel && !base.includes(currentModel)) {
    return [currentModel, ...base];
  }
  return base.length > 0 ? base : currentModel ? [currentModel] : [];
}

export async function applyBotModelUpdate(
  bot: BotItem,
  next: BotModelSelection,
  changed?: 'model' | 'tier' | 'vendor',
): Promise<'live'> {
  const safeVendor: VendorId = isVendorId(next.vendor) ? next.vendor : bot.vendor;
  const meta = buildLiveVendorCatalogForDevice(bot.execDeviceId).find((v) => v.id === safeVendor) ?? null;
  const norm = normalizeModelTierSelection({
    vendor: safeVendor,
    model: next.model,
    tier: next.tier,
    changed,
    meta,
  });
  const serviceTier: CodexServiceTier = safeVendor === 'codex' ? (next.serviceTier ?? '') : '';
  await workspaceStore.updateBot(bot.id, {
    vendor: safeVendor,
    model: norm.model,
    reasoningTier: norm.tier,
    serviceTier,
  });
  return 'live';
}

export async function batchApplyBotModels(
  bots: readonly BotItem[],
  override: BotModelSelection,
): Promise<void> {
  for (const bot of bots) {
    await applyBotModelUpdate(bot, override);
  }
}

export async function importBotModelsFromJson(
  rawText: string,
): Promise<{ total: number; applied: number }> {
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
  const entries =
    bots.length > 0
      ? bots.map((b) => {
          const cur = resolveBotModel(b);
          return {
            bot_id: b.id,
            name: b.name,
            vendor: cur.vendor,
            model: cur.model,
            tier: cur.tier,
          };
        })
      : [
          {
            bot_id: 101,
            name: t('示例 Bot'),
            vendor: 'agy',
            model: catalogStore.getLiveDefaultModel('agy'),
            tier: 'medium',
          },
        ];
  return JSON.stringify({ bots: entries }, null, 2);
}

export function parseModelImportJson(
  rawText: string,
): Array<{ botId: string; override: BotModelSelection }> {
  const parsed: unknown = JSON.parse(rawText);
  const out: Array<{ botId: string; override: BotModelSelection }> = [];
  const pushRow = (botId: string, rec: Record<string, unknown>): void => {
    if (!botId) return;
    const rawVendor = typeof rec.vendor === 'string' && rec.vendor.trim() ? rec.vendor.trim() : 'agy';
    const vendor: VendorId = isVendorId(rawVendor) ? rawVendor : 'agy';
    const model =
      typeof rec.model === 'string' && rec.model.trim()
        ? rec.model.trim()
        : catalogStore.getLiveDefaultModel(vendor);
    const tier = typeof rec.tier === 'string' && rec.tier.trim() ? rec.tier.trim() : 'medium';
    out.push({ botId, override: { vendor, model, tier } });
  };

  if (Array.isArray(parsed)) {
    for (const item of parsed) {
      if (typeof item === 'object' && item !== null) {
        const rec = item as Record<string, unknown>;
        pushRow(String(rec.bot_id ?? rec.botId ?? rec.id ?? ''), rec);
      }
    }
    return out;
  }
  if (typeof parsed === 'object' && parsed !== null) {
    const obj = parsed as Record<string, unknown>;
    if (Array.isArray(obj.bots)) {
      return parseModelImportJson(JSON.stringify(obj.bots));
    }
    for (const [k, v] of Object.entries(obj)) {
      if (typeof v === 'object' && v !== null && !Array.isArray(v)) {
        pushRow(k, v as Record<string, unknown>);
      }
    }
  }
  return out;
}

export function triggerJsonDownload(filename: string, content: string): void {
  if (
    typeof document === 'undefined' ||
    typeof URL === 'undefined' ||
    typeof URL.createObjectURL !== 'function'
  ) {
    return;
  }
  const blob = new Blob([content], { type: 'application/json;charset=utf-8' });
  const url = URL.createObjectURL(blob);
  const a = document.createElement('a');
  a.href = url;
  a.download = filename;
  a.click();
  if (typeof URL.revokeObjectURL === 'function') URL.revokeObjectURL(url);
}

function toIntProjId(projId?: number | null): number {
  return typeof projId === 'number' && Number.isSafeInteger(projId) && projId > 0 ? projId : 0;
}

export function buildBudgetSetPayload(
  projId: number | null | undefined,
  input: SaveBudgetInput,
): {
  scope_type: 'proj' | 'daily_global';
  scope_id: number;
  warn_usd: number;
  block_usd: number;
  warn_tokens: number;
  enabled: boolean;
} {
  const pid = toIntProjId(projId);
  const warnUsd = Number.isFinite(input.warnUsd) && input.warnUsd >= 0 ? input.warnUsd : 0;
  const blockUsd = Number.isFinite(input.blockUsd) && input.blockUsd >= 0 ? input.blockUsd : 0;
  const warnTokens =
    typeof input.warnTokens === 'number' &&
    Number.isFinite(input.warnTokens) &&
    input.warnTokens > 0
      ? Math.trunc(input.warnTokens)
      : 0;
  return {
    scope_type: pid > 0 ? 'proj' : 'daily_global',
    scope_id: pid,
    warn_usd: warnUsd,
    block_usd: blockUsd,
    warn_tokens: warnTokens,
    enabled: Boolean(input.enabled),
  };
}

export async function saveBudgetSummary(
  projId: number | null | undefined,
  input: SaveBudgetInput,
): Promise<void> {
  await rpcClient.call('acct.budget.set', buildBudgetSetPayload(projId, input));
}

/**
 * Maps legacy v2 `acct.budget.list` directly to P3 `acct.budget.get`.
 */
export async function fetchBudgetSummary(projId?: number | null): Promise<BudgetSummary | null> {
  const pid = toIntProjId(projId);
  const targetScope = pid > 0 ? 'proj' : 'daily_global';
  const res = await rpcClient.call<Record<string, unknown>>(
    'acct.budget.get',
    pid > 0 ? { proj_id: pid, scope_type: 'proj', scope_id: pid } : { scope_type: 'daily_global' },
  );
  if (!res) return null;
  const list = Array.isArray(res.budgets) ? (res.budgets as Array<Record<string, unknown>>) : null;
  const hit = list
    ? list.find((row) => {
        const scope = typeof row.scope_type === 'string' ? row.scope_type : '';
        const sid = Number(row.scope_id ?? 0);
        return scope === targetScope && sid === pid;
      }) ?? list[0]
    : res;
  if (!hit) return null;
  const warnUsd = Number(hit.warn_usd ?? hit.dailyLimitUsd ?? hit.daily_limit_usd ?? 0);
  const blockUsd = Number(hit.block_usd ?? hit.projectLimitUsd ?? hit.project_limit_usd ?? 0);
  return {
    scopeType:
      hit.scope_type === 'proj' || hit.scope_type === 'daily_global' || hit.scope_type === 'task'
        ? hit.scope_type
        : targetScope,
    scopeId: Number(hit.scope_id ?? pid) || 0,
    warnUsd: Number.isFinite(warnUsd) ? warnUsd : 0,
    blockUsd: Number.isFinite(blockUsd) ? blockUsd : 0,
    warnTokens:
      typeof hit.warn_tokens === 'number' && Number.isFinite(hit.warn_tokens)
        ? Math.max(0, Math.trunc(hit.warn_tokens))
        : 0,
    enabled: hit.enabled !== false && hit.block_on_exceed !== false,
  };
}

export async function fetchBrowserAclRules(projId?: number | null): Promise<BrowserAclRule[]> {
  const pid = toIntProjId(projId);
  type RawAclRow = { id?: number; proj_id?: number; mode?: string; effect?: string; pattern?: string; enabled?: boolean; action?: string };
  const res = await rpcClient.call<{ rules?: RawAclRow[]; items?: RawAclRow[] }>('tool.browser.acl.list', pid > 0 ? { proj_id: pid } : {});
  const rules = Array.isArray(res?.rules) ? res.rules : Array.isArray(res?.items) ? res.items : [];
  return rules
    .filter((r) => typeof r.pattern === 'string' && r.pattern.length > 0)
    .map((r) => {
      const rawMode = typeof r.mode === 'string' ? r.mode.trim().toLowerCase() : '';
      const rawEffect = typeof r.effect === 'string' ? r.effect.trim().toLowerCase() : '';
      const isBlock = rawMode === 'blacklist' || rawMode === 'deny' || rawEffect === 'deny' || (!rawMode && r.action === 'block');
      const isAllow = !isBlock && (rawMode === 'whitelist' || rawMode === 'allow' || (!rawMode && r.action === 'allow'));
      const ruleId = typeof r.id === 'number' && Number.isSafeInteger(r.id) && r.id > 0 ? r.id : 0;
      return {
        id: ruleId,
        projId: typeof r.proj_id === 'number' && Number.isSafeInteger(r.proj_id) && r.proj_id > 0 ? r.proj_id : pid,
        mode: isAllow ? 'whitelist' : 'blacklist',
        pattern: r.pattern!,
        action: isAllow ? 'allow' : 'block',
        enabled: r.enabled !== false,
      };
    });
}

export interface SaveBrowserAclRuleInput { id?: number; projId: number; mode: BrowserAclMode; pattern: string; enabled?: boolean; }

export async function saveBrowserAclRule(params: SaveBrowserAclRuleInput): Promise<number> {
  const pid = toIntProjId(params.projId);
  const pattern = params.pattern.trim();
  if (pid <= 0) {
    throw new Error(t('请先选择项目'));
  }
  if (!pattern) {
    throw new Error(t('请输入 URL 或域名规则模式'));
  }
  const payload: Record<string, unknown> = {
    proj_id: pid,
    mode: params.mode,
    pattern,
    enabled: params.enabled !== false,
  };
  if (typeof params.id === 'number' && Number.isSafeInteger(params.id) && params.id > 0) {
    payload.id = params.id;
  }
  const res = await rpcClient.call<{ ok?: boolean; id?: number }>('tool.browser.acl.set', payload);
  return typeof res?.id === 'number' && Number.isFinite(res.id) ? res.id : (params.id ?? 0);
}

export async function deleteBrowserAclRule(id: number, projId?: number | null): Promise<void> {
  if (!Number.isSafeInteger(id) || id <= 0) {
    throw new Error(t('无效的 ACL 规则 ID'));
  }
  const pid = toIntProjId(projId);
  await rpcClient.call('tool.browser.acl.delete', pid > 0 ? { id, proj_id: pid } : { id });
}

export type NodeOsFamily = 'mac' | 'win' | 'linux' | 'unknown';
export interface BotExecDeviceSwitchResult { ok: boolean; state: 'committed' | 'pending'; crossOs: boolean; targetName: string; error?: string; }
export interface BatchExecDeviceResult { total: number; switched: number; pending: number; skipped: number; failed: number; crossOs: boolean; firstError?: string; }

const EXEC_GUARD_THROTTLE_MS = 60_000;
let lastExecGuardDiagMs = 0;
let suppressedExecGuardCount = 0;

export function resetExecSwitchGuardThrottle(): void {
  lastExecGuardDiagMs = 0;
  suppressedExecGuardCount = 0;
}

function recordExecSwitchGuard(botId: number, reason: string): void {
  const now = Date.now();
  if (lastExecGuardDiagMs > 0 && now - lastExecGuardDiagMs < EXEC_GUARD_THROTTLE_MS) {
    suppressedExecGuardCount += 1;
    return;
  }
  const sup = suppressedExecGuardCount;
  suppressedExecGuardCount = 0;
  lastExecGuardDiagMs = now;
  clientDiagRing.record(
    'CLI_IPC', 4, 'EXEC_SWITCH_GUARD',
    sup > 0 ? { bot: botId, reason, suppressed: sup } : { bot: botId, reason },
    { coalesceKey: 'exec_switch_guard', nowMs: now },
  );
}

export function normalizeNodeOsFamily(node?: Pick<ClusterNode, 'platform' | 'osLabel'> | null): NodeOsFamily {
  if (!node) return 'unknown';
  const raw = `${node.platform ?? ''} ${node.osLabel ?? ''}`.toLowerCase();
  if (/\b(?:darwin|macos|mac\s*os|osx)\b/.test(raw)) return 'mac';
  if (/\b(?:win32|win64|windows)\b/.test(raw)) return 'win';
  if (/\b(?:linux|ubuntu|debian|fedora|centos|arch|alpine)\b/.test(raw)) return 'linux';
  return 'unknown';
}

export function resolveBotExecDeviceId(bot: Pick<BotItem, 'execDeviceId'>, harnessNodes: readonly ClusterNode[]): string {
  const bound = (bot.execDeviceId ?? '').trim();
  if (bound) return bound;
  return harnessNodes.find((n) => n.isLocal)?.deviceId || (clusterStore.status.localDeviceId ?? '').trim();
}

function formatExecSwitchFailure(err: unknown, vendor: VendorId): string {
  if (err instanceof RpcError) {
    if (err.code === BF_ERRORS.BF_CLUSTER_E_CAP_UNSUPPORTED || err.errorName === 'BF_CLUSTER_E_CAP_UNSUPPORTED') {
      return '目标设备不支持执行 Bot，请选择已安装本地引擎的桌面电脑。';
    }
    if (err.errorName === 'DM_NOT_FOUND') return '未找到目标设备，请刷新设备列表后重试。';
  }
  return mapExecSwitchError(err, vendor);
}

export async function applyBotExecDeviceSwitch(
  bot: BotItem, vendor: VendorId, targetDeviceId: string,
): Promise<BotExecDeviceSwitchResult> {
  const targetId = targetDeviceId.trim();
  const targetNode = clusterStore.nodes.find((n) => n.deviceId === targetId);
  const targetName = formatDeviceLabel(targetId, targetNode);
  if (!targetNode || !isNodeHarnessReady(targetNode)) {
    recordExecSwitchGuard(bot.id, 'cap_not_ready');
    return { ok: false, state: 'committed', crossOs: false, targetName, error: '目标设备不支持执行 Bot，请选择已安装本地引擎的桌面电脑。' };
  }
  const curDevId = resolveBotExecDeviceId(bot, clusterStore.getHarnessReadyNodes());
  const fromOs = normalizeNodeOsFamily(clusterStore.nodes.find((n) => n.deviceId === curDevId) ?? null);
  const toOs = normalizeNodeOsFamily(targetNode);
  const crossOs = fromOs !== 'unknown' && toOs !== 'unknown' && fromOs !== toOs;
  try {
    const res = await clusterStore.switchBotExecDevice({
      botId: bot.id, botUid: bot.botUid, vendor, targetDeviceId: targetId,
      expectedBindEpoch: bot.bindEpoch, mode: presenceStore.isBusy(bot.id) ? 'wait_idle' : 'reject',
    });
    return { ok: true, state: res.state, crossOs, targetName };
  } catch (err) {
    if (err instanceof RpcError && err.code === BF_ERRORS.BF_CLUSTER_E_STALE_EPOCH) {
      void clusterStore.refreshCluster(bot.id).catch(() => undefined);
    }
    return { ok: false, state: 'committed', crossOs: false, targetName, error: formatExecSwitchFailure(err, vendor) };
  }
}

export async function batchApplyBotExecDevices(
  items: readonly { bot: BotItem; effectiveVendor: VendorId }[], targetDeviceId: string,
): Promise<BatchExecDeviceResult> {
  const targetId = targetDeviceId.trim();
  const harnessNodes = clusterStore.getHarnessReadyNodes();
  let [switched, pending, skipped, failed, crossOs, cursor] = [0, 0, 0, 0, false, 0];
  let firstError: string | undefined;
  const workers = Array.from({ length: Math.min(4, items.length) }, async () => {
    while (cursor < items.length) {
      const item = items[cursor++]!;
      if (resolveBotExecDeviceId(item.bot, harnessNodes) === targetId) { skipped += 1; continue; }
      const res = await applyBotExecDeviceSwitch(item.bot, item.effectiveVendor, targetId);
      if (res.ok) {
        if (res.state === 'pending') pending += 1; else switched += 1;
        if (res.crossOs) crossOs = true;
      } else {
        failed += 1;
        if (!firstError && res.error) firstError = res.error;
      }
    }
  });
  await Promise.all(workers);
  return { total: items.length, switched, pending, skipped, failed, crossOs, ...(firstError ? { firstError } : {}) };
}
