import type { AccountScopeKey } from '@botflow/core/transport';
import { applyParsedUiPrefEntry } from './prefs_init_helpers';

export type ThemeMode = 'system' | 'light' | 'dark';
export type PrefLanguage = 'zh-CN' | 'en-US';
export type RailSide = 'left' | 'right';
export type ProcessFoldMode = 'auto' | 'always_fold' | 'always_expand';
export type SystemNoticeDisplayMode = 'expand' | 'collapse' | 'hide';
export type FileViewMode =
  | 'list'
  | 'grid'
  | 'icons'
  | 'columns'
  | 'gallery'
  | 'compact'
  | 'timeline';

export interface UiPrefs {
  theme: ThemeMode;
  zoomFactor: number;
  sidebarWidth: number;
  workbenchWidth: number;
  fileViewMode: FileViewMode;
  foldThinking: boolean;
  spellcheck: boolean;
  minimizeToTray: boolean;
  collapsedGroupIds: number[];
}

export const PREFS_WHITELIST_KEYS = [
  'theme',
  'zoomFactor',
  'sidebarWidth',
  'workbenchWidth',
  'fileViewMode',
  'foldThinking',
  'spellcheck',
  'minimizeToTray',
  'collapsedGroupIds',
] as const;

export type PrefKey = (typeof PREFS_WHITELIST_KEYS)[number];
export const PREF_KEY_SET: ReadonlySet<string> = new Set(PREFS_WHITELIST_KEYS);

export const DEFAULT_PREFS: UiPrefs = {
  theme: 'light',
  zoomFactor: 1.0,
  sidebarWidth: 260,
  workbenchWidth: 420,
  fileViewMode: 'list',
  foldThinking: true,
  spellcheck: false,
  minimizeToTray: true,
  collapsedGroupIds: [],
};

export const ACCOUNT_SCOPED_PREF_KEYS: ReadonlySet<string> = new Set([
  'collapsedGroupIds',
  'homeCardOrder',
  'railPrimaryOrder',
  'railPluginOrder',
  'sidebarTreeExpand',
  'computeNodesSnapshot',
  'plushLookHints',
  'projectGroups',
]);

export const MIN_ZOOM_PCT = 70;
export const MAX_ZOOM_PCT = 150;
export const DEFAULT_ZOOM_PCT = 100;

export interface PrefStorageBackend {
  getItem(key: string): string | null;
  setItem(key: string, value: string): void;
  removeItem(key: string): void;
}

/**
 * Resolves the canonical storage key for a UI preference:
 * - Default/unset scope uses `bf.prefs.<k>` (1 read, no fallback).
 * - Explicit non-default account scope uses `bf.acct.v1.<scope>.<k>` for account-scoped keys
 *   (strictly isolated, 0 cross-account fallback) and `bf.prefs.<k>` for global device prefs.
 */
export function prefStorageKey(k: string, scopeKey: AccountScopeKey): string {
  if (ACCOUNT_SCOPED_PREF_KEYS.has(k) && scopeKey && scopeKey !== 'default') {
    return `bf.acct.v1.${scopeKey}.${k}`;
  }
  return `bf.prefs.${k}`;
}

export function readScopedPrefRaw(
  storage: PrefStorageBackend | null,
  k: string,
  scopeKey: AccountScopeKey,
): string | null {
  if (!storage) return null;
  try {
    return storage.getItem(prefStorageKey(k, scopeKey));
  } catch {
    return null;
  }
}

export function writeScopedPrefRaw(
  storage: PrefStorageBackend | null,
  k: string,
  val: string,
  scopeKey: AccountScopeKey,
): void {
  if (!storage) return;
  try {
    storage.setItem(prefStorageKey(k, scopeKey), val);
  } catch (err) {
    void err;
  }
}

export function removeScopedPrefRaw(
  storage: PrefStorageBackend | null,
  k: string,
  scopeKey: AccountScopeKey,
): void {
  if (!storage) return;
  try {
    storage.removeItem(prefStorageKey(k, scopeKey));
  } catch (err) {
    void err;
  }
}

export function readScopedPrefValue(
  storage: PrefStorageBackend | null,
  k: string,
  scopeKey: AccountScopeKey,
): unknown {
  const raw = readScopedPrefRaw(storage, k, scopeKey);
  if (raw === null) return undefined;
  try {
    return JSON.parse(raw);
  } catch {
    return raw;
  }
}

export function loadInitialScopedPrefs(
  storage: PrefStorageBackend | null,
  scopeKey: AccountScopeKey,
): UiPrefs {
  const result: UiPrefs = { ...DEFAULT_PREFS, collapsedGroupIds: [] };
  for (const k of PREFS_WHITELIST_KEYS) {
    const raw = readScopedPrefRaw(storage, k, scopeKey);
    if (raw === null) continue;
    try {
      applyParsedUiPrefEntry(result as unknown as Record<string, unknown>, k, JSON.parse(raw));
    } catch (err) {
      void err;
    }
  }
  return result;
}

export function clearAccountScopePrefStorage(
  storage: PrefStorageBackend | null,
  scopeKey: AccountScopeKey,
): void {
  for (const key of ACCOUNT_SCOPED_PREF_KEYS) {
    removeScopedPrefRaw(storage, key, scopeKey);
  }
}
