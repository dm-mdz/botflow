<script lang="ts">
  import './compact_shell.css';
  import { onMount, untrack } from 'svelte';
  import { approvalSelection, formatNotifFallbackMessage } from '../../app/approval_selection.svelte';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { dedupePendingItems } from '../../lib/pending_items';
  import { hostBridge, type MemoryPressureLevel, type ViewportMetricsPayload } from '../../app/host_platform_adapter';
  import { accountStore } from '../../bindings/account.svelte';
  import { chatStore, type ConversationItem } from '../../bindings/chat.svelte';
  import { clusterStore } from '../../bindings/cluster.svelte';
  import { connStore } from '../../bindings/conn.svelte';
  import { mediaPreviewStore } from '../../bindings/media_preview.svelte';
  import { prefsStore } from '../../bindings/prefs.svelte';
  import { presenceStore } from '../../bindings/presence.svelte';
  import { BF_AFAR_VIEWER_UNAVAILABLE, remoteDeskStore } from '../../bindings/remote_desk.svelte';
  import { normalizeSettingsTab, routerStore, type MainPane, type WorkbenchTab } from '../../bindings/router.svelte';
  import { streamStore } from '../../bindings/stream.svelte';
  import { tasksStore } from '../../bindings/tasks.svelte';
  import { todosStore } from '../../bindings/todos.svelte';
  import { voiceAsrConfigStore } from '../../bindings/voice_asr_config.svelte';
  import { workspaceStore, type BotItem } from '../../bindings/workspace.svelte';
  import { openOrCreateBotConv } from '../../app/app_actions';
  import { PrimaryUnreachableBanner } from '../../components/common';
  import { ApprovalsCenterPane } from '../../components/workbench';
  import CompactBottomDock from './CompactBottomDock.svelte';
  import CompactChatView from './CompactChatView.svelte';
  import CompactDevicesTab from './CompactDevicesTab.svelte';
  import CompactLeftDrawer from './CompactLeftDrawer.svelte';
  import CompactLibraryTab from './CompactLibraryTab.svelte';
  import CompactMasterStage from './CompactMasterStage.svelte';
  import CompactSubpageSheet from './CompactSubpageSheet.svelte';
  import CompactTopBar from './CompactTopBar.svelte';
  import CompactWorkbenchOverlay from './CompactWorkbenchOverlay.svelte';
  import { BACK_PRIORITY, registerCompactBackHandler } from './compact_back_stack';
  import { beginCompactTodoTakeoverById, dispatchCompactPreviewUrl, launchCompactRemoteDesk } from './compact_shell_actions';
  import { DEFAULT_PHONE_METRICS, resolveProjectPrimaryBot, sortPhoneProjects, type PhoneShellSlotProps, type PhoneSubpageId, type PhoneTabId, type PhoneTakeoverRequest } from './compact_types';
  interface Props extends PhoneShellSlotProps {
    metrics?: ViewportMetricsPayload; initialTab?: PhoneTabId; initialChatConvId?: number;
    initialDrawerOpen?: boolean; initialQuotaExpanded?: boolean;
    onOpenPreviewUrl?: (url: string, title?: string) => void; onOpenPairGuide?: () => void; onCreateProject?: () => void;
  }
  let {
    metrics = DEFAULT_PHONE_METRICS, initialTab = 'master', initialChatConvId = 0,
    initialDrawerOpen = false, initialQuotaExpanded = false,
    botsSlot, approvalsSlot, librarySlot, devicesSlot, masterSlot, vaultSlot, takeoverSlot,
    onOpenPreviewUrl, onOpenPairGuide, onCreateProject,
  }: Props = $props();

  const SETTINGS_SUBPAGES = new Set<string>(['prefs', 'accounts', 'permissions', 'security', 'vault', 'storage']);
  const initRoute = untrack(() => {
    if (initialChatConvId > 0) {
      routerStore.convId = initialChatConvId;
      routerStore.activePane = 'chat';
    }
    const pane = routerStore.activePane;
    const isDevicesRoute = routerStore.settingsOpen && routerStore.settingsTab === 'devices';
    const tab: PhoneTabId = approvalSelection.pendingApprovalId || pane === 'tasks' ? 'approvals' : pane === 'files' ? 'library' : isDevicesRoute ? 'devices' : initialTab;
    let page: PhoneSubpageId | null = null;
    if (routerStore.settingsOpen && !isDevicesRoute) page = normalizeSettingsTab(routerStore.settingsTab);
    else if (pane === 'usage') page = 'usage';
    else if (pane === 'tools') page = 'plugins';
    else if (pane === 'plugin') page = routerStore.activePluginId ? `plugin:${routerStore.activePluginId}` : 'plugins';
    if (pane === 'home') routerStore.homeScopeAll = true;
    return { tab, page, pane };
  });
  let activeTab = $state<PhoneTabId>(initRoute.tab), drawerOpen = $state(untrack(() => initialDrawerOpen));
  let subpage = $state<PhoneSubpageId | null>(initRoute.page), botSpaceTarget = $state<{ botId: number; projId: number } | null>(null);
  let takeoverReq = $state<PhoneTakeoverRequest | null>(null), memoryPressure = $state<MemoryPressureLevel>('normal');
  let lastWorkbenchFileRef: unknown = null, lastNonPreviewTab: WorkbenchTab = 'dynamic';
  let lastSyncedPane: MainPane = initRoute.pane, stageEl: HTMLElement | null = null;
  $effect(() => { remoteDeskStore.init(); });
  $effect(() => { if (connStore.status === 'connected' && !voiceAsrConfigStore.loaded) void voiceAsrConfigStore.preheat(false); });
  $effect(() => { if (routerStore.workbenchTab !== 'preview') lastNonPreviewTab = routerStore.workbenchTab; });
  $effect(() => {
    const isOpen = routerStore.settingsOpen;
    const rawTab = routerStore.settingsTab;
    let cancelled = false;
    queueMicrotask(() => {
      if (cancelled) return;
      if (!isOpen) {
        if (subpage && SETTINGS_SUBPAGES.has(subpage)) subpage = null;
        return;
      }
      if (rawTab === 'devices') {
        activeTab = 'devices';
        if (subpage && SETTINGS_SUBPAGES.has(subpage)) subpage = null;
      } else subpage = normalizeSettingsTab(rawTab);
    });
    return () => { cancelled = true; };
  });
  $effect(() => {
    const pane = routerStore.activePane;
    const pluginId = routerStore.activePluginId;
    if (pane === lastSyncedPane) return;
    lastSyncedPane = pane;
    let cancelled = false;
    queueMicrotask(() => {
      if (cancelled) return;
      if (pane === 'files') {
        activeTab = 'library';
        subpage = null;
      } else if (pane === 'tasks' && subpage !== 'schedules') {
        activeTab = 'approvals';
        subpage = null;
      } else if (pane === 'usage') subpage = 'usage';
      else if (pane === 'tools') subpage = 'plugins';
      else if (pane === 'plugin') subpage = pluginId ? `plugin:${pluginId}` : 'plugins';
      else if (pane === 'home') routerStore.homeScopeAll = true;
    });
    return () => { cancelled = true; };
  });
  $effect(() => {
    const target = mediaPreviewStore.workbenchFile;
    if (!target) {
      const had = lastWorkbenchFileRef !== null;
      lastWorkbenchFileRef = null;
      if (had && untrack(() => routerStore.workbenchTab) === 'preview') untrack(() => { routerStore.workbenchTab = lastNonPreviewTab; botSpaceTarget = null; });
      return;
    }
    if (target === lastWorkbenchFileRef) return;
    lastWorkbenchFileRef = target;
    untrack(() => {
      routerStore.workbenchTab = 'preview';
      if (botSpaceTarget === null) botSpaceTarget = { botId: target.botId || routerStore.selectedBotId || primaryBot?.id || 0, projId: target.projId || activeProjId };
    });
  });

  const activeProjects = $derived(sortPhoneProjects(workspaceStore.projects));
  const activeProjId = $derived(routerStore.projId > 0 ? routerStore.projId : (activeProjects[0]?.id ?? 0));
  const activeProject = $derived(activeProjects.find((p) => p.id === activeProjId) ?? activeProjects[0]);
  const activeProjectIndex = $derived(Math.max(0, activeProjects.findIndex((p) => p.id === activeProject?.id)));
  const activeProjBots = $derived(activeProject ? workspaceStore.botsByProject(activeProject.id, false) : []);
  const primaryBot = $derived(resolveProjectPrimaryBot(activeProject, activeProjBots));
  const busyBotsCount = $derived(workspaceStore.bots.filter((b) => !b.hidden && (presenceStore.isBusy(b.id) || Boolean(streamStore.activeBotPhase[b.id]))).length);
  const pendingApprovalsCount = $derived(dedupePendingItems(todosStore.items, tasksStore.decisions).totalCount);
  const routedConvId = $derived(routerStore.convId > 0 ? routerStore.convId : 0);
  const inFullscreenChat = $derived(routerStore.activePane === 'chat' && routedConvId > 0);
  const collapseInactiveTabs = $derived(memoryPressure === 'critical');
  const viewerDeviceId = $derived(clusterStore.status.localDeviceId || 'mobile_viewer');
  const viewerName = $derived(accountStore.accountName || 'BotFlow Mobile');
  const topBarTitle = $derived(activeTab === 'approvals' ? t('审批') : activeTab === 'library' ? t('资料') : activeTab === 'devices' ? t('设备') : t('首页'));

  $effect(() => hostBridge.onMemoryPressure?.((level) => { memoryPressure = level; }) ?? (() => {}));
  function setSyncedPane(pane: MainPane): void {
    lastSyncedPane = pane;
    routerStore.activePane = pane;
  }
  function syncRouterToTab(tab: PhoneTabId): void {
    if (tab === 'devices') {
      routerStore.settingsTab = 'devices';
      routerStore.settingsOpen = true;
      routerStore.homeScopeAll = true;
      return setSyncedPane('home');
    }
    routerStore.settingsOpen = false;
    if (tab === 'library') return setSyncedPane('files');
    if (tab === 'approvals') {
      routerStore.tasksViewMode = 'approvals';
      return setSyncedPane('tasks');
    }
    routerStore.homeScopeAll = true;
    setSyncedPane('home');
  }
  function selectTab(tab: PhoneTabId): void {
    activeTab = tab;
    subpage = null;
    syncRouterToTab(tab);
  }
  function handleRetapActiveTab(): void {
    if (subpage) closeSubpage();
    void hostBridge.triggerHaptic?.('selection')?.catch(() => undefined);
    if (!stageEl) return;
    const scrollers = new Set<HTMLElement>(Array.from(stageEl.querySelectorAll<HTMLElement>('.ph-scroll')));
    for (const el of stageEl.querySelectorAll<HTMLElement>('*')) {
      if (el.scrollTop > 0) scrollers.add(el);
    }
    for (const el of scrollers) {
      if (el.closest('.is-hidden')) continue;
      if (typeof el.scrollTo === 'function') el.scrollTo({ top: 0, behavior: 'smooth' });
      else el.scrollTop = 0;
    }
  }
  function openSubpage(page: PhoneSubpageId): void {
    subpage = page;
    if (SETTINGS_SUBPAGES.has(page)) {
      routerStore.settingsTab = normalizeSettingsTab(page);
      routerStore.settingsOpen = true;
      return;
    }
    routerStore.settingsOpen = false;
    if (page === 'usage') return setSyncedPane('usage');
    if (page === 'plugins') return setSyncedPane('tools');
    if (page === 'schedules') {
      routerStore.tasksViewMode = 'schedules';
      return setSyncedPane('tasks');
    }
    if (page.startsWith('plugin:')) {
      routerStore.activePluginId = page.slice('plugin:'.length);
      return setSyncedPane('plugin');
    }
  }
  function closeSubpage(): void {
    const prev = subpage;
    subpage = null;
    if (prev && SETTINGS_SUBPAGES.has(prev)) {
      if (activeTab === 'devices') {
        routerStore.settingsTab = 'devices';
        routerStore.settingsOpen = true;
      } else routerStore.settingsOpen = false;
    } else if (prev) syncRouterToTab(activeTab);
  }
  function openBotSpaceOverlay(botId: number, projId: number): void {
    mediaPreviewStore.clearWorkbenchFile();
    if (routerStore.workbenchTab === 'preview') routerStore.workbenchTab = lastNonPreviewTab;
    botSpaceTarget = { botId, projId };
  }
  function closeBotSpaceOverlay(): void {
    botSpaceTarget = null;
    mediaPreviewStore.clearWorkbenchFile();
    if (routerStore.workbenchTab === 'preview') routerStore.workbenchTab = lastNonPreviewTab;
  }
  function exitFullscreenChat(): void {
    routerStore.convId = 0;
    routerStore.selectedBotId = 0;
    syncRouterToTab(activeTab);
  }
  function openApprovalsFromNotification(): void {
    drawerOpen = false;
    closeBotSpaceOverlay();
    routerStore.notificationsOpen = false;
    selectTab('approvals');
  }

  onMount(() => {
    if (approvalSelection.pendingApprovalId) openApprovalsFromNotification();
    return approvalSelection.subscribeRoute(openApprovalsFromNotification);
  });
  function resolveSystemBackLayer(): string {
    if (routerStore.closeTopOverlay({ skipSettings: true })) return 'canonical_overlay';
    if (routerStore.pairGuideOpen && (connStore.status === 'connected' || Boolean(hostBridge.authToken))) {
      routerStore.pairGuideOpen = false;
      return 'canonical_overlay';
    }
    if (remoteDeskStore.state.transport !== 'idle' || remoteDeskStore.state.errorCode === BF_AFAR_VIEWER_UNAVAILABLE) {
      if (remoteDeskStore.state.todoId) void remoteDeskStore.handBackTakeover(viewerDeviceId).catch(() => undefined);
      else if (remoteDeskStore.state.errorCode === BF_AFAR_VIEWER_UNAVAILABLE) remoteDeskStore.dismissViewerUnavailable();
      else void remoteDeskStore.closeStandaloneAfar(viewerDeviceId).catch(() => undefined);
      takeoverReq = null;
      return 'takeover';
    }
    if (takeoverReq) {
      takeoverReq = null;
      return 'takeover';
    }
    if (botSpaceTarget) {
      closeBotSpaceOverlay();
      return 'shell_sheet';
    }
    if (subpage) {
      closeSubpage();
      return 'shell_sheet';
    }
    if (drawerOpen) {
      drawerOpen = false;
      return 'shell_sheet';
    }
    if (inFullscreenChat) {
      exitFullscreenChat();
      return 'fullscreen_chat';
    }
    if (activeTab !== 'master') {
      selectTab('master');
      return 'non_root_tab';
    }
    return '';
  }

  export function handleSystemBack(): boolean { return resolveSystemBackLayer() !== ''; }
  $effect(() => {
    if (typeof window === 'undefined') return;
    const unregBack = registerCompactBackHandler(BACK_PRIORITY.SHELL_ROOT, 'shell_root', resolveSystemBackLayer);
    const onKey = (ev: KeyboardEvent): void => {
      if (ev.key !== 'Escape' || ev.isComposing || ev.keyCode === 229 || ev.defaultPrevented) return;
      const backEv = new CustomEvent('bf:phone-back', { cancelable: true, detail: { source: 'escape', handled: false, layer: '' } });
      window.dispatchEvent(backEv);
      if (backEv.defaultPrevented || backEv.detail.handled) ev.preventDefault();
    };
    const onSelectTabEvt = (ev: Event): void => {
      const tab = (ev as CustomEvent<{ tab?: PhoneTabId }>).detail?.tab;
      if (!tab) return;
      if (routerStore.activePane === 'chat') exitFullscreenChat();
      drawerOpen = false;
      closeBotSpaceOverlay();
      selectTab(tab);
    };
    window.addEventListener('keydown', onKey);
    window.addEventListener('botflow:portrait-select-tab', onSelectTabEvt);
    return () => {
      unregBack();
      window.removeEventListener('keydown', onKey);
      window.removeEventListener('botflow:portrait-select-tab', onSelectTabEvt);
    };
  });
  function selectProject(projId: number): void { routerStore.projId = projId; }
  function swipeProject(dir: -1 | 1): void {
    if (activeProjects.length <= 1) return;
    const next = activeProjects[(activeProjectIndex + dir + activeProjects.length) % activeProjects.length];
    if (next) routerStore.projId = next.id;
  }
  function handleSelectBotFromSidebar(projId: number, bot: BotItem): void {
    const existing = chatStore.resolveDirectConvId(bot.id, projId, bot.dmConvId, bot.name);
    if (existing > 0 && chatStore.getConversation(existing)?.kind !== 'dm_bot') {
      openChat(existing, projId, bot.id);
      void chatStore.loadHistory(existing).catch(() => undefined);
      return;
    }
    void openOrCreateBotConv(projId, bot).then((cid) => { if (cid > 0) openChat(cid, projId, bot.id); }).catch(() => undefined);
  }
  function handleSelectConvFromSidebar(projId: number, conv: ConversationItem): void {
    openChat(conv.id, projId, !conv.isGroup ? (conv.memberBotIds[0] ?? 0) : 0);
    void chatStore.loadHistory(conv.id).catch(() => undefined);
  }
  function openChat(convId: number, projId: number, botId?: number): void {
    subpage = null;
    routerStore.settingsOpen = false;
    routerStore.projId = projId;
    routerStore.convId = convId;
    routerStore.selectedBotId = botId ?? 0;
    setSyncedPane('chat');
  }
  async function openPrimaryQuickChat(): Promise<void> {
    if (!activeProject || !primaryBot) return;
    const cid = await openOrCreateBotConv(activeProject.id, primaryBot).catch(() => 0);
    if (cid > 0) openChat(cid, activeProject.id, primaryBot.id);
  }
  function openCompactRemoteDesk(deviceId: string): void {
    if (takeoverSlot) {
      takeoverReq = launchCompactRemoteDesk({ deviceId, activeProjId, hasTakeoverSlot: true, viewerDeviceId, viewerName, metrics });
      return;
    }
    takeoverReq = { todoId: '', projId: activeProjId, deviceId };
    const node = clusterStore.nodes.find((n) => n.deviceId === deviceId);
    void remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: deviceId, hostDeviceName: node?.name || deviceId, viewerDeviceId, viewerName,
      viewerFormFactor: 'phone', presentation: 'mini_centered',
      rect: { x: 0, y: Math.round(metrics.safeAreaTop + 48), width: Math.max(320, Math.round(metrics.width)), height: Math.max(240, Math.round(metrics.height - metrics.safeAreaTop - metrics.safeAreaBottom - 96)) },
    }).catch(() => undefined);
  }
  const openPreviewUrl = (rawUrl: string, title?: string): void => dispatchCompactPreviewUrl(rawUrl, title, onOpenPreviewUrl);
