/**
 * Pure preference-value normalization helpers extracted from `prefs.svelte.ts`
 * (zero direct storage access; keeps `prefs.svelte.ts <= 445L` with 0 packed statements).
 */

export type PrefLanguageOption = 'zh-CN' | 'en-US';
export type PrefRailSideOption = 'left' | 'right';
export type PrefProcessFoldOption = 'auto' | 'always_fold' | 'always_expand';
export type PrefSystemNoticeOption = 'expand' | 'collapse' | 'hide';

export interface SidebarTreeExpandSnapshot {
  v: 1;
  proj: Record<number, boolean>;
  lead: Record<number, boolean>;
  archivedOpen: boolean;
}

export function normalizeInitialLang(v: unknown): PrefLanguageOption {
  return v === 'en-US' || v === 'zh-CN' ? v : 'zh-CN';
}

export function normalizeInitialRailSide(v: unknown): PrefRailSideOption | null {
  return v === 'left' || v === 'right' ? v : null;
}

export function normalizeInitialStringList(v: unknown): string[] {
  return Array.isArray(v) ? v.filter((x): x is string => typeof x === 'string') : [];
}

export function normalizeInitialStringPref(v: unknown): string {
  return typeof v === 'string' ? v.trim() : '';
}

export function normalizeInitialProcessFoldMode(v: unknown): PrefProcessFoldOption {
  return v === 'auto' || v === 'always_fold' || v === 'always_expand' ? v : 'always_fold';
}

export function normalizeInitialSystemNoticeDisplayMode(v: unknown): PrefSystemNoticeOption {
  return v === 'expand' || v === 'collapse' || v === 'hide' ? v : 'collapse';
}

function sanitizeIdBoolMap(raw: unknown): Record<number, boolean> {
  const out: Record<number, boolean> = {};
  if (!raw || typeof raw !== 'object' || Array.isArray(raw)) return out;
  for (const [k, val] of Object.entries(raw as Record<string, unknown>)) {
    const id = Number(k);
    if (Number.isInteger(id) && id > 0 && typeof val === 'boolean') out[id] = val;
  }
  return out;
}

export function parseSidebarTreeExpandRaw(raw: string | null): SidebarTreeExpandSnapshot | null {
  if (!raw) return null;
  try {
    const p = JSON.parse(raw) as Record<string, unknown>;
    if (!p || typeof p !== 'object' || p.v !== 1) return null;
    return {
      v: 1,
      proj: sanitizeIdBoolMap(p.proj),
      lead: sanitizeIdBoolMap(p.lead),
      archivedOpen: p.archivedOpen === true,
    };
  } catch {
    return null;
  }
}

export function applyParsedUiPrefEntry(
  target: Record<string, unknown>,
  key: string,
  parsed: unknown,
): void {
  if (key === 'theme' && (parsed === 'system' || parsed === 'light' || parsed === 'dark')) {
    target.theme = parsed;
  } else if (key === 'zoomFactor' && typeof parsed === 'number') {
    target.zoomFactor = Math.min(1.5, Math.max(0.7, parsed));
  } else if (key === 'sidebarWidth' && typeof parsed === 'number') {
    target.sidebarWidth = Math.min(480, Math.max(180, parsed));
  } else if (key === 'workbenchWidth' && typeof parsed === 'number') {
    target.workbenchWidth = Math.min(800, Math.max(280, parsed));
  } else if (key === 'fileViewMode' && typeof parsed === 'string') {
    target.fileViewMode = parsed;
  } else if (
    (key === 'foldThinking' || key === 'spellcheck' || key === 'minimizeToTray') &&
    typeof parsed === 'boolean'
  ) {
    target[key] = parsed;
  } else if (key === 'collapsedGroupIds' && Array.isArray(parsed)) {
    target.collapsedGroupIds = parsed.filter((v): v is number => typeof v === 'number');
  }
}
