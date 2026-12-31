import { BF_ERRORS, type VendorId } from '@botflow/core/protocol';
import { clientDiagRing } from '../../../lib/client_diag_ring';
import { isRpcError } from '../../../bindings/actions/rpc_error_helper';
import {
  clusterStore, executeExecDeviceSwitch, formatDeviceLabel, isNodeHarnessReady, mapExecSwitchError,
  planExecDeviceSwitch, type ClusterNode, type ExecDeviceBusyChoice, type ExecDeviceSwitchMode,
  type ExecDeviceSwitchPlan, type ExecDeviceSwitchRpcFn,
} from '../../../bindings/cluster.svelte';
import { presenceStore } from '../../../bindings/presence.svelte';
import type { BotItem } from '../../../bindings/workspace.svelte';

export type NodeOsFamily = 'mac' | 'win' | 'linux' | 'unknown';
export type BusyExecDevicePlan = Extract<ExecDeviceSwitchPlan, { kind: 'confirm_busy' }>;

export interface PendingBusyExecSwitch {
  bot: BotItem; vendor: VendorId; targetDeviceId: string; targetName: string; revertEl?: HTMLSelectElement; prevVal?: string;
}

export interface BotExecDeviceSwitchResult {
  ok: boolean; state: 'committed' | 'pending' | 'confirm_busy' | 'cancelled';
  crossOs: boolean; targetName: string; busyPlan?: BusyExecDevicePlan; error?: string;
}

export interface BatchExecDeviceResult {
  total: number; switched: number; pending: number; skipped: number; failed: number; crossOs: boolean; firstError?: string;
}

const EXEC_GUARD_THROTTLE_MS = 60_000;
const CAP_UNSUPPORTED_MSG = '目标设备不支持执行 Bot，请选择已安装本地引擎的桌面电脑。';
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
  const fields = sup > 0 ? { bot: botId, reason, suppressed: sup } : { bot: botId, reason };
  clientDiagRing.record('CLI_IPC', 4, 'EXEC_SWITCH_GUARD', fields, { coalesceKey: 'exec_switch_guard', nowMs: now });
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
  return bound || harnessNodes.find((n) => n.isLocal)?.deviceId || (clusterStore.status.localDeviceId ?? '').trim();
}

function formatExecSwitchFailure(err: unknown, vendor: VendorId): string {
  if (isRpcError(err)) {
    if (err.code === BF_ERRORS.BF_CLUSTER_E_CAP_UNSUPPORTED || err.errorName === 'BF_CLUSTER_E_CAP_UNSUPPORTED') return CAP_UNSUPPORTED_MSG;
    if (err.errorName === 'DM_NOT_FOUND') return '未找到目标设备，请刷新设备列表后重试。';
  }
  return mapExecSwitchError(err, vendor);
}

const failRes = (targetName: string, error?: string, state: BotExecDeviceSwitchResult['state'] = 'committed'): BotExecDeviceSwitchResult => ({
  ok: false, state, crossOs: false, targetName, ...(error ? { error } : {}),
});

