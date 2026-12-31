/**
 * L0 Transport RPC error class & timeout constants.
 * Shared across L0 transport and L1 state; L3 UI uses duck-typed `isRpcErrorLike` from `@botflow/core/contracts`.
 */

export const PREVIEW_TOKEN_RPC_TIMEOUT_MS = 25_000;

export interface RpcErrorShape {
  code: number;
  name: string;
  message: string;
  missing_cwd?: string;
  proj_id?: number;
  details?: Record<string, unknown>;
  [key: string]: unknown;
}

export class RpcError extends Error {
  readonly code: number;
  readonly errorName: string;
  readonly method: string;
  readonly missing_cwd?: string;
  readonly missingCwd?: string;
  readonly authFailed?: boolean;
  readonly details?: Record<string, unknown>;

  constructor(method: string, shape: RpcErrorShape) {
    super(shape.message || shape.name || `RPC error ${shape.code}`);
    this.name = 'RpcError';
    this.method = method;
    this.code = shape.code;
    this.errorName = shape.name;
    if (shape.auth_failed === true) {
      this.authFailed = true;
    }
    const rawMissingCwd =
      typeof shape.missing_cwd === 'string' && shape.missing_cwd.trim()
        ? shape.missing_cwd.trim()
        : undefined;
    if (rawMissingCwd !== undefined) {
      this.missing_cwd = rawMissingCwd;
      this.missingCwd = rawMissingCwd;
    }
    const extraDetails = collectExtraErrorDetails(shape);
    if (Object.keys(extraDetails).length > 0) {
      this.details = extraDetails;
    }
  }
}

function collectExtraErrorDetails(shape: RpcErrorShape): Record<string, unknown> {
  const extra: Record<string, unknown> = {};
  if (shape.details && typeof shape.details === 'object' && !Array.isArray(shape.details)) {
    Object.assign(extra, shape.details);
  }
  for (const [key, value] of Object.entries(shape)) {
    if (key !== 'code' && key !== 'name' && key !== 'message' && key !== 'details') {
      extra[key] = value;
    }
  }
  return extra;
}

export function isRpcError(err: unknown): err is RpcError {
  if (err instanceof RpcError) {
    return true;
  }
  if (!(err instanceof Error) || err.name !== 'RpcError') {
    return false;
  }
  const rec = err as unknown as Record<string, unknown>;
  return typeof rec.code === 'number' && typeof rec.errorName === 'string';
}