</script>
<div class="bf-phone-shell" data-theme={prefsStore.resolvedTheme} data-memory-pressure={memoryPressure} data-testid="phone-shell">
  {#if !inFullscreenChat && activeTab !== 'bots'}
    <CompactTopBar title={topBarTitle} pendingBellCount={pendingApprovalsCount} suppressConnBanner={Boolean(hostBridge.isControlOnly)} onOpenDrawer={() => (drawerOpen = true)} onTapBell={activeTab !== 'approvals' ? () => selectTab('approvals') : undefined} onTapRightAction={activeTab === 'master' && onCreateProject ? () => onCreateProject() : undefined} />
  {/if}
  <PrimaryUnreachableBanner inFlow={true} onInspectDevices={() => selectTab('devices')} onOpenPairGuide={() => onOpenPairGuide?.()} />
  {#if approvalSelection.notifFallbackNotice && (inFullscreenChat || activeTab !== 'approvals' || !approvalsSlot)}
    {@const fb = approvalSelection.notifFallbackNotice}
    <div class="ph-card ph-notif-fb" role="status" data-testid="compact-notif-fallback-banner" data-fallback-reason={fb.reason}>
      <span class="ph-notif-fb-text">{formatNotifFallbackMessage(fb, isEn())}</span>
      <button type="button" class="ph-pill is-amber" data-testid="compact-notif-fallback-open" onclick={() => approvalSelection.setSelectedApprovalId(fb.approvalId)}>{isEn() ? 'Focus' : '定位'}</button>
      <button type="button" class="ph-pill is-muted" data-testid="compact-notif-fallback-dismiss" onclick={() => approvalSelection.clearNotifFallback()}>{isEn() ? 'Dismiss' : '关闭'}</button>
    </div>
  {/if}
  <main class="ph-stage" bind:this={stageEl}>
    {#if inFullscreenChat}
      <CompactChatView convId={routedConvId} projId={activeProjId} botId={routerStore.selectedBotId} onBack={exitFullscreenChat} onOpenBotSpace={openBotSpaceOverlay} onOpenPreviewUrl={openPreviewUrl} onOpenVoiceSettings={() => openSubpage('prefs')} />
    {:else}
      {#if activeTab === 'master' || !collapseInactiveTabs}
        <div class="ph-tab-pane" class:is-hidden={activeTab !== 'master'}>
          {#if masterSlot}{@render masterSlot({ activeProjId, onSelectProject: selectProject, onOpenChat: openChat, onOpenBotSpace: openBotSpaceOverlay })}{:else}<CompactMasterStage {activeProjId} onSelectProject={selectProject} onOpenChat={openChat} onOpenBotSpace={openBotSpaceOverlay} />{/if}
        </div>
      {/if}
      {#if activeTab === 'bots'}
        {#if botsSlot}{@render botsSlot({ activeProjId, onOpenDrawer: () => (drawerOpen = true), onSelectProject: selectProject, onSelectBotConv: handleSelectBotFromSidebar, onSelectConv: handleSelectConvFromSidebar, onToggleNotifications: () => selectTab('approvals') })}{/if}
      {:else if activeTab === 'approvals'}
        {#if approvalsSlot}{@render approvalsSlot({ onOpenTakeover: (tid, pid) => (takeoverReq = beginCompactTodoTakeoverById(tid, pid, activeProjId)) })}{:else}<ApprovalsCenterPane portraitMode={true} projId={activeProjId} enablePtr={true} onOpenTakeover={(todo) => (takeoverReq = beginCompactTodoTakeoverById(String(todo.id), todo.projId || activeProjId, activeProjId))} />{/if}
      {:else if activeTab === 'library'}
        {#if librarySlot}{@render librarySlot({ activeProjId, onOpenPreviewUrl: openPreviewUrl })}{:else}<CompactLibraryTab {activeProjId} onOpenPreviewUrl={openPreviewUrl} />{/if}
      {:else if activeTab === 'devices'}
        {#if devicesSlot}{@render devicesSlot({ onOpenRemoteDesk: openCompactRemoteDesk, onOpenPairEnroll: () => onOpenPairGuide?.() })}{:else}<CompactDevicesTab onOpenRemoteDesk={openCompactRemoteDesk} onOpenPairEnroll={() => onOpenPairGuide?.()} />{/if}
      {/if}
    {/if}
  </main>
  {#if !inFullscreenChat}
    <CompactBottomDock {activeTab} pendingApprovals={pendingApprovalsCount} busyBots={busyBotsCount} mascotBotId={primaryBot?.id ?? 0} mascotName={primaryBot?.name ?? activeProject?.name ?? 'BotFlow'} mascotAvatarJson={primaryBot?.avatarJson ?? null} projectCount={activeProjects.length} {activeProjectIndex} keyboardHeight={metrics.keyboardHeight} onSelectTab={selectTab} onRetapTab={handleRetapActiveTab} onCenterRetap={() => void openPrimaryQuickChat()} onSwipeProject={swipeProject} />
  {/if}
  <CompactLeftDrawer open={drawerOpen} {initialQuotaExpanded} onClose={() => (drawerOpen = false)} onOpenSubpage={openSubpage} onOpenPair={() => onOpenPairGuide?.()} />
  <CompactSubpageSheet page={subpage} projId={activeProjId} {vaultSlot} onClose={closeSubpage} />
  <CompactWorkbenchOverlay open={botSpaceTarget !== null} botId={botSpaceTarget?.botId ?? 0} projId={botSpaceTarget?.projId ?? activeProjId} onClose={closeBotSpaceOverlay} onOpenPreviewUrl={openPreviewUrl} onOpenRemoteDesk={openCompactRemoteDesk} />
  {#if takeoverReq && takeoverSlot}
    <div class="ph-takeover-host" data-testid="phone-takeover-host">{@render takeoverSlot({ request: takeoverReq, onClose: () => (takeoverReq = null) })}</div>
  {:else if remoteDeskStore.state.transport !== 'idle'}
    <div class="ph-takeover-host" style="pointer-events: none;" data-testid="phone-takeover-host"><div data-testid="phone-takeover-stage" data-transport={remoteDeskStore.state.transport}></div></div>
  {/if}
</div>
<style>
  .ph-notif-fb { display: flex; align-items: center; gap: 8px; margin: 6px 14px 0; padding: 8px 10px; border-color: var(--ph-amber-border); background: var(--ph-amber-bg); color: var(--ph-text); font-size: 12px; }
  .ph-notif-fb-text { flex: 1 1 auto; min-width: 0; }
</style>
