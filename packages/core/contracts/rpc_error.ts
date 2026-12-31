/**
 * L3-contracts RPC error duck-typing contract shared with L3 UI components
 * without importing L0 transport (BF-ARCH-21 unidirectional compliance).
 */

export interface RpcErrorLike extends Error {
  readonly code: number;
  readonly errorName: string;
  readonly method: string;
  readonly missing_cwd?: string;
  readonly missingCwd?: string;
  readonly authFailed?: boolean;
  readonly details?: Record<string, unknown>;
}

export function isRpcErrorLike(err: unknown): err is RpcErrorLike {
  if (!(err instanceof Error) || err.name !== 'RpcError') {
    return false;
  }
  const rec = err as unknown as Record<string, unknown>;
  return typeof rec.code === 'number' && typeof rec.errorName === 'string';
}

export function extractRpcErrorCode(err: unknown): number | undefined {
  return isRpcErrorLike(err) ? err.code : undefined;
}

export function extractRpcErrorName(err: unknown): string | undefined {
  return isRpcErrorLike(err) ? err.errorName : undefined;
}
