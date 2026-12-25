export function formatBytes(bytes: number): string {
  if (!Number.isFinite(bytes) || bytes <= 0) return '0 B';
  const units = ['B', 'KB', 'MB', 'GB', 'TB'];
  let idx = 0;
  let val = bytes;
  while (val >= 1024 && idx < units.length - 1) {
    val /= 1024;
    idx += 1;
  }
  return `${val >= 100 || idx === 0 ? Math.round(val) : val.toFixed(1)} ${units[idx]}`;
}

export function safeContextRatio(used: number, size: number): number {
  if (!Number.isFinite(used) || !Number.isFinite(size) || size <= 0 || used <= 0) {
    return 0;
  }
  return Math.min(1, Math.max(0, used / size));
}

export function generateClientMsgId(): string {
  if (typeof crypto !== 'undefined' && typeof crypto.randomUUID === 'function') {
    return `cmsg_${crypto.randomUUID()}`;
  }
  return `cmsg_${Date.now().toString(36)}_${Math.random().toString(36).slice(2, 10)}`;
}

export function formatCompactTokens(n: number): string {
  if (!Number.isFinite(n) || n <= 0) return '0';
  if (n >= 1_000_000) {
    const val = n / 1_000_000;
    return `${Number.isInteger(val) ? val.toFixed(0) : val.toFixed(1)}M`;
  }
  if (n >= 1_000) {
    const val = n / 1_000;
    return `${val >= 100 || Number.isInteger(val) ? Math.round(val) : val.toFixed(1)}K`;
  }
  return String(Math.round(n));
}

export function toIntId(id: string | number | null | undefined): number {
  if (typeof id === 'number') return Number.isFinite(id) ? Math.trunc(id) : 0;
  if (typeof id !== 'string') return 0;
  return Number.parseInt(id, 10) || 0;
}
