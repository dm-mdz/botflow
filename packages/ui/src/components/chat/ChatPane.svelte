<script lang="ts">
  import './chat_pane.css';
  import { tick, untrack } from 'svelte';
  import { t } from '../../lib/i18n/index.svelte';
  import {
    chatStore,
    discoverProjectDissolvedConvs,
    getConvListHostGeneration,
  } from '../../bindings/chat.svelte';
  import { draftsStore } from '../../bindings/drafts.svelte';
  import { prefsStore } from '../../bindings/prefs.svelte';
  import { presenceStore } from '../../bindings/presence.svelte';
  import { routerStore, type WorkbenchTab } from '../../bindings/router.svelte';
  import { streamStore } from '../../bindings/stream.svelte';
  import { isPresenceBusyForSelfHeal } from '../../bindings/stream_turn_helpers';
  import { tasksStore } from '../../bindings/tasks.svelte';
  import { isRetiredWorker, workspaceStore, type BotItem } from '../../bindings/workspace.svelte';
  import * as bp from './bot_perspective';
  import {
    executeBotPerspectiveLoadMoreTop,
    launchBotPerspectiveHydration,
  } from './bot_perspective_hydrator';
  import * as ca from './chat_actions';
  import * as ctrl from './chat_pane_controller';
  import {
    exportChatPaneTranscript,
    findLatestAssistantTimelineKey,
    resolveVisibleSelfHealConvId,
    runChatEnterResumeProbe,
  } from './chat_pane_effects';
  import type { ChatTimelineMsg } from './chat_timeline_merge';
  import ChatApprovalDock from './ChatApprovalDock.svelte';
  import ChatHeaderBar from './ChatHeaderBar.svelte';
  import { attachKeyboardAvoidance } from './chat_pane_keyboard';
  import ChatPaneFooter from './ChatPaneFooter.svelte';
  import ChatPaneTimeline, { type ChatPaneTimelineHandle } from './ChatPaneTimeline.svelte';
  import ChatSearchBar from './ChatSearchBar.svelte';
  import ChatStatusBanners from './ChatStatusBanners.svelte';
  import { scrollToAndHighlightMessage } from './MessageQuoteCard.svelte';
  import { readingAnchorStore } from '../../bindings/reading_anchor';
  import { isHideableOrdinarySystemNotice } from './system_notice_parser';
  import { shouldPinOnKeyboardGrow } from './virtual_list_helper';

  let props: bp.ChatPaneProps = $props();

  let perspective = $state<bp.ChatPerspective>('dialog');
  let anchorBotId = $state<number | null>(null);
  let selectedSessionConvId = $state<number | null>(null);
  let viewingRetiredWorker = $state<BotItem | null>(null);
  let botViewSendConvId = $state<number | null>(null);
  let lastConvKey = '';
  const enterResumeProbeAt = new Map<number, number>();
  let lastEnterProbeKey = '';
  let prevSelfHealBusyKey = '';
  let sendError = $state<string | null>(null);
  let sendPrimaryUnreachable = $state(false);
  let actionNotice = $state<string | null>(null);
  let searchOpen = $state(false);
  let activeMsgIndex = $state(0);
  let botRenderLimit = $state(bp.BOT_PERSPECTIVE_INITIAL_RENDER_WINDOW);
  let pendingBotHydrateConvIds = $state<number[]>([]);
  let loadingPendingBotBatch = $state(false);
  let listPinned = $state(true);
  let showScrollBottomBtn = $state(false);
  let chatEl: HTMLElement | undefined = $state();
  let kbFallbackPx = $state(0);
  let effectiveKbPx = $state(0);
  let listWrapEl: HTMLDivElement | undefined = $state();
  let msgListRef: ChatPaneTimelineHandle | undefined = $state();

  const resolvedProjId = $derived(
    props.projId ?? (routerStore.projId || workspaceStore.projects[0]?.id || 0),
  );
  const resolvedConvId = $derived(props.convId ?? routerStore.convId);
  const isPaneVisible = $derived(props.paneVisible !== false);
  const workbenchOpen = $derived(props.workbenchOpen ?? routerStore.workbenchOpen);
  const activeWorkbenchTab = $derived(props.activeWorkbenchTab ?? routerStore.workbenchTab);
  const project = $derived(workspaceStore.getProject(resolvedProjId) ?? null);
  const routeConv = $derived(chatStore.getConversation(resolvedConvId) ?? null);
  const resolvedDirectBot = $derived(
    bp.resolveDirectBotForConv(routeConv, resolvedProjId, routerStore.selectedBotId) ??
      (!routeConv?.isGroup
        ? (workspaceStore.getBotOrRetired(routeConv?.memberBotIds[0] ?? routerStore.selectedBotId) ?? null)
        : null),
  );
  const activePerspectiveBot = $derived(
    anchorBotId ? (workspaceStore.getBotOrRetired(anchorBotId) ?? null) : null,
  );
  const effectiveConvId = $derived(
    perspective === 'session' && selectedSessionConvId ? selectedSessionConvId : resolvedConvId,
  );
  const effectiveConv = $derived(chatStore.getConversation(effectiveConvId) ?? routeConv);
  const primaryBot = $derived(activePerspectiveBot ?? resolvedDirectBot);
  const activeRetiredWorker = $derived(
    (viewingRetiredWorker && !workspaceStore.getBot(viewingRetiredWorker.id)
      ? viewingRetiredWorker
      : null) ?? (primaryBot && isRetiredWorker(primaryBot) ? primaryBot : null),
  );
  const botConvs = $derived(activePerspectiveBot ? bp.listBotConvs(resolvedProjId, activePerspectiveBot.id) : []);
  const activeBotSendTargets = $derived(botConvs.filter((c) => !c.dissolved));
  const botConvIdsKey = $derived(botConvs.map((c) => c.id).join(','));
  const activeBotConvIdsKey = $derived(activeBotSendTargets.map((c) => c.id).join(','));
  const composerTargetConv = $derived(
    perspective === 'bot' && botViewSendConvId ? (activeBotSendTargets.find((c) => c.id === botViewSendConvId) ?? routeConv) : effectiveConv,
  );
  const composerTargetConvId = $derived(composerTargetConv?.id ?? effectiveConvId);
  const listKey = $derived(
    perspective === 'bot'
      ? `bot:${anchorBotId ?? 0}:${effectiveConvId}`
      : `${perspective}:${effectiveConvId}`,
  );
  const recentConvs = $derived(bp.listSwitcherConvs(resolvedProjId, activePerspectiveBot?.id ?? null));
  const peerBots = $derived(workspaceStore.botsByProject(resolvedProjId, false).filter((b) => !activePerspectiveBot || b.id !== activePerspectiveBot.id));
  const selectedSessionLabel = $derived(
    viewingRetiredWorker ? viewingRetiredWorker.name : perspective === 'session' && effectiveConv ? bp.formatConvDisplayName(effectiveConv, activePerspectiveBot) : '',
  );
  const perspectiveIndicator = $derived(bp.formatPerspectiveIndicator(perspective, activePerspectiveBot, selectedSessionLabel));
  const combinedMessages = $derived<ChatTimelineMsg[]>(
    perspective === 'bot' && activePerspectiveBot ? bp.buildBotPerspectiveMessages(botConvs, activePerspectiveBot.id) : ca.buildCombinedConvMessages(effectiveConvId, primaryBot?.id),
  );
  const visibleMessages = $derived<ChatTimelineMsg[]>(
    prefsStore.systemNoticeDisplayMode === 'hide' ? combinedMessages.filter((m) => !isHideableOrdinarySystemNotice(m)) : combinedMessages,
  );
  const botWindow = $derived(
    perspective === 'bot' ? bp.sliceBotPerspectiveRenderWindow(visibleMessages, botRenderLimit) : { visible: visibleMessages, windowOffset: 0, hiddenCount: 0 },
  );
  const hasActiveStream = $derived(
    perspective === 'bot' && activePerspectiveBot ? botConvs.some((c) => streamStore.getHot(c.id)?.active === true) : streamStore.getHot(effectiveConvId)?.active === true,
  );
  const latestAssistantKey = $derived(findLatestAssistantTimelineKey(combinedMessages));
  const pendingReviewIdx = $derived(ctrl.findPendingReviewIndex(visibleMessages));
  const pendingReviewKey = $derived(pendingReviewIdx >= 0 ? (visibleMessages[pendingReviewIdx]?.key ?? '') : '');
  const isDissolved = $derived(effectiveConv?.dissolved === true);
  const handoffSummary = $derived(primaryBot?.handoffSummaryEnabled ?? true);
  const botPaused = $derived(primaryBot ? tasksStore.isScopePaused('bot', primaryBot.id) : false);
  const vendorNotice = $derived(chatStore.vendorNoticeByConv[effectiveConvId] ?? null);
  const offlineQueuedMsgs = $derived(chatStore.getQueuedMessages(effectiveConvId));
  const execDeviceOffline = $derived(ca.isExecDeviceOfflineBot(primaryBot));

  $effect(() => {
    const cur = routeConv;
    const directBotId = resolvedDirectBot?.id ?? 0;
    const key = `${resolvedConvId}|${cur?.isGroup ? 'g' : 'd'}|${cur?.memberBotIds.join(',') ?? ''}|${directBotId}`;
    if (key === lastConvKey) return;
    lastConvKey = key;
    untrack(() => {
      const nextAnchor = cur?.isGroup ? null : directBotId > 0 ? directBotId : null;
      anchorBotId = nextAnchor;
      selectedSessionConvId = null;
      viewingRetiredWorker = null;
      botViewSendConvId = null;
      botRenderLimit = bp.BOT_PERSPECTIVE_INITIAL_RENDER_WINDOW;
      pendingBotHydrateConvIds = [];
      loadingPendingBotBatch = false;
      const saved = chatStore.getPerspective(resolvedConvId);
      perspective = nextAnchor ? (saved === 'bot' ? 'bot' : 'dialog') : 'dialog';
    });
  });

  $effect(() => {
    const ttlMs = ca.DEFAULT_HISTORY_REUSE_TTL_MS;
    if (perspective === 'bot' && activePerspectiveBot) {
      const botId = activePerspectiveBot.id;
      const projId = resolvedProjId;
      void activeBotConvIdsKey;
      return launchBotPerspectiveHydration({
        projId, botId, ttlMs, hostGen: getConvListHostGeneration(), getHostGen: getConvListHostGeneration,
        getActiveConvs: () => untrack(() => activeBotSendTargets),
        getAllBotConvs: () => untrack(() => bp.listBotConvs(projId, botId)),
        getCachedCount: (cid) => untrack(() => chatStore.getMessages(cid).length),
        hasActiveStream: (cid) => untrack(() => streamStore.getHot(cid)?.active === true),
        loadHistoryFallback: (cid, limit, ttl) => ca.loadConvHistory(cid, { limit, ttlMs: ttl }),
        ensureDissolvedLoaded: (pid) =>
          discoverProjectDissolvedConvs(pid, () => chatStore.conversations, (next) => { chatStore.conversations = next; }),
        getPendingIds: () => untrack(() => pendingBotHydrateConvIds),
        setPendingIds: (next) => { pendingBotHydrateConvIds = next; },
      });
    }
    if (effectiveConvId > 0) void ca.loadConvHistory(effectiveConvId, { ttlMs });
  });

  const renderedVisibleConvIds = $derived.by(() => {
    if (!isPaneVisible) return new Set<number>();
    if (perspective === 'bot' && activePerspectiveBot) {
      void botConvIdsKey;
      return new Set(untrack(() => activeBotSendTargets).map((c) => c.id));
    }
    return effectiveConvId > 0 ? new Set([effectiveConvId]) : new Set<number>();
  });

  $effect(() => { streamStore.setVisibleConvIds(renderedVisibleConvIds, true); });
  $effect(() => () => {
    const snap = msgListRef?.captureCurrentAnchor?.();
    if (snap) readingAnchorStore.save(snap);
    streamStore.clearVisibleConvOverride();
  });

  $effect(() => {
    if (!isPaneVisible) { lastEnterProbeKey = ''; return; }
    const p = perspective;
    const apBot = activePerspectiveBot;
    const pBot = primaryBot;
    const eCid = effectiveConvId;
    const bKey = botConvIdsKey;
    lastEnterProbeKey = untrack(() =>
      runChatEnterResumeProbe({
        perspective: p,
        activePerspectiveBot: apBot,
        primaryBot: pBot,
        effectiveConvId: eCid,
        botConvIdsKey: bKey,
        activeBotSendTargets,
        lastEnterProbeKey,
        enterResumeProbeAt,
      }),
    );
  });

  const selfHealBot = $derived(perspective === 'bot' ? activePerspectiveBot : primaryBot);
  const visibleSelfHealConvId = $derived(
    resolveVisibleSelfHealConvId({
      isPaneVisible,
      isDocumentHidden: streamStore.isDocumentHidden,
      perspective,
      activePerspectiveBotId: activePerspectiveBot?.id ?? null,
      renderedVisibleConvIds,
      effectiveConvId,
      firstBotTargetConvId: activeBotSendTargets[0]?.id ?? 0,
    }),
  );
  const visibleSelfHealBotBusy = $derived(
    Boolean(selfHealBot && isPresenceBusyForSelfHeal(presenceStore.get(selfHealBot.id).state)),
  );
  const visibleSelfHealStreamActive = $derived(
    visibleSelfHealConvId > 0 ? streamStore.getHot(visibleSelfHealConvId)?.active === true : false,
  );

  $effect(() => {
    const cid = visibleSelfHealConvId;
    const busyKey = cid > 0 && visibleSelfHealBotBusy ? `${cid}:${selfHealBot?.id ?? 0}` : '';
    const becameBusyOnVisibleConv = Boolean(busyKey && busyKey !== prevSelfHealBusyKey);
    prevSelfHealBusyKey = busyKey;
    if (cid <= 0 || !visibleSelfHealBotBusy || visibleSelfHealStreamActive) return;
    if (becameBusyOnVisibleConv) streamStore.requestVisibleBusySelfHealResume(cid);
    return ctrl.scheduleBoundedSelfHealResume({
      delaysMs: ctrl.DEFAULT_SELF_HEAL_DELAYS_MS,
      isStillNeeded: () => !streamStore.getHot(cid)?.active && visibleSelfHealBotBusy,
      runAttempt: () => { streamStore.requestVisibleBusySelfHealResume(cid); },
    });
  });

  $effect(() => {
    const el = chatEl;
    if (!el) return;
    return attachKeyboardAvoidance(el, (st, grew) => {
      kbFallbackPx = st.fallbackKbPx;
      effectiveKbPx = st.effectiveKbPx;
      if (shouldPinOnKeyboardGrow(grew, listPinned)) {
        void tick().then(() => { if (listPinned) msgListRef?.scrollToBottom(true); });
      }
    });
  });

  $effect(() => ctrl.attachChatSearchShortcuts({
    getSearchOpen: () => searchOpen, onOpenSearch: () => (searchOpen = true),
    onCloseSearch: () => { searchOpen = false; chatStore.clearSearch(); },
  }));

  function scrollToCombinedIndex(fullIdx: number): void {
    const total = visibleMessages.length;
    if (total === 0) return;
    const clamped = Math.max(0, Math.min(total - 1, fullIdx));
    activeMsgIndex = clamped;
    if (perspective === 'bot' && clamped < botWindow.windowOffset) {
      botRenderLimit = Math.max(botRenderLimit, total - clamped);
      void tick().then(() => { msgListRef?.scrollToIndex(Math.max(0, clamped - botWindow.windowOffset)); });
      return;
    }
    msgListRef?.scrollToIndex(Math.max(0, clamped - botWindow.windowOffset));
  }

  async function handleLoadMoreTop(): Promise<number> {
    if (perspective !== 'bot') return chatStore.loadOlderHistory(effectiveConvId, 100);
    return executeBotPerspectiveLoadMoreTop({
      hiddenCount: botWindow.hiddenCount, windowStep: bp.BOT_PERSPECTIVE_RENDER_WINDOW_STEP,
      pendingIds: pendingBotHydrateConvIds, loadingPending: loadingPendingBotBatch,
      convs: botConvs, ttlMs: ca.DEFAULT_HISTORY_REUSE_TTL_MS,
      hostGen: getConvListHostGeneration(), getHostGen: getConvListHostGeneration,
      getCombinedCount: () => combinedMessages.length,
      pickOldestConvIds: () => bp.pickOldestLoadMoreConvIds(botConvs, combinedMessages, (cid) => chatStore.hasMoreHistory(cid), 2),
      loadHistoryFallback: (cid, limit, ttl) => ca.loadConvHistory(cid, { limit, ttlMs: ttl }),
      setLoadingPending: (loading) => { loadingPendingBotBatch = loading; },
      setPendingIds: (next) => { pendingBotHydrateConvIds = next; },
      expandRenderLimit: (delta) => { botRenderLimit += delta; },
    });
  }

  const handlers = ctrl.createChatPaneHandlers({
    getProjId: () => resolvedProjId, getEffectiveConvId: () => effectiveConvId,
    getComposerTargetConv: () => composerTargetConv, getPrimaryBot: () => primaryBot,
    getPerspective: () => perspective, getActivePerspectiveBot: () => activePerspectiveBot,
    isSendBlocked: () => isDissolved || Boolean(activeRetiredWorker),
    getCombinedMessages: () => visibleMessages,
    getMsgListRef: () => msgListRef ? { scrollToIndex: scrollToCombinedIndex, scrollToBottom: (s?: boolean) => msgListRef?.scrollToBottom(s) } : undefined,
    onSendMessageProp: () => props.onSendMessage, onSelectConvProp: () => props.onSelectConv,
    setSendState: (err, unreachable) => { sendError = err; sendPrimaryUnreachable = unreachable; },
    setActiveMsgIndex: (idx) => { activeMsgIndex = idx; },
    setActionNotice: (msg) => { actionNotice = msg; },
    enterSession: (cid, worker) => { viewingRetiredWorker = worker; if (cid > 0) { selectedSessionConvId = cid; perspective = 'session'; } },
    onHighlightMessage: scrollToAndHighlightMessage, tr: t,
  });

  const handleToggleWorkbench = (): void =>
    props.onToggleWorkbench ? props.onToggleWorkbench() : void (routerStore.workbenchOpen = !routerStore.workbenchOpen);
  const handleOpenWorkbenchTab = (tab: WorkbenchTab): void =>
    props.onOpenWorkbenchTab ? props.onOpenWorkbenchTab(tab) : routerStore.openWorkbenchTab(tab);
  const handleCreateGroup = (): void =>
    props.onCreateGroup ? props.onCreateGroup() : routerStore.openGroupModal('create');
  const handleOpenAccounts = (): void =>
    props.onOpenAccountSettings ? props.onOpenAccountSettings() : routerStore.openSettings('accounts');
  const handleExportTranscript = async (format: 'Markdown' | 'HTML'): Promise<void> => {
    actionNotice = await exportChatPaneTranscript({ format, effectiveConvId, convTitle: effectiveConv?.title, botName: primaryBot?.name, messages: combinedMessages, tr: t });
  };
