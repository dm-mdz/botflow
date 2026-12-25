import { DEFAULT_VOICE_HOTKEY, normalizeVoiceHotkey, parseStoredVoiceHotkey } from '../lib/voice-hotkey';
import { getHostPlatform, hostBridge } from '../rpc/host_bridge';

export type ThemeMode = 'system' | 'light' | 'dark';
export type PrefLanguage = 'zh-CN' | 'en-US';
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

const PREF_KEY_SET: ReadonlySet<string> = new Set(PREFS_WHITELIST_KEYS);

const DEFAULT_PREFS: UiPrefs = {
  theme: 'light',
  zoomFactor: 1.0,
  sidebarWidth: 260,
  workbenchWidth: 420,
  fileViewMode: 'list',
  foldThinking: false,
  spellcheck: false,
  minimizeToTray: true,
  collapsedGroupIds: [],
};

function readPrefRaw(k: string): string | null {
  try {
    return typeof localStorage !== 'undefined' ? localStorage.getItem(`bf.prefs.${k}`) : null;
  } catch {
    return null;
  }
}

function writePrefRaw(k: string, val: string): void {
  try {
    if (typeof localStorage !== 'undefined') {
      localStorage.setItem(`bf.prefs.${k}`, val);
    }
  } catch {
    // Storage quota or restricted context
  }
}

function removePrefRaw(k: string): void {
  try {
    if (typeof localStorage !== 'undefined') localStorage.removeItem(`bf.prefs.${k}`);
  } catch {
    // Ignore storage removal errors
  }
}

function readPrefValue(k: string): unknown {
  const raw = readPrefRaw(k);
  if (raw === null) return undefined;
  try {
    return JSON.parse(raw);
  } catch {
    return raw;
  }
}

function loadInitialLang(): PrefLanguage { const v = readPrefValue('lang'); return v === 'en-US' || v === 'zh-CN' ? v : 'zh-CN'; }
function loadInitialShowCompanion(): boolean { return readPrefValue('showCompanion') === true; }
function loadInitialStringList(key: string): string[] { const v = readPrefValue(key); return Array.isArray(v) ? v.filter((x): x is string => typeof x === 'string') : []; }
function loadInitialStringPref(key: string): string { const v = readPrefValue(key); return typeof v === 'string' ? v.trim() : ''; }
function loadInitialProcessFoldMode(): ProcessFoldMode { const v = readPrefValue('processFoldMode'); return v === 'auto' || v === 'always_fold' || v === 'always_expand' ? v : 'auto'; }
function loadInitialSystemNoticeDisplayMode(): SystemNoticeDisplayMode {
  const v = readPrefValue('systemNoticeDisplayMode');
  return v === 'expand' || v === 'collapse' || v === 'hide' ? v : 'expand';
}

function loadInitialPrefs(): UiPrefs {
  const result: UiPrefs = { ...DEFAULT_PREFS, collapsedGroupIds: [] };
  for (const k of PREFS_WHITELIST_KEYS) {
    const raw = readPrefRaw(k);
    if (raw === null) continue;
    try {
      const parsed = JSON.parse(raw);
      if (k === 'theme' && (parsed === 'system' || parsed === 'light' || parsed === 'dark')) {
        result.theme = parsed;
      } else if (k === 'zoomFactor' && typeof parsed === 'number') {
        result.zoomFactor = Math.min(1.5, Math.max(0.7, parsed));
      } else if (k === 'sidebarWidth' && typeof parsed === 'number') {
        result.sidebarWidth = Math.min(480, Math.max(180, parsed));
      } else if (k === 'workbenchWidth' && typeof parsed === 'number') {
        result.workbenchWidth = Math.min(800, Math.max(280, parsed));
      } else if (k === 'fileViewMode' && typeof parsed === 'string') {
        result.fileViewMode = parsed as FileViewMode;
      } else if (
        (k === 'foldThinking' ||
          k === 'spellcheck' ||
          k === 'minimizeToTray') &&
        typeof parsed === 'boolean'
      ) {
        result[k] = parsed;
      } else if (k === 'collapsedGroupIds' && Array.isArray(parsed)) {
        result.collapsedGroupIds = parsed.filter((v): v is number => typeof v === 'number');
      }
    } catch {
      // Ignore malformed stored value
    }
  }
  return result;
}