export async function applyBotExecDeviceSwitch(
  bot: BotItem,
  vendor: VendorId,
  targetDeviceId: string,
  busyChoice?: ExecDeviceBusyChoice,
): Promise<BotExecDeviceSwitchResult> {
  const targetId = targetDeviceId.trim();
  const targetNode = clusterStore.nodes.find((n) => n.deviceId === targetId);
  const targetName = formatDeviceLabel(targetId, targetNode);
  if (!targetNode || !isNodeHarnessReady(targetNode)) {
    recordExecSwitchGuard(bot.id, 'cap_not_ready');
    return failRes(targetName, CAP_UNSUPPORTED_MSG);
  }
  const curDevId = resolveBotExecDeviceId(bot, clusterStore.getHarnessReadyNodes());
  const fromOs = normalizeNodeOsFamily(clusterStore.nodes.find((n) => n.deviceId === curDevId) ?? null);
  const toOs = normalizeNodeOsFamily(targetNode);
  const crossOs = fromOs !== 'unknown' && toOs !== 'unknown' && fromOs !== toOs;

  const plan = planExecDeviceSwitch({
    botId: bot.id, targetDeviceId: targetId, currentDeviceId: curDevId,
    expectedBindEpoch: bot.bindEpoch ?? 0, isBotBusy: presenceStore.isBusy(bot.id),
  });
  if (plan.kind === 'noop') {
    return plan.reason === 'already_bound'
      ? { ok: true, state: 'committed', crossOs: false, targetName }
      : failRes(targetName, '无效的 Bot 或目标设备');
  }
  if (plan.kind === 'confirm_busy' && !busyChoice) return { ok: false, state: 'confirm_busy', crossOs, targetName, busyPlan: plan };

  let lastRpcErr: unknown = null;
  const rpcAdapter: ExecDeviceSwitchRpcFn = async (_method, params) => {
    try {
      const res = await clusterStore.switchBotExecDevice({
        botId: Number(params.bot_id), botUid: bot.botUid, vendor, targetDeviceId: String(params.target_device_id),
        expectedBindEpoch: typeof params.expected_bind_epoch === 'number' ? params.expected_bind_epoch : bot.bindEpoch,
        mode: params.mode as ExecDeviceSwitchMode,
      });
      return { ok: res.ok, bot_id: bot.id, exec_device_id: res.execDeviceId, bind_epoch: res.bindEpoch, state: res.state };
    } catch (err) {
      lastRpcErr = err;
      throw err;
    }
  };

  const choice: ExecDeviceBusyChoice = plan.kind === 'confirm_busy' ? busyChoice! : (busyChoice ?? plan.mode);
  const execRes = await executeExecDeviceSwitch(rpcAdapter, bot.id, targetId, choice, bot.bindEpoch);
  if (execRes.cancelled) return failRes(targetName, undefined, 'cancelled');
  if (execRes.ok) return { ok: true, state: execRes.state === 'pending' ? 'pending' : 'committed', crossOs, targetName };
  if (execRes.shouldRefreshBinding || (isRpcError(lastRpcErr) && lastRpcErr.code === BF_ERRORS.BF_CLUSTER_E_STALE_EPOCH)) {
    void clusterStore.refreshCluster(bot.id).catch(() => undefined);
  }
  return failRes(targetName, formatExecSwitchFailure(lastRpcErr ?? new Error(execRes.errorMessage || 'exec_device_switch_failed'), vendor));
}

export async function batchApplyBotExecDevices(
  items: readonly { bot: BotItem; effectiveVendor: VendorId }[],
  targetDeviceId: string,
  busyChoice?: ExecDeviceBusyChoice,
): Promise<BatchExecDeviceResult> {
  const targetId = targetDeviceId.trim();
  const harnessNodes = clusterStore.getHarnessReadyNodes();
  let switched = 0;
  let pending = 0;
  let skipped = 0;
  let failed = 0;
  let crossOs = false;
  let cursor = 0;
  let firstError: string | undefined;
  const workers = Array.from({ length: Math.min(4, items.length) }, async () => {
    while (cursor < items.length) {
      const item = items[cursor++]!;
      if (resolveBotExecDeviceId(item.bot, harnessNodes) === targetId) {
        skipped += 1;
        continue;
      }
      const res = await applyBotExecDeviceSwitch(item.bot, item.effectiveVendor, targetId, busyChoice);
      if (res.ok) {
        if (res.state === 'pending') pending += 1;
        else switched += 1;
        if (res.crossOs) crossOs = true;
      } else {
        failed += 1;
        const msg = res.state === 'confirm_busy' ? `「${item.bot.name}」正在执行任务，请在单 Bot 行选择切换方式` : res.error;
        if (!firstError && msg) firstError = msg;
      }
    }
  });
  await Promise.all(workers);
  return { total: items.length, switched, pending, skipped, failed, crossOs, ...(firstError ? { firstError } : {}) };
}
