/**
 * View-layer RPC action facade (files_rpc_actions.ts) — preserves BF-ARCH-19 boundary while
 * forwarding exact arity to rpcClient so tests spying on call/callSensitive match 1:1.
 */
import type { RpcMethodName } from '@botflow/core/protocol';
import { rpcClient, type RpcCallOptions } from '../../rpc/client';
export { PREVIEW_TOKEN_RPC_TIMEOUT_MS } from '../../rpc/http_transport';

export function callFilesRpc<T = unknown>(
  method: RpcMethodName,
  params?: Record<string, unknown>,
  opts?: RpcCallOptions,
): Promise<T> {
  if (opts !== undefined) return rpcClient.call<T>(method, params ?? {}, opts);
  if (params !== undefined) return rpcClient.call<T>(method, params);
  return rpcClient.call<T>(method);
}