export const MIN_ZOOM_PCT = 70;
export const MAX_ZOOM_PCT = 150;
export const DEFAULT_ZOOM_PCT = 100;

class PrefsStore {
  private initial = loadInitialPrefs();
  theme = $state<ThemeMode>(this.initial.theme);
  zoomFactor = $state<number>(this.initial.zoomFactor);
  sidebarWidth = $state<number>(this.initial.sidebarWidth);
  workbenchWidth = $state<number>(this.initial.workbenchWidth);
  fileViewMode = $state<FileViewMode>(this.initial.fileViewMode);
  processFoldMode = $state<ProcessFoldMode>(loadInitialProcessFoldMode());
  systemNoticeDisplayMode = $state<SystemNoticeDisplayMode>(loadInitialSystemNoticeDisplayMode());
  spellcheck = $state<boolean>(this.initial.spellcheck);
  minimizeToTray = $state<boolean>(this.initial.minimizeToTray);
  collapsedGroupIds = $state<number[]>(this.initial.collapsedGroupIds);
  sidebarCollapsed = $state<boolean>(false);
  lang = $state<PrefLanguage>(loadInitialLang());
  showCompanion = $state<boolean>(loadInitialShowCompanion());
  homeCardOrder = $state<string[]>(loadInitialStringList('homeCardOrder'));
  railPrimaryOrder = $state<string[]>(loadInitialStringList('railPrimaryOrder'));
  railPluginOrder = $state<string[]>(loadInitialStringList('railPluginOrder'));
  voiceInputDeviceId = $state<string>(loadInitialStringPref('voiceInputDeviceId'));
  voiceInputDeviceLabel = $state<string>(loadInitialStringPref('voiceInputDeviceLabel'));
  voiceHotkey = $state<string>(parseStoredVoiceHotkey(readPrefValue('voiceHotkey')));
  voiceHotkeyGlobal = $state<boolean>(readPrefValue('voiceHotkeyGlobal') === true);
  storageDir = $state<string>('');
  private systemPrefersDark = $state<boolean>(
    typeof window !== 'undefined' && typeof window.matchMedia === 'function'
      ? window.matchMedia('(prefers-color-scheme: dark)').matches
      : false,
  );
  private mediaQueryList: MediaQueryList | null = null;
  private mediaQueryHandler: ((ev: MediaQueryListEvent) => void) | null = null;

  constructor() {
    this.syncSystemThemeListener();
  }

  syncSystemThemeListener(): void {
    if (typeof window === 'undefined' || typeof window.matchMedia !== 'function') return;
    if (this.mediaQueryList && this.mediaQueryHandler) {
      if (typeof this.mediaQueryList.removeEventListener === 'function') {
        this.mediaQueryList.removeEventListener('change', this.mediaQueryHandler);
      }
      this.mediaQueryList = null;
      this.mediaQueryHandler = null;
    }
    const mql = window.matchMedia('(prefers-color-scheme: dark)');
    this.systemPrefersDark = mql.matches;
    if (this.theme !== 'system') return;
    const handler = (ev: MediaQueryListEvent): void => {
      this.systemPrefersDark = ev.matches;
      this.applyDomTheme();
    };
    if (typeof mql.addEventListener === 'function') {
      mql.addEventListener('change', handler);
      this.mediaQueryList = mql;
      this.mediaQueryHandler = handler;
    }
  }

  get themeMode(): ThemeMode { return this.theme; }
  setThemeMode(mode: ThemeMode): void { this.set('theme', mode); }
  get zoomPct(): number { return Math.round(this.zoomFactor * 100); }
  get foldThinking(): boolean { return this.processFoldMode === 'always_fold'; }
  set foldThinking(v: boolean) { this.processFoldMode = v ? 'always_fold' : 'auto'; }

  setProcessFoldMode(mode: ProcessFoldMode): void {
    this.processFoldMode = mode;
    writePrefRaw('processFoldMode', JSON.stringify(mode));
    writePrefRaw('foldThinking', JSON.stringify(mode === 'always_fold'));
  }

  setSystemNoticeDisplayMode(mode: SystemNoticeDisplayMode): void {
    this.systemNoticeDisplayMode = mode;
    writePrefRaw('systemNoticeDisplayMode', JSON.stringify(mode));
  }

  reloadSystemNoticeDisplayMode(): void {
    this.systemNoticeDisplayMode = loadInitialSystemNoticeDisplayMode();
  }