</script>

<section bind:this={chatEl} class="bf-chat" style:--bf-kb-fallback="{kbFallbackPx}px" data-kb-height={effectiveKbPx} aria-label="对话工作区" data-testid="chat-pane">
  <ChatHeaderBar
    projId={resolvedProjId} convId={effectiveConvId} {project} conv={routeConv} {primaryBot} {recentConvs} {peerBots}
    {perspective} {selectedSessionConvId} {selectedSessionLabel} {perspectiveIndicator}
    showPerspectiveBar={activePerspectiveBot !== null} {workbenchOpen} {activeWorkbenchTab} {searchOpen} {handoffSummary} {botPaused}
    onChangePerspective={(next) => {
      perspective = next; selectedSessionConvId = null; viewingRetiredWorker = null; botViewSendConvId = null;
      botRenderLimit = bp.BOT_PERSPECTIVE_INITIAL_RENDER_WINDOW; pendingBotHydrateConvIds = []; loadingPendingBotBatch = false;
      chatStore.setPerspective(resolvedConvId, next === 'bot' ? 'bot' : 'conv');
    }}
    onSelectConv={handlers.handleSelectSession} onSelectRetiredWorker={handlers.handleSelectRetiredWorker}
    onCreateDirect={() => props.onCreateDirect?.()} onCreateDirectWithBot={handlers.handleDirectBot}
    onCreateGroup={handleCreateGroup} onToggleWorkbench={handleToggleWorkbench}
    onToggleSearch={() => { searchOpen = !searchOpen; if (!searchOpen) chatStore.clearSearch(); }}
    onOpenWorkbenchTab={handleOpenWorkbenchTab} onToggleHandoff={(v) => (actionNotice = ctrl.toggleHandoffSummaryAction(primaryBot, v))}
    onTriggerHandoff={() => void handlers.handleTriggerHandoff()}
    onLoadFullHistory={() => { actionNotice = '正在同步完整对话历史…'; void ca.loadConvHistory(effectiveConvId, { force: true }); }}
    onTogglePauseBot={async () => (actionNotice = await bp.toggleBotPauseRpc(primaryBot, !botPaused))}
    onCopyTranscript={async () => (actionNotice = await bp.copyTranscriptNotice(combinedMessages, primaryBot?.name ?? 'Bot'))}
    onExportMarkdown={() => void handleExportTranscript('Markdown')} onExportHtml={() => void handleExportTranscript('HTML')}
    onClearDraft={() => { draftsStore.clear(effectiveConvId); actionNotice = '已清空当前会话草稿。'; }}
    onDirectBot={handlers.openDirectBot}
  />
  <ChatSearchBar open={searchOpen} convId={effectiveConvId} onClose={() => { searchOpen = false; chatStore.clearSearch(); }} onJumpMessage={handlers.handleJumpSearchMessage} />
  <ChatStatusBanners
    convId={effectiveConvId} {actionNotice} {vendorNotice}
    onRestartEngine={() => void handlers.handleTriggerHandoff()}
    onDismissNotice={() => { actionNotice = null; if (vendorNotice) chatStore.vendorNoticeByConv = { ...chatStore.vendorNoticeByConv, [effectiveConvId]: null }; }}
  />
  <ChatPaneTimeline
    bind:listWrapEl bind:msgListRef convId={effectiveConvId} {listKey} {perspective} {anchorBotId} {effectiveConv} {primaryBot} {activePerspectiveBot}
    workspacePath={project?.workspacePath ?? ''} {visibleMessages} windowVisible={botWindow.visible} windowOffset={botWindow.windowOffset}
    {activeMsgIndex} {latestAssistantKey} {pendingReviewKey}
    hasMoreTop={perspective === 'bot' ? botWindow.hiddenCount > 0 || pendingBotHydrateConvIds.length > 0 || botConvs.some((c) => chatStore.hasMoreHistory(c.id)) : chatStore.hasMoreHistory(effectiveConvId)}
    loadingMoreTop={perspective === 'bot' ? loadingPendingBotBatch || botConvs.some((c) => chatStore.isLoadingOlder(c.id)) : chatStore.isLoadingOlder(effectiveConvId)}
    {hasActiveStream} {listPinned} {showScrollBottomBtn}
    onLoadMoreTop={handleLoadMoreTop} onJumpCombinedIndex={scrollToCombinedIndex}
    onVisibleIndexChange={(idx) => (activeMsgIndex = idx)}
    onPinnedChange={(p) => (listPinned = p)} onFarFromBottomChange={(far) => (showScrollBottomBtn = far)}
    onSelectSourceConv={handlers.handleSelectSession}
    onJumpQuoteMessage={(id, unloaded) => void handlers.handleJumpQuoteMessage(id, unloaded)}
    onOpenExternal={props.onOpenExternal} onOpenWorkbenchTab={handleOpenWorkbenchTab} onOpenAccountSettings={handleOpenAccounts}
  />
  <ChatApprovalDock projId={resolvedProjId} convId={effectiveConvId} botId={primaryBot?.id} onOpenWorkbenchTab={handleOpenWorkbenchTab} />
  <ChatPaneFooter
    {effectiveConvId} {composerTargetConvId} {composerTargetConv} {perspective} {primaryBot} {activePerspectiveBot}
    {activeBotSendTargets} {isDissolved} {activeRetiredWorker} {execDeviceOffline} {offlineQueuedMsgs}
    {sendError} {sendPrimaryUnreachable} {listWrapEl}
    onClearSendError={() => { sendError = null; sendPrimaryUnreachable = false; }}
    onClearRetiredWorker={() => (viewingRetiredWorker = null)}
    onSelectBotViewSendConv={(cid) => (botViewSendConvId = cid)}
    onVendorChange={handlers.handleVendorSelectionChange} onSend={handlers.handleComposerSend}
    onOpenAccountSettings={handleOpenAccounts} onJumpToMessage={(id) => void handlers.handleJumpQuoteMessage(id, false)}
  />
</section>
