/** L1 Cluster domain: atomic `6427 bot.exec_device.switch` controller (busy 3-mode + CAS). */
import { isRpcError } from '../../transport';

export type ExecDeviceSwitchMode = 'reject' | 'wait_idle' | 'stop_now';
export type ExecDeviceBusyChoice = ExecDeviceSwitchMode | 'cancel';
export interface ExecDeviceSwitchPlanInput { botId: number; targetDeviceId: string; currentDeviceId: string; expectedBindEpoch: number; isBotBusy: boolean }
export type ExecDeviceSwitchPlan =
  | { kind: 'noop'; reason: 'invalid_bot' | 'invalid_target' | 'already_bound' }
  | { kind: 'dispatch'; botId: number; targetDeviceId: string; mode: ExecDeviceSwitchMode; expectedBindEpoch: number }
  | { kind: 'confirm_busy'; botId: number; targetDeviceId: string; currentDeviceId: string; expectedBindEpoch: number; choices: readonly ExecDeviceBusyChoice[] };
export interface ExecDeviceSwitchWireRequest { bot_id: number; target_device_id: string; mode: ExecDeviceSwitchMode; expected_bind_epoch?: number }
export interface ExecDeviceSwitchResult {
  ok: boolean; cancelled: boolean; conflict: boolean; rpcDispatched: boolean; shouldRefreshBinding: boolean;
  botId: number; execDeviceId: string; bindEpoch: number; state: string; dispatchedQueued: number;
  errorCode?: number; errorMessage?: string;
}
export type ExecDeviceSwitchRpcFn = (method: 'bot.exec_device.switch', params: Record<string, unknown>) => Promise<Record<string, unknown>>;

const CAS_CONFLICT_CODES: ReadonlySet<number> = new Set([-209004, -207021, -100011]);

export function planExecDeviceSwitch(input: ExecDeviceSwitchPlanInput): ExecDeviceSwitchPlan {
  if (!Number.isFinite(input.botId) || input.botId <= 0) return { kind: 'noop', reason: 'invalid_bot' };
  const target = input.targetDeviceId.trim();
  if (!target) return { kind: 'noop', reason: 'invalid_target' };
  const cur = input.currentDeviceId.trim();
  if (target === cur) return { kind: 'noop', reason: 'already_bound' };
  const botId = Math.trunc(input.botId);
  const expectedBindEpoch = Math.max(0, Math.trunc(input.expectedBindEpoch));
  return input.isBotBusy
    ? { kind: 'confirm_busy', botId, targetDeviceId: target, currentDeviceId: cur, expectedBindEpoch, choices: ['reject', 'wait_idle', 'stop_now', 'cancel'] }
    : { kind: 'dispatch', botId, targetDeviceId: target, mode: 'reject', expectedBindEpoch };
}

export function buildExecDeviceSwitchPayload(
  botId: number, targetDeviceId: string, mode: ExecDeviceSwitchMode, expectedBindEpoch?: number,
): ExecDeviceSwitchWireRequest {
  const validEp = typeof expectedBindEpoch === 'number' && Number.isFinite(expectedBindEpoch) && expectedBindEpoch >= 0;
  return { bot_id: Math.trunc(botId), target_device_id: targetDeviceId.trim(), mode, ...(validEp ? { expected_bind_epoch: Math.trunc(expectedBindEpoch) } : {}) };
}

export function isBindEpochConflictError(err: unknown): boolean {
  if (isRpcError(err)) {
    return CAS_CONFLICT_CODES.has(err.code) || /epoch|conflict|cas/i.test(`${err.errorName} ${err.message}`);
  }
  return err instanceof Error && /bind_epoch|epoch_mismatch|cas conflict/i.test(err.message);
}

export async function executeExecDeviceSwitch(
  rpcCall: ExecDeviceSwitchRpcFn, botId: number, targetDeviceId: string, choice: ExecDeviceBusyChoice, expectedBindEpoch?: number,
): Promise<ExecDeviceSwitchResult> {
  const normBotId = Number.isFinite(botId) ? Math.trunc(botId) : 0;
  const normTarget = targetDeviceId.trim();
  const baseEpoch = expectedBindEpoch ?? 0;
  if (choice === 'cancel') {
    return { ok: false, cancelled: true, conflict: false, rpcDispatched: false, shouldRefreshBinding: false, botId: normBotId, execDeviceId: '', bindEpoch: baseEpoch, state: 'cancelled', dispatchedQueued: 0 };
  }
  try {
    const raw = await rpcCall('bot.exec_device.switch', { ...buildExecDeviceSwitchPayload(normBotId, normTarget, choice, expectedBindEpoch) });
    const bindEpoch = Number(raw.bind_epoch ?? baseEpoch);
    return {
      ok: raw.ok !== false, cancelled: false, conflict: false, rpcDispatched: true, shouldRefreshBinding: false,
      botId: Number(raw.bot_id ?? normBotId) || normBotId, execDeviceId: String(raw.exec_device_id ?? normTarget).trim(),
      bindEpoch: Number.isFinite(bindEpoch) ? Math.trunc(bindEpoch) : 0, state: String(raw.state ?? 'switched').trim(),
      dispatchedQueued: Math.max(0, Number(raw.dispatched_queued ?? 0) || 0),
    };
  } catch (err) {
    const conflict = isBindEpochConflictError(err);
    return {
      ok: false, cancelled: false, conflict, rpcDispatched: true, shouldRefreshBinding: conflict,
      botId: normBotId, execDeviceId: '', bindEpoch: baseEpoch, state: conflict ? 'epoch_conflict' : 'failed',
      dispatchedQueued: 0, errorCode: isRpcError(err) ? err.code : undefined,
      errorMessage: err instanceof Error ? err.message : String(err),
    };
  }
}