  get collapseThoughtByDefault(): boolean { return this.foldThinking; }
  setCollapseThoughtByDefault(v: boolean): void { this.setProcessFoldMode(v ? 'always_fold' : 'auto'); }
  setSpellcheck(v: boolean): void { this.set('spellcheck', Boolean(v)); }
  get showTrayIcon(): boolean { return this.minimizeToTray; }
  setShowTrayIcon(v: boolean): void { this.set('minimizeToTray', Boolean(v)); }
  setStorageDir(dir: string): void { this.storageDir = dir; }
  get sidebarOpen(): boolean { return !this.sidebarCollapsed; }
  setSidebarOpen(open: boolean): void { this.sidebarCollapsed = !open; }
  get language(): PrefLanguage { return this.lang; }

  setLang(next: PrefLanguage): void {
    this.lang = next;
    writePrefRaw('lang', JSON.stringify(next));
  }

  setLanguage(next: PrefLanguage): void { this.setLang(next); }
  get showVirtualCompanion(): boolean { return this.showCompanion; }

  setShowCompanion(next: boolean): void {
    this.showCompanion = Boolean(next);
    writePrefRaw('showCompanion', JSON.stringify(this.showCompanion));
  }

  setShowVirtualCompanion(next: boolean): void { this.setShowCompanion(next); }

  setHomeCardOrder(order: readonly string[]): void { this.homeCardOrder = [...order]; writePrefRaw('homeCardOrder', JSON.stringify(this.homeCardOrder)); }
  setRailPrimaryOrder(order: readonly string[]): void { this.railPrimaryOrder = [...order]; writePrefRaw('railPrimaryOrder', JSON.stringify(this.railPrimaryOrder)); }
  setRailPluginOrder(order: readonly string[]): void { this.railPluginOrder = [...order]; writePrefRaw('railPluginOrder', JSON.stringify(this.railPluginOrder)); }
  reloadRailOrders(): void {
    this.railPrimaryOrder = loadInitialStringList('railPrimaryOrder');
    this.railPluginOrder = loadInitialStringList('railPluginOrder');
  }

  setVoiceInputDevice(deviceId: string, label = ''): void {
    const rawId = typeof deviceId === 'string' ? deviceId.trim() : '';
    const normalizedId = rawId === 'default' || rawId === 'communications' ? '' : rawId;
    const normalizedLabel = normalizedId && typeof label === 'string' ? label.trim() : '';
    this.voiceInputDeviceId = normalizedId;
    this.voiceInputDeviceLabel = normalizedLabel;
    writePrefRaw('voiceInputDeviceId', JSON.stringify(normalizedId));
    writePrefRaw('voiceInputDeviceLabel', JSON.stringify(normalizedLabel));
  }

  resetVoiceInputDevice(): void {
    this.setVoiceInputDevice('', '');
  }

  setVoiceHotkey(accel: string): void {
    const next = typeof accel === 'string' && accel.trim() ? normalizeVoiceHotkey(accel) : '';
    this.voiceHotkey = next;
    writePrefRaw('voiceHotkey', JSON.stringify(next));
  }
  resetVoiceHotkey(): void { this.setVoiceHotkey(DEFAULT_VOICE_HOTKEY); }
  setVoiceHotkeyGlobal(enabled: boolean): void {
    this.voiceHotkeyGlobal = Boolean(enabled);
    writePrefRaw('voiceHotkeyGlobal', JSON.stringify(this.voiceHotkeyGlobal));
  }

  toggleTheme(): void {
    this.set('theme', this.resolvedTheme === 'dark' ? 'light' : 'dark');
  }

  stepZoom(deltaSteps: number): number {
    const next = Math.min(1.5, Math.max(0.7, Math.round((this.zoomFactor + deltaSteps * 0.1) * 100) / 100));
    this.set('zoomFactor', next);
    return next;
  }

  resetZoom(): number {
    return this.zoomReset();
  }

  get resolvedTheme(): 'light' | 'dark' {
    if (this.theme === 'light' || this.theme === 'dark') return this.theme;
    return this.systemPrefersDark ? 'dark' : 'light';
  }

