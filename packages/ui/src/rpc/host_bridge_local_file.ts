/**
 * Local filesystem, dialog, clipboard, and session-allowlisted local file IPC methods.
 */
import { normalizeClipboardPaths, validateSafeOpenTarget } from '@botflow/core/transport';
import { extractDiagErrHook, recordRpcDiag } from './rpc_diag_hooks';
import type {
  BfHostApi, HostOpResult, ReadLocalFileBase64Request, ReadLocalFileBase64Result,
  UploadLocalFileRequest, UploadLocalFileResult,
} from './host_bridge_types';

export const MAX_LOCAL_FILE_READ_BYTES = 16 * 1024 * 1024;
const CTRL_CHAR_RE = /[\x00-\x1f\x7f]/;
const permErr = (error: string) => ({ ok: false as const, code: 'DM_PERM', errorCode: 'DM_PERM', error });
let lastOpenPathDiagMs = 0;
let suppressedOpenPathDiag = 0;

function recordOpenPathBridgeFail(err: unknown): void {
  const now = Date.now();
  if (lastOpenPathDiagMs > 0 && now - lastOpenPathDiagMs < 60_000) { suppressedOpenPathDiag += 1; return; }
  const { err_name } = extractDiagErrHook(err, 'BRIDGE_OPEN_FAIL');
  const fields = suppressedOpenPathDiag > 0
    ? { method: 'openPathSafe', err_name, suppressed: suppressedOpenPathDiag }
    : { method: 'openPathSafe', err_name };
  lastOpenPathDiagMs = now;
  suppressedOpenPathDiag = 0;
  recordRpcDiag('CLI_IPC', 4, 'BRIDGE_FAIL', fields, { coalesceKey: 'b3a_open_path' });
}

export function createLocalFileHostMethods(resolveHost: () => Partial<BfHostApi> | undefined) {
  return {
    async openFileDialog(opts?: { multiple?: boolean; accept?: string[] }): Promise<string[]> {
      return (await resolveHost()?.openFileDialog?.(opts)) ?? [];
    },
    async openDirDialog(opts?: { title?: string }): Promise<string | null> {
      return (await resolveHost()?.openDirDialog?.(opts)) ?? null;
    },
    getPathForFile(file: File): string {
      try {
        const fn = resolveHost()?.getPathForFile;
        const resolved = typeof fn === 'function' ? fn(file) : undefined;
        if (typeof resolved === 'string' && resolved.trim()) return resolved.trim();
        const legacyPath = (file as File & { path?: unknown }).path;
        if (typeof legacyPath === 'string' && legacyPath.trim()) return legacyPath.trim();
      } catch (err) { void err; }
      return '';
    },
    readClipboardFilePathsSync(): string[] {
      try {
        const fn = resolveHost()?.readClipboardFilePathsSync;
        return typeof fn === 'function' ? normalizeClipboardPaths(fn()) : [];
      } catch { return []; }
    },
    async readClipboardFilePaths(): Promise<string[]> {
      try {
        const fn = resolveHost()?.readClipboardFilePaths;
        return typeof fn === 'function' ? normalizeClipboardPaths(await fn()) : [];
      } catch { return []; }
    },
    async writeClipboardText(text: string): Promise<HostOpResult> {
      const fn = resolveHost()?.writeClipboardText;
      if (typeof fn !== 'function') return { ok: false, error: 'host clipboard bridge unavailable' };
      try {
        const res = await fn(text);
        return res?.ok === true ? { ok: true } : { ok: false, error: res?.error || 'clipboard write rejected' };
      } catch (err) {
        return { ok: false, error: err instanceof Error ? err.message : 'clipboard write rejected' };
      }
    },
    async openPathSafe(targetPath: string): Promise<HostOpResult> {
      const check = validateSafeOpenTarget(targetPath);
      if (!check.ok) return check;
      const host = resolveHost();
      const fn = host?.openPathSafe ?? host?.openExternalPath;
      if (!fn) return { ok: false, error: 'host bridge unavailable' };
      try { return await fn.call(host, targetPath); }
      catch (err) { recordOpenPathBridgeFail(err); return { ok: false, error: 'host bridge call failed' }; }
    },
    async openExternalPath(targetPath: string): Promise<HostOpResult> {
      return this.openPathSafe(targetPath);
    },
    async readLocalFileBase64(
      pathOrReq: string | ReadLocalFileBase64Request,
      maxBytes?: number,
    ): Promise<ReadLocalFileBase64Result> {
      const isStr = typeof pathOrReq === 'string';
      const filePath = typeof (isStr ? pathOrReq : pathOrReq?.path) === 'string' ? (isStr ? pathOrReq : pathOrReq.path).trim() : '';
      const rawMax = isStr ? maxBytes : pathOrReq?.maxBytes;
      if (!filePath || CTRL_CHAR_RE.test(filePath)) return permErr('path not session-allowlisted');
      if (rawMax !== undefined && (typeof rawMax !== 'number' || !Number.isFinite(rawMax) || rawMax <= 0)) {
        return permErr('invalid maxBytes');
      }
      const limit = rawMax === undefined ? MAX_LOCAL_FILE_READ_BYTES : Math.min(Math.floor(rawMax), MAX_LOCAL_FILE_READ_BYTES);
      const fn = resolveHost()?.readLocalFileBase64;
      if (typeof fn !== 'function') return permErr('local file read bridge unavailable');
      try {
        const res = await (isStr ? fn(filePath, limit) : fn({ path: filePath, maxBytes: limit }));
        return res && typeof res === 'object' ? res : permErr('invalid host response');
      } catch (err) {
        return permErr(err instanceof Error ? err.message : 'local file read failed');
      }
    },
    async uploadLocalFile(req: UploadLocalFileRequest): Promise<UploadLocalFileResult> {
      const filePath = typeof req?.path === 'string' ? req.path.trim() : '';
      const uploadUrl = typeof req?.uploadUrl === 'string' ? req.uploadUrl.trim() : '';
      if (!filePath || CTRL_CHAR_RE.test(filePath) || !uploadUrl || !Number.isInteger(req?.projId) || req.projId <= 0) {
        return permErr('DM_PERM: invalid local upload request');
      }
      const fn = resolveHost()?.uploadLocalFile;
      if (typeof fn !== 'function') return permErr('DM_PERM: local file upload bridge unavailable');
      try {
        const res = await fn({ ...req, path: filePath, uploadUrl });
        return res && typeof res === 'object' ? res : permErr('DM_PERM: invalid host upload response');
      } catch (err) {
        return permErr(err instanceof Error ? err.message : 'DM_PERM: local file upload failed');
      }
    },
  };
}
