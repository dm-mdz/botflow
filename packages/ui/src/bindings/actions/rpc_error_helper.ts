/**
 * Seam A consolidated RPC error helper in bindings/actions layer.
 * Delegates error primitives to `@botflow/core/transport` & `@botflow/core/contracts`,
 * keeping L3 UI views decoupled from transport RpcError imports (BF-ARCH-21).
 */
import { isRpcError, type RpcError } from '@botflow/core/transport';
import {
  extractRpcErrorCode,
  extractRpcErrorName,
  isRpcErrorLike,
  type RpcErrorLike,
} from '@botflow/core/contracts';
export * from '../../rpc/error_format';
export {
  extractRpcErrorCode,
  extractRpcErrorName,
  isRpcError,
  isRpcErrorLike,
  type RpcError,
  type RpcErrorLike,
};

export function getRpcErrorMessage(err: unknown, fallback = ''): string {
  if (isRpcErrorLike(err)) return err.message || fallback;
  if (err instanceof Error) return err.message || fallback;
  return typeof err === 'string' && err ? err : fallback;
}