  applyDomTheme(): void {
    if (typeof document !== 'undefined') {
      const theme = this.resolvedTheme;
      document.documentElement.dataset.theme = theme;
      document.documentElement.dataset.hostPlatform = getHostPlatform();
      if (typeof window !== 'undefined') {
        const isElectron =
          Boolean(window.bfHost) ||
          (typeof navigator !== 'undefined' && /Electron/i.test(navigator.userAgent));
        if (isElectron) {
          document.documentElement.dataset.desktop = 'electron';
          document.documentElement.dataset.desktopMaterial = 'solid';
          void hostBridge.setWindowTheme(theme);
        }
      }
    }
  }

  set<K extends PrefKey>(key: K, value: UiPrefs[K]): void {
    if (!PREF_KEY_SET.has(key)) {
      throw new Error(`Key "${String(key)}" is not in UI prefs whitelist`);
    }
    if (key === 'zoomFactor') {
      const clamped = Math.min(1.5, Math.max(0.7, Math.round((value as number) * 100) / 100));
      this.zoomFactor = clamped;
      writePrefRaw('zoomFactor', JSON.stringify(clamped));
      void hostBridge.setZoomFactor(clamped);
      return;
    }
    if (key === 'theme') {
      this.theme = value as ThemeMode;
      writePrefRaw('theme', JSON.stringify(this.theme));
      this.syncSystemThemeListener();
      this.applyDomTheme();
      return;
    }
    if (key === 'minimizeToTray') {
      this.minimizeToTray = value as boolean;
      writePrefRaw('minimizeToTray', JSON.stringify(this.minimizeToTray));
      void hostBridge.setMinimizeToTray(this.minimizeToTray);
      return;
    }
    if (key === 'foldThinking') {
      const nextMode: ProcessFoldMode = value ? 'always_fold' : 'auto';
      this.processFoldMode = nextMode;
      writePrefRaw('processFoldMode', JSON.stringify(nextMode));
      writePrefRaw('foldThinking', JSON.stringify(Boolean(value)));
      return;
    }
    (this as Record<string, unknown>)[key] = value;
    writePrefRaw(key, JSON.stringify(value));
  }

  zoomIn(): number {
    const next = Math.min(1.5, Math.round((this.zoomFactor + 0.1) * 100) / 100);
    this.set('zoomFactor', next);
    return next;
  }

  zoomOut(): number {
    const next = Math.max(0.7, Math.round((this.zoomFactor - 0.1) * 100) / 100);
    this.set('zoomFactor', next);
    return next;
  }

  zoomReset(): number {
    this.set('zoomFactor', 1.0);
    return 1.0;
  }

  toggleSidebar(): boolean {
    this.sidebarCollapsed = !this.sidebarCollapsed;
    return this.sidebarCollapsed;
  }

  toggleGroupCollapsed(groupId: number): void {
    const has = this.collapsedGroupIds.includes(groupId);
    const next = has
      ? this.collapsedGroupIds.filter((id) => id !== groupId)
      : [...this.collapsedGroupIds, groupId];
    this.set('collapsedGroupIds', next);
  }

}

export interface SidebarTreeExpandSnapshot { v: 1; proj: Record<number, boolean>; lead: Record<number, boolean>; archivedOpen: boolean; }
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
    return { v: 1, proj: sanitizeIdBoolMap(p.proj), lead: sanitizeIdBoolMap(p.lead), archivedOpen: p.archivedOpen === true };
  } catch { return null; }
}
export function readSidebarTreeExpand(): SidebarTreeExpandSnapshot | null {
  return parseSidebarTreeExpandRaw(readPrefRaw('sidebarTreeExpand'));
}
export function writeSidebarTreeExpand(snap: SidebarTreeExpandSnapshot): void {
  writePrefRaw('sidebarTreeExpand', JSON.stringify(snap));
}
export function clearSidebarTreeExpand(): void {
  removePrefRaw('sidebarTreeExpand');
}
export function readComputeNodesSnapshotRaw(): string | null {
  return readPrefRaw('computeNodesSnapshot');
}
export function writeComputeNodesSnapshotRaw(raw: string): void {
  writePrefRaw('computeNodesSnapshot', raw);
}
export function clearComputeNodesSnapshot(): void {
  removePrefRaw('computeNodesSnapshot');
}
export function readPlushLookHintsRaw(): string | null {
  return readPrefRaw('plushLookHints');
}
export function writePlushLookHintsRaw(raw: string): void {
  writePrefRaw('plushLookHints', raw);
}
export function clearPlushLookHints(): void {
  removePrefRaw('plushLookHints');
}

export const prefsStore = new PrefsStore();
