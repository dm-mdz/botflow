/**
 * Formats HarmonyOS `BusinessError` / JS `Error` / arbitrary thrown values into
 * a human-readable string, never returning literal `"[object Object]"`.
 */
export function formatOhosError(err: Object | null | undefined): string {
  if (err === null || err === undefined) {
    return 'Unknown error';
  }
  if (typeof err === 'string') {
    const s = err.trim();
    return s.length > 0 ? s : 'Unknown error';
  }
  if (err instanceof Error) {
    const rec = err as Object as Record<string, Object>;
    const rawCode = rec['code'];
    const msg = (err.message ?? '').trim();
    const hasCode = rawCode !== undefined && rawCode !== null && String(rawCode).trim().length > 0;
    if (msg.length > 0 && hasCode) {
      return `${msg} (code ${String(rawCode)})`;
    }
    if (msg.length > 0) {
      return msg;
    }
  }
  if (typeof err === 'object') {
    const rec = err as Record<string, Object>;
    const rawMsg = rec['message'];
    const rawCode = rec['code'];
    const msg = typeof rawMsg === 'string' ? rawMsg.trim() : '';
    const hasCode = rawCode !== undefined && rawCode !== null && String(rawCode).trim().length > 0;
    if (msg.length > 0 && hasCode) {
      return `${msg} (code ${String(rawCode)})`;
    }
    if (msg.length > 0) {
      return msg;
    }
    if (hasCode) {
      return `Error code ${String(rawCode)}`;
    }
    try {
      const serialized = JSON.stringify(err);
      if (serialized && serialized !== '{}' && serialized !== 'null') {
        return serialized;
      }
    } catch (_jsonErr) {}
  }
  const fallback = String(err);
  return fallback === '[object Object]' ? 'Unknown HarmonyOS error' : fallback;
}
