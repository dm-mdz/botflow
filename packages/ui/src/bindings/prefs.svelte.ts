import { scopeKeyForAccount, type AccountScopeKey } from '@botflow/core/transport';
import { DEFAULT_VOICE_HOTKEY, normalizeVoiceHotkey, parseStoredVoiceHotkey } from '../lib/voice_hotkey';
import { getHostPlatform, hostBridge } from '../rpc/host_bridge';
import { registerRpcLocaleProvider } from '../rpc/rpc_diag_hooks';
import {
  clearAccountScopePrefStorage, DEFAULT_ZOOM_PCT, loadInitialScopedPrefs, MAX_ZOOM_PCT,
  MIN_ZOOM_PCT, PREF_KEY_SET, PREFS_WHITELIST_KEYS, readScopedPrefRaw, readScopedPrefValue,
  removeScopedPrefRaw, writeScopedPrefRaw, type FileViewMode, type PrefKey, type PrefLanguage,
  type PrefStorageBackend, type ProcessFoldMode, type RailSide, type SystemNoticeDisplayMode,
  type ThemeMode, type UiPrefs,
} from './prefs_account_scope';
import {
  normalizeInitialLang, normalizeInitialProcessFoldMode, normalizeInitialRailSide,
  normalizeInitialStringList, normalizeInitialStringPref, normalizeInitialSystemNoticeDisplayMode,
  parseSidebarTreeExpandRaw, type SidebarTreeExpandSnapshot,
} from './prefs_init_helpers';
export type VoiceAsrPreferredEngine = 'native' | 'remote';
export {
  DEFAULT_ZOOM_PCT, MAX_ZOOM_PCT, MIN_ZOOM_PCT, parseSidebarTreeExpandRaw, PREFS_WHITELIST_KEYS,
  type FileViewMode, type PrefKey, type PrefLanguage, type ProcessFoldMode, type RailSide,
  type SidebarTreeExpandSnapshot, type SystemNoticeDisplayMode, type ThemeMode, type UiPrefs,
};

let activePrefScopeKey: AccountScopeKey = 'default';
const getPrefStorage = (): PrefStorageBackend | null => (typeof localStorage !== 'undefined' ? localStorage : null);
const readPrefRaw = (k: string, scopeKey: AccountScopeKey = activePrefScopeKey): string | null =>
  readScopedPrefRaw(getPrefStorage(), k, scopeKey);
const writePrefRaw = (k: string, val: string, scopeKey: AccountScopeKey = activePrefScopeKey): void =>
  writeScopedPrefRaw(getPrefStorage(), k, val, scopeKey);
const removePrefRaw = (k: string, scopeKey: AccountScopeKey = activePrefScopeKey): void =>
  removeScopedPrefRaw(getPrefStorage(), k, scopeKey);
const readPrefValue = (k: string): unknown => readScopedPrefValue(getPrefStorage(), k, activePrefScopeKey);

