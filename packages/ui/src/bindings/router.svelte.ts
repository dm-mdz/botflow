export type MainPane = 'home' | 'chat' | 'files' | 'tasks' | 'usage' | 'tools' | 'plugin';

export type WorkbenchTab =
  | 'dynamic'
  | 'library'
  | 'preview'
  | 'computer'
  | 'terminal'
  | 'browser'
  | 'diff'
  | 'devices'
  | 'remote';

export type SettingsTab =
  | 'prefs'
  | 'accounts'
  | 'permissions'
  | 'security'
  | 'network'
  | 'storage'
  | 'vault'
  | 'data'
  | 'devices'
  | 'proxy';

export type CanonicalSettingsTab =
  | 'prefs'
  | 'permissions'
  | 'security'
  | 'vault'
  | 'storage';

export interface PairGuidePrefill {
  host: string;
  port?: number;
  deviceName?: string;
}

export function normalizeSettingsTab(tab: SettingsTab | string | undefined): CanonicalSettingsTab {
  if (tab === 'permissions' || tab === 'accounts' || tab === 'proxy') return 'permissions';
  if (tab === 'security') return 'security';
  if (tab === 'vault') return 'vault';
  if (tab === 'storage' || tab === 'data' || tab === 'devices') return 'storage';
  return 'prefs';
}

export interface ContextMenuItem {
  id: string;
  label: string;
  icon?: string;
  shortcut?: string;
  dividerBefore?: boolean;
  danger?: boolean;
  disabled?: boolean;
  onSelect: () => void;
}

export interface ContextMenuState {
  x: number;
  y: number;
  items: ContextMenuItem[];
}

class RouterStore {
  projId = $state<number>(0);
  homeScopeAll = $state<boolean>(true);
  convId = $state<number>(0);
  selectedBotId = $state<number>(0);
  activePane = $state<MainPane>('home');
  tasksViewMode = $state<'schedules' | 'approvals'>('schedules');
  activePluginId = $state<string | null>(null);

  workbenchOpen = $state<boolean>(true);
  workbenchTab = $state<WorkbenchTab>('dynamic');
  workbenchFullscreen = $state<boolean>(false);
  browserFloating = $state<boolean>(false);

  settingsOpen = $state<boolean>(false);
  settingsTab = $state<SettingsTab>('prefs');
  settingsFocusSection = $state<string | null>(null);

  shortcutsHelpOpen = $state<boolean>(false);
  notificationsOpen = $state<boolean>(false);
  projectModalMode = $state<'create' | 'edit' | null>(null);
  projectCopyModalProjId = $state<number | null>(null);
  projectCopyModalMode = $state<'copy_team' | 'deep_copy'>('copy_team');
  projectStructureModalProjId = $state<number | null>(null);
  projectStructureModalMode = $state<'share' | 'import'>('share');
  botModalMode = $state<'create' | 'edit' | null>(null);
  botModalTargetId = $state<number | null>(null);
  groupModalMode = $state<'create' | 'edit' | null>(null);
  groupModalConvId = $state<number | null>(null);
  accountLoginOpen = $state<boolean>(false);
  accountAvatarModalOpen = $state<boolean>(false);
  pairGuideOpen = $state<boolean>(false);
  pairGuidePrefill = $state<PairGuidePrefill | null>(null);
  secureStoreTodoId = $state<string | number | null>(null);
  contextMenu = $state<ContextMenuState | null>(null);

  private static readonly MAX_HISTORY = 64;
  private backStack = $state<MainPane[]>([]);
  private forwardStack = $state<MainPane[]>([]);
  private searchFocusHandlers = new Set<() => void>();

  get canGoBack(): boolean {
    return this.backStack.length > 0;
  }

  get canGoForward(): boolean {
    return this.forwardStack.length > 0;
  }

  isTaskSurfaceVisible(): boolean {
    return this.activePane === 'home' || this.activePane === 'tasks';
  }

  navigate(pane: MainPane): void {
    if (this.activePane !== pane) {
      const nextBack = [...this.backStack, this.activePane];
      this.backStack =
        nextBack.length > RouterStore.MAX_HISTORY
          ? nextBack.slice(nextBack.length - RouterStore.MAX_HISTORY)
          : nextBack;
      this.forwardStack = [];
      this.activePane = pane;
    }
  }

  openApprovalsCenter(): void {
    this.tasksViewMode = 'approvals';
    this.navigate('tasks');
  }

  openSchedules(): void {
    this.tasksViewMode = 'schedules';
    this.navigate('tasks');
  }

