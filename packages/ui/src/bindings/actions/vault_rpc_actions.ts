/**
 * View-layer RPC action facade (vault_rpc_actions.ts) — preserves BF-ARCH-19 boundary while
 * forwarding exact arity to rpcClient so tests spying on call/callSensitive match 1:1.
 */
import type { RpcMethodName } from '@botflow/core/protocol';
import { rpcClient, type RpcCallOptions } from '../../rpc/client';
export type {
  AdvanceVaultLeaseInput,
  VaultGrantCardPayload,
  VaultGrantDecisionAction,
  VaultLeaseLookupQuery,
  VaultLeaseRecord,
  VaultLeaseRequestOrigin,
  VaultLeaseStatus,
  VaultLeaseSummary,
} from '@botflow/core/state/vault';
export {
  buildAdvanceVaultLeaseReq,
  buildVaultGrantDecisionWithLeaseReq,
  evaluateVaultLeaseStatus,
  findActiveVaultLease,
  formatVaultLeaseRemaining,
  normalizeVaultLeaseList,
  normalizeVaultLeaseRecord,
  VAULT_LEASE_TTL_MS,
  VAULT_LEASE_TTL_SEC,
} from '@botflow/core/state/vault';

export function callVaultRpc<T = unknown>(
  method: RpcMethodName,
  params?: Record<string, unknown>,
  opts?: RpcCallOptions,
): Promise<T> {
  if (opts !== undefined) return rpcClient.call<T>(method, params ?? {}, opts);
  if (params !== undefined) return rpcClient.call<T>(method, params);
  return rpcClient.call<T>(method);
}

export function callVaultSensitiveRpc<T = unknown>(
  method: RpcMethodName,
  params: Record<string, unknown> = {},
  opts?: RpcCallOptions,
): Promise<T> {
  return opts !== undefined
    ? rpcClient.callSensitive<T>(method, params, opts)
    : rpcClient.callSensitive<T>(method, params);
}