function loadInitialLang(): PrefLanguage { return normalizeInitialLang(readPrefValue('lang')); }
function loadInitialRailSideOverride(): RailSide | null { return normalizeInitialRailSide(readPrefValue('railSide')); }
function loadInitialShowCompanion(): boolean { return readPrefValue('showCompanion') === true; }
function loadInitialStringList(key: string): string[] { return normalizeInitialStringList(readPrefValue(key)); }
function loadInitialStringPref(key: string): string { return normalizeInitialStringPref(readPrefValue(key)); }
function loadInitialProcessFoldMode(): ProcessFoldMode { return normalizeInitialProcessFoldMode(readPrefValue('processFoldMode')); }
function loadInitialSystemNoticeDisplayMode(): SystemNoticeDisplayMode { return normalizeInitialSystemNoticeDisplayMode(readPrefValue('systemNoticeDisplayMode')); }
function loadInitialPrefs(): UiPrefs { return loadInitialScopedPrefs(getPrefStorage(), activePrefScopeKey); }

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
  railSideOverride = $state<RailSide | null>(loadInitialRailSideOverride());
  showCompanion = $state<boolean>(loadInitialShowCompanion());
  homeCardOrder = $state<string[]>(loadInitialStringList('homeCardOrder'));
  railPrimaryOrder = $state<string[]>(loadInitialStringList('railPrimaryOrder'));
  railPluginOrder = $state<string[]>(loadInitialStringList('railPluginOrder'));
  voiceInputDeviceId = $state<string>(loadInitialStringPref('voiceInputDeviceId'));
  voiceInputDeviceLabel = $state<string>(loadInitialStringPref('voiceInputDeviceLabel'));
  voiceHotkey = $state<string>(parseStoredVoiceHotkey(readPrefValue('voiceHotkey')));
  voiceHotkeyGlobal = $state<boolean>(readPrefValue('voiceHotkeyGlobal') === true);
  voiceAsrPreferredEngine = $state<VoiceAsrPreferredEngine>(
    readPrefValue('voiceAsrPreferredEngine') === 'remote' ? 'remote' : 'native',
  );
  voiceNativeAsrEnabled = $state<boolean>(readPrefValue('voiceNativeAsrEnabled') !== false);
  storageDir = $state<string>('');
  accountScopeKey = $state<AccountScopeKey>('default');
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
      } else if (typeof this.mediaQueryList.removeListener === 'function') {
        this.mediaQueryList.removeListener(this.mediaQueryHandler);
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
    } else if (typeof mql.addListener === 'function') {
      mql.addListener(handler);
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

  get railSide(): RailSide { return this.railSideOverride ?? 'left'; }
  set railSide(next: RailSide) { this.setRailSide(next); }
  setRailSide(next: RailSide): void {
    const normalized: RailSide = next === 'right' ? 'right' : 'left';
    this.railSideOverride = normalized;
    writePrefRaw('railSide', JSON.stringify(normalized));
  }
  reloadRailSide(): void {
    this.railSideOverride = loadInitialRailSideOverride();
  }
  clearRailSideOverride(): void {
    this.railSideOverride = null;
    removePrefRaw('railSide');
  }

  setLanguage(next: PrefLanguage): void { this.setLang(next); }
  get showVirtualCompanion(): boolean { return this.showCompanion; }

  setShowCompanion(next: boolean): void {
    this.showCompanion = Boolean(next);
    writePrefRaw('showCompanion', JSON.stringify(this.showCompanion));
  }

  setShowVirtualCompanion(next: boolean): void { this.setShowCompanion(next); }

  setHomeCardOrder(order: readonly string[]): void {
    this.homeCardOrder = [...order];
    writePrefRaw('homeCardOrder', JSON.stringify(this.homeCardOrder));
  }
  setRailPrimaryOrder(order: readonly string[]): void {
    this.railPrimaryOrder = [...order];
    writePrefRaw('railPrimaryOrder', JSON.stringify(this.railPrimaryOrder));
  }
  setRailPluginOrder(order: readonly string[]): void {
    this.railPluginOrder = [...order];
    writePrefRaw('railPluginOrder', JSON.stringify(this.railPluginOrder));
  }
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

  resetVoiceInputDevice(): void { this.setVoiceInputDevice('', ''); }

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
  setVoiceAsrPreferredEngine(engine: VoiceAsrPreferredEngine): void {
    const next: VoiceAsrPreferredEngine = engine === 'remote' ? 'remote' : 'native';
    this.voiceAsrPreferredEngine = next;
    writePrefRaw('voiceAsrPreferredEngine', JSON.stringify(next));
    if (next === 'remote' && this.voiceNativeAsrEnabled) this.setVoiceNativeAsrEnabled(false);
  }
  setVoiceNativeAsrEnabled(enabled: boolean): void {
    const next = Boolean(enabled);
    this.voiceNativeAsrEnabled = next;
    writePrefRaw('voiceNativeAsrEnabled', String(next));
    if (next && this.voiceAsrPreferredEngine !== 'native') this.setVoiceAsrPreferredEngine('native');
  }

  toggleTheme(): void { this.set('theme', this.resolvedTheme === 'dark' ? 'light' : 'dark'); }

  stepZoom(deltaSteps: number): number {
    const next = Math.min(1.5, Math.max(0.7, Math.round((this.zoomFactor + deltaSteps * 0.1) * 100) / 100));
    this.set('zoomFactor', next);
    return next;
  }

  resetZoom(): number { return this.zoomReset(); }

  get resolvedTheme(): 'light' | 'dark' {
    if (this.theme === 'light' || this.theme === 'dark') return this.theme;
    return this.systemPrefersDark ? 'dark' : 'light';
  }

  applyDomTheme(): void {
    if (typeof document !== 'undefined') {
      const platform = getHostPlatform();
      const isMobileHost = platform !== 'desktop' && platform !== 'web';
      document.documentElement.dataset.theme = this.resolvedTheme;
      document.documentElement.dataset.hostPlatform = platform;
      if (typeof window !== 'undefined') {
        const hasHost = Boolean(window.bfHost);
        const isElectron =
          !isMobileHost &&
          (hasHost || (typeof navigator !== 'undefined' && /Electron/i.test(navigator.userAgent)));
        if (isElectron) {
          document.documentElement.dataset.desktop = 'electron';
          document.documentElement.dataset.desktopMaterial = 'solid';
        } else {
          delete document.documentElement.dataset.desktop;
          delete document.documentElement.dataset.desktopMaterial;
        }
        if (hasHost || isElectron) {
          void hostBridge.setWindowTheme(this.theme);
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

  getAccountScope(): AccountScopeKey { return this.accountScopeKey; }

  setAccountScope(accountIdOrScope: string | null | undefined): AccountScopeKey {
    const next = scopeKeyForAccount(accountIdOrScope);
    activePrefScopeKey = next;
    this.accountScopeKey = next;
    const rawCollapsed = readPrefValue('collapsedGroupIds');
    this.collapsedGroupIds = Array.isArray(rawCollapsed)
      ? rawCollapsed.filter((v): v is number => typeof v === 'number')
      : [];
    this.homeCardOrder = loadInitialStringList('homeCardOrder');
    this.railPrimaryOrder = loadInitialStringList('railPrimaryOrder');
    this.railPluginOrder = loadInitialStringList('railPluginOrder');
    return next;
  }

  clearAccountScopePrefs(accountIdOrScope: string): void {
    const scope = scopeKeyForAccount(accountIdOrScope);
    clearAccountScopePrefStorage(getPrefStorage(), scope);
    if (scope === this.accountScopeKey) {
      this.collapsedGroupIds = [];
      this.homeCardOrder = [];
      this.railPrimaryOrder = [];
      this.railPluginOrder = [];
    }
  }

}

export const readSidebarTreeExpand = (): SidebarTreeExpandSnapshot | null => parseSidebarTreeExpandRaw(readPrefRaw('sidebarTreeExpand'));
export const writeSidebarTreeExpand = (snap: SidebarTreeExpandSnapshot): void => writePrefRaw('sidebarTreeExpand', JSON.stringify(snap));
export const clearSidebarTreeExpand = (): void => removePrefRaw('sidebarTreeExpand');
export const readComputeNodesSnapshotRaw = (): string | null => readPrefRaw('computeNodesSnapshot');
export const writeComputeNodesSnapshotRaw = (raw: string): void => writePrefRaw('computeNodesSnapshot', raw);
export const clearComputeNodesSnapshot = (): void => removePrefRaw('computeNodesSnapshot');
export const readPlushLookHintsRaw = (): string | null => readPrefRaw('plushLookHints');
export const writePlushLookHintsRaw = (raw: string): void => writePrefRaw('plushLookHints', raw);
export const clearPlushLookHints = (): void => removePrefRaw('plushLookHints');
export const readProjectGroupsRaw = (scopeKey?: AccountScopeKey): string | null => readPrefRaw('projectGroups', scopeKey);
export const writeProjectGroupsRaw = (raw: string, scopeKey?: AccountScopeKey): void => writePrefRaw('projectGroups', raw, scopeKey);
export const clearProjectGroupsRaw = (scopeKey?: AccountScopeKey): void => removePrefRaw('projectGroups', scopeKey);

export const prefsStore = new PrefsStore();
registerRpcLocaleProvider(() => prefsStore.lang === 'en-US');