  goBack(): void {
    if (this.backStack.length === 0) return;
    const prev = this.backStack[this.backStack.length - 1];
    this.backStack = this.backStack.slice(0, -1);
    const nextFwd = [...this.forwardStack, this.activePane];
    this.forwardStack =
      nextFwd.length > RouterStore.MAX_HISTORY
        ? nextFwd.slice(nextFwd.length - RouterStore.MAX_HISTORY)
        : nextFwd;
    this.activePane = prev;
  }

  goForward(): void {
    if (this.forwardStack.length === 0) return;
    const next = this.forwardStack[this.forwardStack.length - 1];
    this.forwardStack = this.forwardStack.slice(0, -1);
    const nextBack = [...this.backStack, this.activePane];
    this.backStack =
      nextBack.length > RouterStore.MAX_HISTORY
        ? nextBack.slice(nextBack.length - RouterStore.MAX_HISTORY)
        : nextBack;
    this.activePane = next;
  }

  openWorkbenchTab(tab: WorkbenchTab): void {
    this.workbenchOpen = true;
    this.workbenchTab = tab;
  }

  returnFloatingBrowser(): void {
    this.browserFloating = false;
    this.openWorkbenchTab('browser');
  }

  openSettings(tab?: SettingsTab, focusSection?: string | null): void {
    if (tab) this.settingsTab = tab;
    this.settingsFocusSection = focusSection ?? null;
    this.settingsOpen = true;
  }

  clearSettingsFocusSection(): void {
    this.settingsFocusSection = null;
  }

  toggleSettings(): boolean {
    this.settingsOpen = !this.settingsOpen;
    return this.settingsOpen;
  }

  openSecureStoreModal(todoId: string | number): void {
    this.notificationsOpen = false;
    this.secureStoreTodoId = todoId;
  }

  openGroupModal(mode: 'create' | 'edit', convId?: number): void {
    this.groupModalMode = mode;
    this.groupModalConvId = convId ?? null;
  }

  openPairGuide(prefill?: PairGuidePrefill | null): void {
    this.pairGuidePrefill = prefill ?? null;
    this.pairGuideOpen = true;
  }

  closePairGuide(): void {
    this.pairGuideOpen = false;
    this.pairGuidePrefill = null;
  }

  openProjectCopyModal(projId: number, mode: 'copy_team' | 'deep_copy' = 'copy_team'): void {
    this.projectCopyModalMode = mode;
    this.projectCopyModalProjId = projId;
  }

  openProjectStructureModal(mode: 'share' | 'import' = 'share', projId?: number | null): void {
    this.projectStructureModalMode = mode;
    this.projectStructureModalProjId = projId && projId > 0 ? projId : (this.projId || 1);
  }

  closeTopOverlay(options?: { skipSettings?: boolean }): boolean {
    if (this.contextMenu) {
      this.contextMenu = null;
      return true;
    }
    if (this.secureStoreTodoId !== null) {
      this.secureStoreTodoId = null;
      return true;
    }
    if (this.accountLoginOpen) {
      this.accountLoginOpen = false;
      return true;
    }
    if (this.accountAvatarModalOpen) {
      this.accountAvatarModalOpen = false;
      return true;
    }
    if (this.groupModalMode !== null) {
      this.groupModalMode = null;
      this.groupModalConvId = null;
      return true;
    }
    if (this.projectCopyModalProjId !== null) {
      this.projectCopyModalProjId = null;
      this.projectCopyModalMode = 'copy_team';
      return true;
    }
    if (this.projectStructureModalProjId !== null) {
      this.projectStructureModalProjId = null;
      this.projectStructureModalMode = 'share';
      return true;
    }
    if (this.shortcutsHelpOpen) {
      this.shortcutsHelpOpen = false;
      return true;
    }
    if (this.notificationsOpen) {
      this.notificationsOpen = false;
      return true;
    }
    if (this.projectModalMode !== null) {
      this.projectModalMode = null;
      return true;
    }
    if (this.botModalMode !== null) {
      this.botModalMode = null;
      this.botModalTargetId = null;
      return true;
    }
    if (!options?.skipSettings && this.settingsOpen) {
      this.settingsOpen = false;
      this.settingsFocusSection = null;
      return true;
    }
    if (this.workbenchFullscreen) {
      this.workbenchFullscreen = false;
      return true;
    }
    return false;
  }

  registerSearchFocus(handler: () => void): () => void {
    this.searchFocusHandlers.add(handler);
    return () => {
      this.searchFocusHandlers.delete(handler);
    };
  }

  focusSearch(): void {
    this.triggerSearchFocus();
  }

  triggerSearchFocus(): void {
    for (const fn of this.searchFocusHandlers) {
      fn();
    }
  }

}

export const routerStore = new RouterStore();
