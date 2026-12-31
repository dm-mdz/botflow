/**
 * View-layer RPC action facade (remote_rpc_actions.ts) — preserves BF-ARCH-19 boundary while
 * forwarding exact arity to rpcClient so tests spying on call/callSensitive match 1:1.
 */
import type { RpcMethodName } from '@botflow/core/protocol';
import { rpcClient, type RpcCallOptions } from '../../rpc/client';

export function callRemoteRpc<T = unknown>(
  method: RpcMethodName,
  params?: Record<string, unknown>,
  opts?: RpcCallOptions,
): Promise<T> {
  if (opts !== undefined) return rpcClient.call<T>(method, params ?? {}, opts);
  if (params !== undefined) return rpcClient.call<T>(method, params);
  return rpcClient.call<T>(method);
}

export { isTakeoverTodoKind } from '@botflow/core/state/remote';
export type { RemoteInputMode } from '@botflow/core/transport';
