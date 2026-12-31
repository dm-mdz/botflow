import { chatStore, type ConversationItem } from '../bindings/chat.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { normalizeSettingsTab, routerStore, type SettingsTab } from '../bindings/router.svelte';
import type { TodoItem } from '../bindings/todos.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import { findExistingBotConvId, openOrCreateBotConv } from './app_actions';

export type AppSettingsSectionId = SettingsTab;

function mapSettingsSection(sec: AppSettingsSectionId): SettingsTab {
  if (sec === 'proxy') return 'proxy';
  return normalizeSettingsTab(sec);
}

export function createAppShellState() {
  const validProjId = $derived(
    routerStore.projId > 0 && workspaceStore.getProject(routerStore.projId)
      ? routerStore.projId
      : null,
  );
  const activeProjId = $derived(
    validProjId ??
      workspaceStore.projects.find((p) => !p.archived)?.id ??
      workspaceStore.projects[0]?.id ??
      null,
  );
  const activeConvId = $derived(
    routerStore.convId > 0 && chatStore.getConversation(routerStore.convId)
      ? routerStore.convId
      : routerStore.convId > 0
        ? routerStore.convId
        : null,
  );

  const openSettings = (sec: AppSettingsSectionId = 'prefs'): void => {
    routerStore.openSettings(mapSettingsSection(sec));
  };

  const openCreateProj = (): void => {
    routerStore.projectModalMode = 'create';
  };

  const openEditProj = (proj: ProjectItem): void => {
    routerStore.projId = proj.id;
    routerStore.projectModalMode = 'edit';
  };

  const openEditProjById = (id: number): void => {
    const p = workspaceStore.getProject(id);
    if (p) openEditProj(p);
  };

  const selectProject = (projId: number, focusConvId?: number | null): void => {
    routerStore.projId = projId;
    if (focusConvId && focusConvId > 0) {
      routerStore.homeScopeAll = false;
      routerStore.convId = focusConvId;
      routerStore.navigate('chat');
      void chatStore.loadHistory(focusConvId).catch(() => undefined);
    } else {
      routerStore.homeScopeAll = false;
      routerStore.navigate('home');
    }
  };

  const selectAllProjects = (): void => {
    routerStore.homeScopeAll = true;
    routerStore.navigate('home');
  };

  const selectBotConv = (projId: number, bot: BotItem): void => {
    routerStore.projId = projId;
    routerStore.selectedBotId = bot.id;
    routerStore.homeScopeAll = false;
    const existingId = findExistingBotConvId(projId, bot.id);
    if (existingId) {
      routerStore.convId = existingId;
      routerStore.navigate('chat');
      void chatStore.loadHistory(existingId).catch(() => undefined);
      return;
    }
    void openOrCreateBotConv(projId, bot).then((convId) => {
      routerStore.convId = convId;
      routerStore.navigate('chat');
      void chatStore.loadHistory(convId).catch(() => undefined);
    });
  };

  const selectBotById = (botId: number): void => {
    const b = workspaceStore.getBot(botId);
    if (b) selectBotConv(b.projId, b);
  };

  const selectConv = (projId: number, conv: ConversationItem): void => {
    routerStore.projId = projId;
    routerStore.homeScopeAll = false;
    routerStore.convId = conv.id;
    routerStore.navigate('chat');
    void chatStore.loadHistory(conv.id).catch(() => undefined);
  };

  const openCreateBot = (projId?: number | null): void => {
    const target = projId ?? activeProjId;
    if (!target) {
      openCreateProj();
      return;
    }
    routerStore.projId = target;
    routerStore.botModalTargetId = null;
    routerStore.botModalMode = 'create';
  };

  const openEditBot = (bot: BotItem): void => {
    routerStore.projId = bot.projId;
    routerStore.botModalTargetId = bot.id;
    routerStore.botModalMode = 'edit';
  };

  const openCreateGroup = (projId?: number | null): void => {
    const target = projId ?? activeProjId;
    if (!target) {
      openCreateProj();
      return;
    }
    routerStore.projId = target;
    routerStore.openGroupModal('create');
  };

  const jumpTodo = (todo: TodoItem): void => {
    routerStore.notificationsOpen = false;
    if (todo.kind === 'secure_store') {
      routerStore.openSecureStoreModal(todo.id);
      return;
    }
    if (todo.convId > 0) {
      if (todo.projId > 0) routerStore.projId = todo.projId;
      routerStore.convId = todo.convId;
      routerStore.navigate('chat');
      void chatStore.loadHistory(todo.convId).catch(() => undefined);
    } else {
      routerStore.openWorkbenchTab('dynamic');
    }
  };

  return {
    get sidebarOpen() {
      return prefsStore.sidebarOpen;
    },
    toggleSidebar: () => {
      prefsStore.setSidebarOpen(!prefsStore.sidebarOpen);
    },
    get notifOpen() {
      return routerStore.notificationsOpen;
    },
    setNotifOpen: (v: boolean) => {
      routerStore.notificationsOpen = v;
    },
    openAccountModal: () => {
      routerStore.accountLoginOpen = true;
    },
    get activeProjId() {
      return activeProjId;
    },
    get activeConvId() {
      return activeConvId;
    },
    openSettings,
    openCreateProj,
    openEditProj,
    openEditProjById,
    selectProject,
    selectAllProjects,
    selectBotConv,
    selectBotById,
    selectConv,
    openCreateBot,
    openEditBot,
    openCreateGroup,
    jumpTodo,
  };
}
