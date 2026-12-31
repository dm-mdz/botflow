/**
 * View-layer RPC action facade (settings_rpc_actions.ts) — preserves BF-ARCH-19 boundary while
 * forwarding exact arity to rpcClient so tests spying on call/callSensitive match 1:1.
 */
import type { RpcMethodName } from '@botflow/core/protocol';
import { rpcClient, type RpcCallOptions } from '../../rpc/client';

export function callSettingsRpc<T = unknown>(
  method: RpcMethodName,
  params?: Record<string, unknown>,
  opts?: RpcCallOptions,
): Promise<T> {
  if (opts !== undefined) return rpcClient.call<T>(method, params ?? {}, opts);
  if (params !== undefined) return rpcClient.call<T>(method, params);
  return rpcClient.call<T>(method);
}

export function callSettingsSensitiveRpc<T = unknown>(
  method: RpcMethodName,
  params: Record<string, unknown> = {},
  opts?: RpcCallOptions,
): Promise<T> {
  return opts !== undefined
    ? rpcClient.callSensitive<T>(method, params, opts)
    : rpcClient.callSensitive<T>(method, params);
}

export interface AppUpdateCheckRpcResult {
  current_version?: string; latest_version?: string; update_available?: boolean;
  release_url?: string; release_notes?: string; checked_at_ms?: number;
  cooldown_remaining_ms?: number; offline_skipped?: boolean;
}

export function checkAppUpdateRpc(force = false): Promise<AppUpdateCheckRpcResult> {
  return rpcClient.call<AppUpdateCheckRpcResult>('app.update.check', { force });
}
