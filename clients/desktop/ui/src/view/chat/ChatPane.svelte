<script lang="ts">
  import './chat-pane.css';
  import { tick, untrack } from 'svelte';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { chatStore } from '../../stores/chat.svelte';
  import {
    discoverProjectDissolvedConvs,
    getConvListHostGeneration,
  } from '../../stores/chat_conv_ops';
  import { draftsStore } from '../../stores/drafts.svelte';
  import { prefsStore } from '../../stores/prefs.svelte';
  import { isBotPresenceBusy, presenceStore } from '../../stores/presence.svelte';
  import { routerStore, type WorkbenchTab } from '../../stores/router.svelte';
  import { HEARTBEAT_RESUME_COOLDOWN_MS, streamStore } from '../../stores/stream.svelte';
  import {
    isInConnectingGraceWindow,
    isPresenceBusyForSelfHeal,
    tryAcquireThrottledConvWindow,
  } from '../../stores/stream_visibility';
  import { tasksStore } from '../../stores/tasks.svelte';
  import { isRetiredWorker, workspaceStore, type BotItem } from '../../stores/workspace.svelte';
  import { openExternalSafeUrl } from '../app-actions';
  import UiIcon from '../common/UiIcon.svelte';
  import * as bp from './bot-perspective';
  import {
    executeBotPerspectiveLoadMoreTop,
    launchBotPerspectiveHydration,
    selectBotPerspectiveResumeTargets,
  } from './bot-perspective-hydrator';
  import * as ca from './chat-actions';
  import * as ctrl from './chat-pane-controller';
  import type { ChatTimelineMsg } from './chat-timeline-merge';
  import ChatApprovalDock from './ChatApprovalDock.svelte';
  import ChatHeaderBar from './ChatHeaderBar.svelte';
  import ChatMessageRail from './ChatMessageRail.svelte';
  import ChatPaneFooter from './ChatPaneFooter.svelte';
  import ChatSearchBar from './ChatSearchBar.svelte';
  import ChatStatusBanners from './ChatStatusBanners.svelte';
  import HandoffDivider from './HandoffDivider.svelte';
  import { resolvePrevSemanticMsgId } from './message-quote-helpers';
  import MessageBubble from './MessageBubble.svelte';
  import { scrollToAndHighlightMessage } from './MessageQuoteCard.svelte';
  import { isHideableOrdinarySystemNotice } from './system-notice-parser';
  import TurnTraceRow from './TurnTraceRow.svelte';
  import VirtualMessageList from './VirtualMessageList.svelte';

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
  let listWrapEl: HTMLDivElement | undefined = $state();
  let msgListRef:
    | { scrollToIndex: (i: number) => void; scrollToBottom: (s?: boolean) => void }
    | undefined = $state();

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
    perspective === 'bot' && botViewSendConvId
      ? (activeBotSendTargets.find((c) => c.id === botViewSendConvId) ?? routeConv)
      : effectiveConv,
  );
  const composerTargetConvId = $derived(composerTargetConv?.id ?? effectiveConvId);
  const listKey = $derived(`${perspective}:${anchorBotId ?? 0}:${effectiveConvId}`);
  const recentConvs = $derived(
    bp.listSwitcherConvs(resolvedProjId, activePerspectiveBot?.id ?? null),
  );
  const peerBots = $derived(
    workspaceStore
      .botsByProject(resolvedProjId, false)
      .filter((b) => !activePerspectiveBot || b.id !== activePerspectiveBot.id),
  );
  const selectedSessionLabel = $derived(
    viewingRetiredWorker
      ? viewingRetiredWorker.name
      : perspective === 'session' && effectiveConv
        ? bp.formatConvDisplayName(effectiveConv, activePerspectiveBot)
        : '',
  );
  const perspectiveIndicator = $derived(
    bp.formatPerspectiveIndicator(perspective, activePerspectiveBot, selectedSessionLabel),
  );
  const combinedMessages = $derived<ChatTimelineMsg[]>(
    perspective === 'bot' && activePerspectiveBot
      ? bp.buildBotPerspectiveMessages(botConvs, activePerspectiveBot.id)
      : ca.buildCombinedConvMessages(effectiveConvId, primaryBot?.id),
  );
  const visibleMessages = $derived<ChatTimelineMsg[]>(
    prefsStore.systemNoticeDisplayMode === 'hide'
      ? combinedMessages.filter((m) => !isHideableOrdinarySystemNotice(m))
      : combinedMessages,
  );
  const botWindow = $derived(
    perspective === 'bot'
      ? bp.sliceBotPerspectiveRenderWindow(visibleMessages, botRenderLimit)
      : { visible: visibleMessages, windowOffset: 0, hiddenCount: 0 },
  );
  const hasActiveStream = $derived(
    perspective === 'bot' && activePerspectiveBot
      ? botConvs.some((c) => streamStore.getHot(c.id)?.active === true)
      : streamStore.getHot(effectiveConvId)?.active === true,
  );
  const latestAssistantKey = $derived.by(() => {
    for (let i = combinedMessages.length - 1; i >= 0; i -= 1) {
      const m = combinedMessages[i]!;
      if (m.senderRole !== 'assistant') continue;
      if (ctrl.isTurnTraceTimelineMsg(m) || ctrl.isHandoffTimelineMsg(m)) continue;
      return m.key;
    }
    return '';
  });
  const pendingReviewIdx = $derived(ctrl.findPendingReviewIndex(visibleMessages));
  const pendingReviewKey = $derived(
    pendingReviewIdx >= 0 ? (visibleMessages[pendingReviewIdx]?.key ?? '') : '',
  );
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

  // BF-638 P0-7 + BF-666 M4 + BF-667 F1 + BF-722 + S1223-154213 Option A:
  // Cap-16 active hydration w/ wave batch commit + post-commit dissolved metadata queue (0 mount dissolved fetch).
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
          discoverProjectDissolvedConvs(
            pid,
            () => chatStore.conversations,
            (next) => { chatStore.conversations = next; },
          ),
        getPendingIds: () => untrack(() => pendingBotHydrateConvIds),
        setPendingIds: (next) => { pendingBotHydrateConvIds = next; },
      });
    }
    if (effectiveConvId > 0) void ca.loadConvHistory(effectiveConvId, { ttlMs });
  });

  // BF-630 / #23308: Visible conv set derived from actual rendered ChatPane perspective (dialog / session / bot).
  const renderedVisibleConvIds = $derived.by(() => {
    if (!isPaneVisible) return new Set<number>();
    if (perspective === 'bot' && activePerspectiveBot) {
      void botConvIdsKey;
      return new Set(untrack(() => activeBotSendTargets).map((c) => c.id));
    }
    return effectiveConvId > 0 ? new Set([effectiveConvId]) : new Set<number>();
  });

  $effect(() => { streamStore.setVisibleConvIds(renderedVisibleConvIds, true); });
  $effect(() => () => { streamStore.clearVisibleConvOverride(); });

  // BF-638 P0-7 + BF-666 M4 + BF-667 F1/F3 Effect B: Bounded <=3 single-flight 5929 probe with 5s connecting grace
  $effect(() => {
    if (!isPaneVisible) { lastEnterProbeKey = ''; return; }
    const hydrateConv = (cid: number, botBusyOrRemote: boolean, allowEnterProbe: boolean): void => {
      const localStream = untrack(() => streamStore.getHot(cid));
      const needsHydrate = Boolean(localStream?.lightweightOnly || localStream?.needsHydrate || localStream?.backgroundDeferred);
      if (!localStream?.active && localStream?.needsHydrate) {
        chatStore.clearStreamingPlaceholder(cid);
        void ca.loadConvHistory(cid, { force: true }).finally(() => streamStore.markHydrated(cid));
        return;
      }
      if (needsHydrate) {
        void streamStore.resumeActiveStreams(cid, { dedup: true }).then((updated) => {
          const latest = streamStore.getHot(cid);
          if ((updated === 0 || !latest?.active) && !isInConnectingGraceWindow(latest, botBusyOrRemote, Date.now())) {
            chatStore.clearStreamingPlaceholder(cid);
          }
          return ca.loadConvHistory(cid, { force: true }).finally(() => streamStore.markHydrated(cid));
        });
        return;
      }
      if (allowEnterProbe && botBusyOrRemote && !localStream?.active &&
        tryAcquireThrottledConvWindow(enterResumeProbeAt, cid, Date.now(), HEARTBEAT_RESUME_COOLDOWN_MS)) {
        void streamStore.resumeActiveStreams(cid, { dedup: true });
      }
    };
    if (perspective === 'bot' && activePerspectiveBot) {
      const probeKey = `bot:${activePerspectiveBot.id}:${botConvIdsKey}`;
      const allowEnterProbe = probeKey !== lastEnterProbeKey;
      lastEnterProbeKey = probeKey;
      const presence = untrack(() => presenceStore.get(activePerspectiveBot.id));
      const botBusyOrRemote = isBotPresenceBusy(presence.state) || ca.isRemoteExecutionBot(activePerspectiveBot);
      const targets = selectBotPerspectiveResumeTargets(untrack(() => activeBotSendTargets), {
        effectiveConvId, presenceActiveConvId: presence.activeConvId,
        getHotStream: (cid) => untrack(() => streamStore.getHot(cid)),
      });
      for (const cid of targets) hydrateConv(cid, botBusyOrRemote, allowEnterProbe);
      return;
    }
    if (effectiveConvId <= 0) { lastEnterProbeKey = ''; return; }
    const probeKey = `${perspective}:${effectiveConvId}:${primaryBot?.id ?? 0}`;
    const allowEnterProbe = probeKey !== lastEnterProbeKey;
    lastEnterProbeKey = probeKey;
    const botBusyOrRemote = Boolean(primaryBot && (isBotPresenceBusy(untrack(() => presenceStore.get(primaryBot.id).state)) || ca.isRemoteExecutionBot(primaryBot)));
    hydrateConv(effectiveConvId, botBusyOrRemote, allowEnterProbe);
  });

  // BF-684 FE-2: Visible busy self-heal via bounded [3s, 8s, 15s] backoff covering dialog/session/bot (0 setInterval).
  const selfHealBot = $derived(perspective === 'bot' ? activePerspectiveBot : primaryBot);
  const visibleSelfHealConvId = $derived.by(() => {
    if (!isPaneVisible || streamStore.isDocumentHidden) return 0;
    if (perspective === 'bot' && activePerspectiveBot) {
      const activeCid = presenceStore.get(activePerspectiveBot.id).activeConvId ?? 0;
      if (activeCid > 0 && renderedVisibleConvIds.has(activeCid)) return activeCid;
      return effectiveConvId > 0 ? effectiveConvId : (activeBotSendTargets[0]?.id ?? 0);
    }
    return effectiveConvId > 0 ? effectiveConvId : 0;
  });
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

  $effect(() =>
    ctrl.attachChatSearchShortcuts({
      getSearchOpen: () => searchOpen,
      onOpenSearch: () => (searchOpen = true),
      onCloseSearch: () => {
        searchOpen = false;
        chatStore.clearSearch();
      },
    }),
  );

  function scrollToCombinedIndex(fullIdx: number): void {
    const total = visibleMessages.length;
    if (total === 0) return;
    const clamped = Math.max(0, Math.min(total - 1, fullIdx));
    activeMsgIndex = clamped;
    if (perspective === 'bot' && clamped < botWindow.windowOffset) {
      botRenderLimit = Math.max(botRenderLimit, total - clamped);
      void tick().then(() => {
        msgListRef?.scrollToIndex(Math.max(0, clamped - botWindow.windowOffset));
      });
      return;
    }
    msgListRef?.scrollToIndex(Math.max(0, clamped - botWindow.windowOffset));
  }

  async function handleLoadMoreTop(): Promise<number> {
    if (perspective !== 'bot') return chatStore.loadOlderHistory(effectiveConvId, 100);
    return executeBotPerspectiveLoadMoreTop({
      hiddenCount: botWindow.hiddenCount,
      windowStep: bp.BOT_PERSPECTIVE_RENDER_WINDOW_STEP,
      pendingIds: pendingBotHydrateConvIds,
      loadingPending: loadingPendingBotBatch,
      convs: botConvs,
      ttlMs: ca.DEFAULT_HISTORY_REUSE_TTL_MS,
      hostGen: getConvListHostGeneration(),
      getHostGen: getConvListHostGeneration,
      getCombinedCount: () => combinedMessages.length,
      pickOldestConvIds: () =>
        bp.pickOldestLoadMoreConvIds(botConvs, combinedMessages, (cid) => chatStore.hasMoreHistory(cid), 2),
      loadHistoryFallback: (cid, limit, ttl) => ca.loadConvHistory(cid, { limit, ttlMs: ttl }),
      setLoadingPending: (loading) => { loadingPendingBotBatch = loading; },
      setPendingIds: (next) => { pendingBotHydrateConvIds = next; },
      expandRenderLimit: (delta) => { botRenderLimit += delta; },
    });
  }

  const handlers = ctrl.createChatPaneHandlers({
    getProjId: () => resolvedProjId,
    getEffectiveConvId: () => effectiveConvId,
    getComposerTargetConv: () => composerTargetConv,
    getPrimaryBot: () => primaryBot,
    getPerspective: () => perspective,
    getActivePerspectiveBot: () => activePerspectiveBot,
    isSendBlocked: () => isDissolved || Boolean(activeRetiredWorker),
    getCombinedMessages: () => visibleMessages,
    getMsgListRef: () =>
      msgListRef
        ? {
            scrollToIndex: (idx: number) => scrollToCombinedIndex(idx),
            scrollToBottom: (s?: boolean) => msgListRef?.scrollToBottom(s),
          }
        : undefined,
    onSendMessageProp: () => props.onSendMessage,
    onSelectConvProp: () => props.onSelectConv,
    setSendState: (err, unreachable) => { sendError = err; sendPrimaryUnreachable = unreachable; },
    setActiveMsgIndex: (idx) => { activeMsgIndex = idx; },
    setActionNotice: (msg) => { actionNotice = msg; },
    enterSession: (cid, worker) => {
      viewingRetiredWorker = worker;
      if (cid > 0) { selectedSessionConvId = cid; perspective = 'session'; }
    },
    onHighlightMessage: scrollToAndHighlightMessage,
    tr: t,
  });

  const handleToggleWorkbench = (): void =>
    props.onToggleWorkbench ? props.onToggleWorkbench() : void (routerStore.workbenchOpen = !routerStore.workbenchOpen);
  const handleOpenWorkbenchTab = (tab: WorkbenchTab): void =>
    props.onOpenWorkbenchTab ? props.onOpenWorkbenchTab(tab) : routerStore.openWorkbenchTab(tab);
  const handleCreateGroup = (): void =>
    props.onCreateGroup ? props.onCreateGroup() : routerStore.openGroupModal('create');
  const handleOpenAccounts = (): void =>
    props.onOpenAccountSettings ? props.onOpenAccountSettings() : routerStore.openSettings('accounts');

  async function handleExportTranscript(format: 'Markdown' | 'HTML'): Promise<void> {
    const title = (effectiveConv?.title || primaryBot?.name || `chat-${effectiveConvId}`).trim();
    const slug = title.replace(/[\\/:*?"<>|\s]+/g, '-').replace(/^-+|-+$/g, '').slice(0, 48) || `chat-${effectiveConvId}`;
    const isMd = format === 'Markdown';
    const content = isMd
      ? ctrl.formatTranscriptMarkdown(title, combinedMessages, primaryBot?.name ?? 'Bot')
      : ctrl.formatTranscriptHtml(title, combinedMessages, primaryBot?.name ?? 'Bot');
    actionNotice = await ctrl.exportTranscriptArtifact({
      filename: `${slug}.${isMd ? 'md' : 'html'}`,
      content,
      mimeType: isMd ? 'text/markdown;charset=utf-8' : 'text/html;charset=utf-8',
      format,
      tr: t,
    });
  }
</script>

<section class="bf-chat" aria-label="对话工作区" data-testid="chat-pane">
  <ChatHeaderBar
    projId={resolvedProjId}
    convId={effectiveConvId}
    {project}
    conv={routeConv}
    {primaryBot}
    {recentConvs}
    {peerBots}
    {perspective}
    {selectedSessionConvId}
    {selectedSessionLabel}
    {perspectiveIndicator}
    showPerspectiveBar={activePerspectiveBot !== null}
    {workbenchOpen}
    {activeWorkbenchTab}
    {searchOpen}
    {handoffSummary}
    {botPaused}
    onChangePerspective={(next) => {
      perspective = next;
      selectedSessionConvId = null;
      viewingRetiredWorker = null;
      botViewSendConvId = null;
      botRenderLimit = bp.BOT_PERSPECTIVE_INITIAL_RENDER_WINDOW;
      pendingBotHydrateConvIds = [];
      loadingPendingBotBatch = false;
      chatStore.setPerspective(resolvedConvId, next === 'bot' ? 'bot' : 'conv');
    }}
    onSelectConv={handlers.handleSelectSession}
    onSelectRetiredWorker={handlers.handleSelectRetiredWorker}
    onCreateDirect={() => props.onCreateDirect?.()}
    onCreateDirectWithBot={handlers.handleDirectBot}
    onCreateGroup={handleCreateGroup}
    onToggleWorkbench={handleToggleWorkbench}
    onToggleSearch={() => { searchOpen = !searchOpen; if (!searchOpen) chatStore.clearSearch(); }}
    onOpenWorkbenchTab={handleOpenWorkbenchTab}
    onToggleHandoff={(v) => (actionNotice = ctrl.toggleHandoffSummaryAction(primaryBot, v))}
    onTriggerHandoff={() => void handlers.handleTriggerHandoff()}
    onLoadFullHistory={() => { actionNotice = '正在同步完整对话历史…'; void ca.loadConvHistory(effectiveConvId, { force: true }); }}
    onTogglePauseBot={async () => (actionNotice = await bp.toggleBotPauseRpc(primaryBot, !botPaused))}
    onCopyTranscript={async () => (actionNotice = await bp.copyTranscriptNotice(combinedMessages, primaryBot?.name ?? 'Bot'))}
    onExportMarkdown={() => void handleExportTranscript('Markdown')}
    onExportHtml={() => void handleExportTranscript('HTML')}
    onClearDraft={() => { draftsStore.clear(effectiveConvId); actionNotice = '已清空当前会话草稿。'; }}
    onDirectBot={handlers.openDirectBot}
  />

  <ChatSearchBar
    open={searchOpen}
    convId={effectiveConvId}
    onClose={() => {
      searchOpen = false;
      chatStore.clearSearch();
    }}
    onJumpMessage={handlers.handleJumpSearchMessage}
  />

  <ChatStatusBanners
    convId={effectiveConvId}
    {actionNotice}
    {vendorNotice}
    onRestartEngine={() => void handlers.handleTriggerHandoff()}
    onDismissNotice={() => {
      actionNotice = null;
      if (vendorNotice) chatStore.vendorNoticeByConv = { ...chatStore.vendorNoticeByConv, [effectiveConvId]: null };
    }}
  />

  <div class="bf-list" bind:this={listWrapEl}>
    <ChatMessageRail
      items={visibleMessages}
      activeIndex={activeMsgIndex}
      botName={primaryBot?.name ?? 'Bot'}
      onJump={(idx) => scrollToCombinedIndex(idx)}
    />
    <VirtualMessageList
      bind:this={msgListRef}
      {listKey}
      items={botWindow.visible}
      hasMoreTop={perspective === 'bot'
        ? botWindow.hiddenCount > 0 ||
          pendingBotHydrateConvIds.length > 0 ||
          botConvs.some((c) => chatStore.hasMoreHistory(c.id))
        : chatStore.hasMoreHistory(effectiveConvId)}
      loadingMoreTop={perspective === 'bot'
        ? loadingPendingBotBatch || botConvs.some((c) => chatStore.isLoadingOlder(c.id))
        : chatStore.isLoadingOlder(effectiveConvId)}
      onLoadMoreTop={handleLoadMoreTop}
      onVisibleIndexChange={(visIdx) => (activeMsgIndex = visIdx + botWindow.windowOffset)}
      onPinnedChange={(p) => (listPinned = p)}
      onFarFromBottomChange={(far) => (showScrollBottomBtn = far)}
    >
      {#snippet renderItem(msg, index)}
        {#if ctrl.isHandoffTimelineMsg(msg)}
          <HandoffDivider {msg} />
        {:else if ctrl.isTurnTraceTimelineMsg(msg)}
          <TurnTraceRow
            {msg}
            workspacePath={project?.workspacePath ?? ''}
            onOpenExternal={props.onOpenExternal ?? openExternalSafeUrl}
          />
        {:else}
          {@const srcConv = perspective === 'bot' ? chatStore.getConversation(msg.convId) : undefined}
          {@const rowAlignRight = bp.shouldAlignMessageRight(msg, { perspective, perspectiveBotId: anchorBotId, conv: perspective === 'bot' ? srcConv : effectiveConv })}
          {@const badge = srcConv ? bp.resolveBotPerspectiveBadge({ srcConv, anchorBot: activePerspectiveBot, alignRight: rowAlignRight, isEn: isEn() }) : undefined}
          <MessageBubble
            {msg}
            fallbackBotId={primaryBot?.id}
            prevMsgId={resolvePrevSemanticMsgId(visibleMessages, index + botWindow.windowOffset)}
            pendingReview={pendingReviewKey !== '' && msg.key === pendingReviewKey}
            alignRight={rowAlignRight}
            sourceConvTitle={badge?.label}
            sourceConvCrossProj={badge?.crossProjectName}
            {...({ isLatestAssistantInConv: msg.key === latestAssistantKey } as Record<string, unknown>)}
            onSelectSourceConv={handlers.handleSelectSession}
            onJumpToMessage={(id, unloaded) => void handlers.handleJumpQuoteMessage(id, unloaded)}
            onOpenExternal={props.onOpenExternal ?? openExternalSafeUrl}
            onOpenWorkbenchTab={handleOpenWorkbenchTab}
            onOpenAccountSettings={handleOpenAccounts}
          />
        {/if}
      {/snippet}
    </VirtualMessageList>
    {#if showScrollBottomBtn && !listPinned && visibleMessages.length > 0}
      <button type="button" class="bf-scroll-bottom-btn" aria-label={t('回到底部')} data-testid="chat-scroll-bottom-btn" onclick={() => msgListRef?.scrollToBottom(true)}>
        <UiIcon name="arrow-down" size={16} />
        {#if hasActiveStream}<span class="bf-scroll-dot" data-testid="chat-scroll-pulse"></span>{/if}
      </button>
    {/if}
  </div>

  <ChatApprovalDock
    projId={resolvedProjId}
    convId={effectiveConvId}
    botId={primaryBot?.id}
    onOpenWorkbenchTab={handleOpenWorkbenchTab}
  />
  <ChatPaneFooter
    {effectiveConvId}
    {composerTargetConvId}
    {composerTargetConv}
    {perspective}
    {primaryBot}
    {activePerspectiveBot}
    {activeBotSendTargets}
    {isDissolved}
    {activeRetiredWorker}
    {execDeviceOffline}
    {offlineQueuedMsgs}
    {sendError}
    {sendPrimaryUnreachable}
    {listWrapEl}
    onClearSendError={() => { sendError = null; sendPrimaryUnreachable = false; }}
    onClearRetiredWorker={() => (viewingRetiredWorker = null)}
    onSelectBotViewSendConv={(cid) => (botViewSendConvId = cid)}
    onVendorChange={handlers.handleVendorSelectionChange}
    onSend={handlers.handleComposerSend}
    onOpenAccountSettings={handleOpenAccounts}
    onJumpToMessage={(id) => void handlers.handleJumpQuoteMessage(id, false)}
  />
</section>
