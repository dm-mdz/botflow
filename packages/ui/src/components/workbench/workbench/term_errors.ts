import { BF_ERRORS } from '@botflow/core/protocol';

const BAD_CWD_NAME = 'BF_PROC_E_BAD_CWD';
const BAD_CWD_MSG_RE = /Workspace working directory does not exist(?::\s*(.+))?$/i;

function readNonEmptyString(val: unknown): string {
  return typeof val === 'string' ? val.trim() : '';
}

function asRecord(val: unknown): Record<string, unknown> | null {
  return val !== null && typeof val === 'object' && !Array.isArray(val)
    ? (val as Record<string, unknown>)
    : null;
}

function extractMissingCwd(err: unknown, message: string, fallbackCwd?: string): string {
  const rec = asRecord(err);
  const details = asRecord(rec?.details);
  const nestedError = asRecord(rec?.error);

  const direct =
    readNonEmptyString(rec?.missing_cwd) ||
    readNonEmptyString(rec?.missingCwd) ||
    readNonEmptyString(details?.missing_cwd) ||
    readNonEmptyString(details?.missingCwd) ||
    readNonEmptyString(nestedError?.missing_cwd) ||
    readNonEmptyString(nestedError?.missingCwd);
  if (direct) return direct;

  const match = message.match(BAD_CWD_MSG_RE);
  if (match && match[1]?.trim()) {
    return match[1].trim();
  }

  return readNonEmptyString(fallbackCwd);
}

function isBadCwdError(err: unknown, message: string): boolean {
  const rec = asRecord(err);
  const nestedError = asRecord(rec?.error);
  const code =
    typeof rec?.code === 'number'
      ? rec.code
      : typeof nestedError?.code === 'number'
        ? nestedError.code
        : undefined;
  const errorName =
    readNonEmptyString(rec?.errorName) ||
    readNonEmptyString(nestedError?.name) ||
    (readNonEmptyString(rec?.name) !== 'Error' && readNonEmptyString(rec?.name) !== 'RpcError'
      ? readNonEmptyString(rec?.name)
      : '');

  if (code === BF_ERRORS.BF_PROC_E_BAD_CWD) return true;
  if (errorName === BAD_CWD_NAME) return true;
  if (message.includes(BAD_CWD_NAME)) return true;
  if (BAD_CWD_MSG_RE.test(message)) return true;
  return false;
}

export function formatTerminalOpenError(err: unknown, fallbackCwd?: string): string {
  const rec = asRecord(err);
  const nestedError = asRecord(rec?.error);
  const message =
    err instanceof Error
      ? err.message
      : typeof err === 'string'
        ? err
        : readNonEmptyString(rec?.message) || readNonEmptyString(nestedError?.message);

  if (isBadCwdError(err, message)) {
    const cwd = extractMissingCwd(err, message, fallbackCwd);
    return cwd
      ? `工作区目录不存在：${cwd}，请检查或重新选择项目目录`
      : '工作区目录不存在，请检查或重新选择项目目录';
  }

  return message.trim() || '启动终端失败';
}
