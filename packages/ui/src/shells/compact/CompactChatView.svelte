<script lang="ts">
  import './compact_chat.css';
  import './compact_markdown.css';
  import { tick, untrack } from 'svelte';
  import { t } from '../../lib/i18n/index.svelte';
  import { resolveModelFamilyBrand } from '../../lib/model_brand';
  import { hostBridge } from '../../app/host_platform_adapter';
  import { formatRpcError } from '../../bindings/actions/chat_rpc_actions';
  import type { MediaPickUploadReceipt, MobileBridgeResult } from '../../bindings/actions/mobile_bridge_actions';
  import { catalogStore } from '../../bindings/catalog.svelte';
  import { chatStore, discoverProjectDissolvedConvs, getConvListHostGeneration, isNonOfflineDirectInterruptOrSteer } from '../../bindings/chat.svelte';
  import { clusterStore } from '../../bindings/cluster.svelte';
  import { draftsStore } from '../../bindings/drafts.svelte';
  import { mediaPreviewStore } from '../../bindings/media_preview.svelte';
  import { prefsStore } from '../../bindings/prefs.svelte';
  import { presenceStore } from '../../bindings/presence.svelte';
  import { ensurePushStreamHealthyOnChatEnter } from '../../bindings/reconnect_reconcile';
  import { routerStore } from '../../bindings/router.svelte';
  import { secondClock } from '../../bindings/second_clock.svelte';
  import { streamStore } from '../../bindings/stream.svelte';
  import { isRetiredWorker, workspaceStore, type BotItem } from '../../bindings/workspace.svelte';
  import {
    BOT_PERSPECTIVE_INITIAL_RENDER_WINDOW, BOT_PERSPECTIVE_RENDER_WINDOW_STEP, InteractionHost, RetiredWorkerBanner, SelectionQuotePill, VirtualMessageList,
    addComposerItemsToDraft, attachKeyboardAvoidance, buildBotPerspectiveMessages, buildCombinedConvMessages, buildComposerAttachments, continueConvMessage,
    executeBotPerspectiveLoadMoreTop, formatConvDisplayName, isComposerBotBusyOtherConv, isComposerConvStreaming, isHideableOrdinarySystemNotice,
    launchBotPerspectiveHydration, listBotConvs, listSwitcherConvs, loadConvHistory, openOrCreatePeerBotConv, pickOldestLoadMoreConvIds,
    readingAnchorStore, recoverDmPermSendError, resolveComposerDeliveryMode, resolveDirectBotForConv, resolveDirectHumanBotConvId,
    resolveHumanSendConvId, resolvePerspectiveSendTarget, scheduleBoundedSelfHealResume, scheduleKeyboardSettleRepin, sendConvMessage,
    shouldPinOnKeyboardGrow, sliceBotPerspectiveRenderWindow, type ChatPerspective, type ChatTimelineMsg, type ReadingAnchorSnapshot,
  } from '../../components/chat';
  import { UiIcon } from '../../components/common';
  import CompactChatComposer from './CompactChatComposer.svelte';
  import CompactChatHeader from './CompactChatHeader.svelte';
  import CompactMessageRow from './CompactMessageRow.svelte';
  import { openCompactMediaLightbox, runCompactNativeMediaPick } from './compact_chat_lightbox_ops';
  import { formatPhoneModelChip, hasActiveTimelineStreaming, hasAnyStreamingMessage, resolvePhonePermLabelKey, type PhoneChatPerspectiveId } from './compact_chat_perspective';

  interface Props {
    convId: number; projId: number; botId?: number; onBack: () => void; onOpenBotSpace: (botId: number, projId: number) => void;
    onOpenPreviewUrl: (url: string, title?: string) => void; onOpenVoiceSheet?: () => void; onOpenVoiceSettings?: () => void; onCaretChange?: (start: number, end: number) => void;
  }
  let { convId, projId, botId = 0, onBack, onOpenBotSpace, onOpenPreviewUrl, onOpenVoiceSheet, onOpenVoiceSettings, onCaretChange }: Props = $props();

  let localDraftFallback = $state(''), sendError = $state<string | null>(null), sending = $state(false), stopping = $state(false), retrying = $state(false);
  let perspective = $state<ChatPerspective>('dialog'), anchorBotId = $state<number | null>(null), selectedSessionConvId = $state<number | null>(null);
  let viewingRetiredWorker = $state<BotItem | null>(null), botRenderLimit = $state(BOT_PERSPECTIVE_INITIAL_RENDER_WINDOW);
  let pendingBotHydrateConvIds = $state<number[]>([]), loadingPendingBotBatch = $state(false);
  let rootEl: HTMLDivElement | undefined = $state(), listHostEl: HTMLDivElement | undefined = $state();
  let closeHeaderPopSeq = $state(0), closeComposerPopSeq = $state(0), lastConvKey = '', prevSelfHealBusyKey = '', streamTouchStartY: number | null = null;
  let kbFallbackPx = $state(0), effectiveKbPx = $state(0), listPinned = $state(true), showScrollBottomBtn = $state(false);
  let msgListRef: { scrollToIndex: (i: number) => void; scrollToBottom: (s?: boolean) => void; captureCurrentAnchor?: () => ReadingAnchorSnapshot | null } | undefined = $state();

  const routeConv = $derived(chatStore.getConversation(convId) ?? null);
  const explicitPropBot = $derived(botId > 0 ? (workspaceStore.getBotOrRetired(botId) ?? null) : null);
  const resolvedDirectBot = $derived(explicitPropBot ?? resolveDirectBotForConv(routeConv, projId, routerStore.selectedBotId) ?? (!routeConv?.isGroup ? (workspaceStore.getBotOrRetired(routeConv?.memberBotIds[0] ?? routerStore.selectedBotId) ?? null) : null));
  const activePerspectiveBot = $derived(anchorBotId ? (workspaceStore.getBotOrRetired(anchorBotId) ?? null) : null);
  const effectiveConvId = $derived(perspective === 'session' && selectedSessionConvId ? selectedSessionConvId : convId);
  const effectiveConv = $derived(chatStore.getConversation(effectiveConvId) ?? routeConv);
  const bot = $derived(activePerspectiveBot ?? resolvedDirectBot ?? undefined);
  const resolvedBotId = $derived(bot?.id ?? (botId > 0 ? botId : (effectiveConv?.memberBotIds[0] ?? 0)));
  const retiredWorker = $derived((viewingRetiredWorker && !workspaceStore.getBot(viewingRetiredWorker.id) ? viewingRetiredWorker : null) ?? (bot && isRetiredWorker(bot) ? bot : null));
  const sendBlocked = $derived(Boolean(retiredWorker) || effectiveConv?.dissolved === true);
  const project = $derived(workspaceStore.getProject(projId));
  const activeDraft = $derived(effectiveConvId > 0 ? draftsStore.get(effectiveConvId) : null);
  const draftText = $derived(activeDraft ? activeDraft.text : localDraftFallback);
  const draftAttachments = $derived(activeDraft?.attachments ?? []);
  const draftReplyTo = $derived(activeDraft?.replyTo ?? null);
  const messages = $derived(chatStore.getMessages(effectiveConvId));
  const botConvs = $derived(activePerspectiveBot ? listBotConvs(projId, activePerspectiveBot.id) : []);
  const activeBotSendTargets = $derived(botConvs.filter((c) => !c.dissolved));
  const activeBotConvIdsKey = $derived(activeBotSendTargets.map((c) => c.id).join(','));
  const recentConvs = $derived(listSwitcherConvs(projId, activePerspectiveBot?.id ?? null));
  const peerBots = $derived(workspaceStore.botsByProject(projId, false).filter((b) => !activePerspectiveBot || b.id !== activePerspectiveBot.id));
  const selectedSessionLabel = $derived(viewingRetiredWorker ? viewingRetiredWorker.name : perspective === 'session' && effectiveConv ? formatConvDisplayName(effectiveConv, activePerspectiveBot) : '');
  const combinedMessages = $derived<ChatTimelineMsg[]>(perspective === 'bot' && activePerspectiveBot ? buildBotPerspectiveMessages(botConvs, activePerspectiveBot.id) : buildCombinedConvMessages(effectiveConvId, resolvedBotId || undefined));
  const policyMessages = $derived<ChatTimelineMsg[]>(prefsStore.systemNoticeDisplayMode === 'hide' ? combinedMessages.filter((m) => !isHideableOrdinarySystemNotice(m)) : combinedMessages);
  const botWindow = $derived(perspective === 'bot' ? sliceBotPerspectiveRenderWindow(policyMessages, botRenderLimit) : { visible: policyMessages, windowOffset: 0, hiddenCount: 0 });
  const timelineItems = $derived<ChatTimelineMsg[]>(botWindow.visible);
  const streamState = $derived(streamStore.get(effectiveConvId));
  const queuedMessages = $derived((chatStore.queuedByConv[effectiveConvId] ?? []).filter((m) => !isNonOfflineDirectInterruptOrSteer(m)));
  const telemetry = $derived(streamStore.telemetryByConv[effectiveConvId]);
  const presenceEntry = $derived(resolvedBotId > 0 ? presenceStore.get(resolvedBotId) : null);
  const activeBotStreamConvId = $derived(resolvedBotId > 0 ? streamStore.getActiveConvIdForBot(resolvedBotId) : 0);
  const isStreamingConv = $derived(Boolean(hasAnyStreamingMessage(messages) || isComposerConvStreaming({ convId: effectiveConvId, streamState, presenceEntry, activeBotStreamConvId })));
  const isBotBusyOtherConv = $derived(!isStreamingConv && isComposerBotBusyOtherConv(presenceEntry, effectiveConvId, activeBotStreamConvId));
  const isStreaming = $derived(isStreamingConv || isBotBusyOtherConv);
  const hasLiveTimelineActivity = $derived(isStreamingConv || Boolean(streamState?.active) || hasActiveTimelineStreaming(timelineItems));
  const supportsSteer = $derived(catalogStore.supportsSteer(bot?.vendor ?? 'agy', bot?.execDeviceId || undefined));
  const activeVendorMeta = $derived(catalogStore.buildLiveVendorCatalogForDevice(bot?.execDeviceId || undefined).find((v) => v.id === (bot?.vendor ?? 'agy')) ?? null);
  const modelChipLabel = $derived(formatPhoneModelChip(bot, activeVendorMeta));
  const modelBrand = $derived(resolveModelFamilyBrand(bot?.model || activeVendorMeta?.defaultModel, modelChipLabel, bot?.vendor ?? 'agy'));
  const permLabel = $derived(t(resolvePhonePermLabelKey(bot?.permMode)));

  $effect(() => {
    const cur = routeConv, directBotId = resolvedDirectBot?.id ?? 0;
    const key = `${convId}|${cur?.isGroup ? 'g' : 'd'}|${cur?.memberBotIds.join(',') ?? ''}|${directBotId}`;
    if (key === lastConvKey) return;
    lastConvKey = key;
    untrack(() => {
      const nextAnchor = cur?.isGroup ? null : directBotId > 0 ? directBotId : null;
      anchorBotId = nextAnchor;
      selectedSessionConvId = null;
      viewingRetiredWorker = null;
      botRenderLimit = BOT_PERSPECTIVE_INITIAL_RENDER_WINDOW;
      pendingBotHydrateConvIds = [];
      loadingPendingBotBatch = false;
      const saved = chatStore.getPerspective(convId);
      perspective = nextAnchor ? (saved === 'bot' ? 'bot' : 'dialog') : 'dialog';
    });
  });
  $effect(() => {
    streamStore.setVisibleConvIds(new Set((perspective === 'bot' && activePerspectiveBot ? activeBotSendTargets.map((c) => c.id) : [effectiveConvId]).filter((id) => id > 0)), true);
  });
  $effect(() => {
    const cid = effectiveConvId;
    const busyKey = cid > 0 && resolvedBotId > 0 && presenceStore.isBusy(resolvedBotId) && !streamStore.isDocumentHidden ? `${cid}:${resolvedBotId}` : '';
    const becameBusy = Boolean(busyKey && busyKey !== prevSelfHealBusyKey);
    prevSelfHealBusyKey = busyKey;
    if (!busyKey || streamState?.active === true) return;
    if (becameBusy) streamStore.requestVisibleBusySelfHealResume(cid);
    return scheduleBoundedSelfHealResume({
      isStillNeeded: () => streamStore.getHot(cid)?.active !== true && presenceStore.isBusy(resolvedBotId),
      runAttempt: () => { streamStore.requestVisibleBusySelfHealResume(cid); },
    });
  });
  $effect(() => {
    const cid = effectiveConvId, p = perspective;
    if (cid > 0) untrack(() => ensurePushStreamHealthyOnChatEnter(cid, p === 'bot' ? activeBotSendTargets.map((c) => c.id) : undefined));
  });
  $effect(() => { if (hasLiveTimelineActivity) return secondClock.subscribe(); });
  $effect(() => {
    if (perspective === 'bot' && activePerspectiveBot) {
      const bId = activePerspectiveBot.id, pId = projId;
      void activeBotConvIdsKey;
      return launchBotPerspectiveHydration({
        projId: pId, botId: bId, ttlMs: 30_000, hostGen: getConvListHostGeneration(), getHostGen: getConvListHostGeneration,
        getActiveConvs: () => untrack(() => activeBotSendTargets),
        getAllBotConvs: () => untrack(() => listBotConvs(pId, bId)),
        getCachedCount: (cid) => untrack(() => chatStore.getMessages(cid).length),
        hasActiveStream: (cid) => untrack(() => streamStore.getHot(cid)?.active === true),
        loadHistoryFallback: (cid, limit, ttl) => loadConvHistory(cid, { limit, ttlMs: ttl }),
        ensureDissolvedLoaded: (pid) => discoverProjectDissolvedConvs(pid, () => chatStore.conversations, (next) => { chatStore.conversations = next; }),
        getPendingIds: () => untrack(() => pendingBotHydrateConvIds),
        setPendingIds: (next) => { pendingBotHydrateConvIds = next; },
      });
    }
    if (effectiveConvId > 0) void loadConvHistory(effectiveConvId, { ttlMs: 30_000 });
  });
  $effect(() => {
    const el = rootEl;
    if (!el) return;
    return untrack(() => {
      let cancelSettle: (() => void) | null = null;
      const detachKb = attachKeyboardAvoidance(el, (st, grew) => {
        kbFallbackPx = st.fallbackKbPx;
        effectiveKbPx = st.effectiveKbPx;
        if (!shouldPinOnKeyboardGrow(grew, listPinned)) return;
        cancelSettle?.();
        void tick().then(() => { if (listPinned) msgListRef?.scrollToBottom(true); });
        cancelSettle = scheduleKeyboardSettleRepin(() => listPinned, () => msgListRef?.scrollToBottom(false));
      });
      return () => {
        cancelSettle?.();
        detachKb();
      };
    });
  });
  $effect(() => () => {
    const snap = msgListRef?.captureCurrentAnchor?.();
    if (snap) readingAnchorStore.save(snap);
    streamStore.clearVisibleConvOverride();
    mediaPreviewStore.closeLightbox();
  });

  function handleDraftChange(val: string): void {
    if (effectiveConvId > 0) draftsStore.setText(effectiveConvId, val);
    else localDraftFallback = val;
  }
  async function handleSend(explicitMode?: 'queue' | 'steer' | 'interrupt' | 'auto'): Promise<void> {
    const trimmed = draftText.trim();
    if ((!trimmed && draftAttachments.length === 0) || effectiveConvId <= 0 || sending || sendBlocked) return;
    sending = true;
    sendError = null;
    msgListRef?.scrollToBottom(true);
    try {
      const target = perspective === 'session' ? { convId: effectiveConvId, switched: false } : await resolveHumanSendConvId({ projId, convId: effectiveConvId, conv: effectiveConv, bot });
      const resolved = perspective === 'session' ? resolvePerspectiveSendTarget({ perspective, conv: effectiveConv, anchorBot: activePerspectiveBot, fallbackBot: bot ?? null }) : null;
      const deliveryMode = resolveComposerDeliveryMode(isStreamingConv, supportsSteer, explicitMode, isBotBusyOtherConv) ?? 'auto';
      await sendConvMessage({
        projId, convId: resolved?.convId || target.convId, text: trimmed, vendor: bot?.vendor ?? 'agy', model: bot?.model ?? '', tier: bot?.reasoningTier ?? '', deliveryMode,
        ...(resolved ? { senderType: resolved.senderType, ...(resolved.senderBotId ? { senderBotId: resolved.senderBotId } : {}), ...(resolved.senderName ? { senderName: resolved.senderName } : {}), ...(resolved.targetBotId ? { botId: resolved.targetBotId } : {}) } : resolvedBotId > 0 ? { botId: resolvedBotId } : {}),
        ...(!target.switched && draftReplyTo?.msgId && draftReplyTo.msgId > 0 ? { replyToMsgId: draftReplyTo.msgId } : {}),
      });
      localDraftFallback = '';
      draftsStore.clear(effectiveConvId);
      msgListRef?.scrollToBottom(true);
      void hostBridge.triggerHaptic?.('light')?.catch(() => undefined);
    } catch (err) {
      sendError = await recoverDmPermSendError({ projId, convId: effectiveConvId, bot, err, tr: t });
    } finally { sending = false; }
  }
  async function handleStop(): Promise<void> {
    if (effectiveConvId <= 0 || stopping) return;
    stopping = true;
    try {
      await chatStore.stopActiveTurn(effectiveConvId, resolvedBotId, bot?.botUid ?? '');
      void hostBridge.triggerHaptic?.('warning')?.catch(() => undefined);
    } catch (err) { sendError = formatRpcError(err, t('停止生成失败')); }
    finally { stopping = false; }
  }
  async function handleCompactContext(): Promise<void> {
    if (effectiveConvId <= 0 || sending) return;
    sending = true;
    sendError = null;
    try {
      const target = await resolveHumanSendConvId({ projId, convId: effectiveConvId, conv: effectiveConv, bot });
      await sendConvMessage({ projId, convId: target.convId, text: '/compact', vendor: bot?.vendor ?? 'agy', model: bot?.model ?? '', tier: bot?.reasoningTier ?? '', deliveryMode: 'auto', ...(resolvedBotId > 0 ? { botId: resolvedBotId } : {}) });
    } catch (err) { sendError = await recoverDmPermSendError({ projId, convId: effectiveConvId, bot, err, tr: t }); }
    finally { sending = false; }
  }
  const handlePickNativeMedia = (kind: 'image' | 'file' | 'audio'): Promise<MobileBridgeResult<MediaPickUploadReceipt>> =>
    runCompactNativeMediaPick({ kind, projId, convId: effectiveConvId, bot, primaryDeviceId: clusterStore.status.primaryDeviceId ?? '' });
  function handleAddFiles(files: FileList | File[], _kind: 'image' | 'file' | 'audio'): void {
    if (effectiveConvId > 0) void addComposerItemsToDraft(effectiveConvId, buildComposerAttachments(Array.from(files))).then((err) => { if (err) sendError = err; });
  }
  function handleQuoteMessage(msg: ChatTimelineMsg): void {
    if (effectiveConvId <= 0 || draftsStore.get(effectiveConvId).replyTo?.msgId === (msg.id || -1)) return;
    const snippet = (msg.content || msg.errorMessage || '').trim().slice(0, 120);
    draftsStore.setReplyTo(effectiveConvId, { msgId: msg.id || -1, sender: msg.senderName || (msg.senderRole === 'user' ? t('我') : (bot?.name ?? 'Bot')), snippet: snippet || t('引用') });
  }
  function handleSelectPerspective(next: PhoneChatPerspectiveId): void {
    perspective = next;
    selectedSessionConvId = null;
    viewingRetiredWorker = null;
    botRenderLimit = BOT_PERSPECTIVE_INITIAL_RENDER_WINDOW;
    pendingBotHydrateConvIds = [];
    loadingPendingBotBatch = false;
    chatStore.setPerspective(convId, next === 'bot' ? 'bot' : 'conv');
  }
  function handleSelectSession(targetConvId: number): void {
    if (targetConvId <= 0) return;
    if (activePerspectiveBot) {
      viewingRetiredWorker = null;
      selectedSessionConvId = targetConvId;
      perspective = 'session';
      void loadConvHistory(targetConvId, { ttlMs: 30_000 }).catch(() => undefined);
      return;
    }
    perspective = 'dialog';
    routerStore.convId = targetConvId;
    const nextBotId = chatStore.getConversation(targetConvId)?.memberBotIds[0];
    if (nextBotId) routerStore.selectedBotId = nextBotId;
    void chatStore.loadHistory(targetConvId).catch(() => undefined);
  }
  async function handleDirectBot(peerBot: BotItem): Promise<void> {
    if (activePerspectiveBot && activePerspectiveBot.id !== peerBot.id) {
      handleSelectSession(await openOrCreatePeerBotConv(projId, activePerspectiveBot, peerBot));
      return;
    }
    try {
      const nextId = await resolveDirectHumanBotConvId(projId, peerBot);
      if (nextId <= 0) return;
      perspective = 'dialog';
      selectedSessionConvId = null;
      viewingRetiredWorker = null;
      routerStore.convId = nextId;
      routerStore.selectedBotId = peerBot.id;
      void chatStore.loadHistory(nextId).catch(() => undefined);
    } catch (err) { void err; }
  }
  function handleSelectRetiredWorker(worker: BotItem): void {
    viewingRetiredWorker = worker;
    if (!worker.dmConvId || worker.dmConvId <= 0) return;
    selectedSessionConvId = worker.dmConvId;
    perspective = 'session';
    void loadConvHistory(worker.dmConvId, { force: true }).catch(() => undefined);
  }
  async function handleLoadMoreTop(): Promise<number> {
    if (perspective !== 'bot') return chatStore.loadOlderHistory(effectiveConvId, 100);
    return executeBotPerspectiveLoadMoreTop({
      hiddenCount: botWindow.hiddenCount, windowStep: BOT_PERSPECTIVE_RENDER_WINDOW_STEP,
      pendingIds: pendingBotHydrateConvIds, loadingPending: loadingPendingBotBatch, convs: botConvs,
      ttlMs: 30_000, hostGen: getConvListHostGeneration(), getHostGen: getConvListHostGeneration,
      getCombinedCount: () => combinedMessages.length,
      pickOldestConvIds: () => pickOldestLoadMoreConvIds(botConvs, combinedMessages, (cid) => chatStore.hasMoreHistory(cid), 2),
      loadHistoryFallback: (cid, limit, ttl) => loadConvHistory(cid, { limit, ttlMs: ttl }),
      setLoadingPending: (loading) => { loadingPendingBotBatch = loading; },
      setPendingIds: (next) => { pendingBotHydrateConvIds = next; },
      expandRenderLimit: (delta) => { botRenderLimit += delta; },
    });
  }
  async function handleRetryMessage(msg: ChatTimelineMsg): Promise<void> {
    if (effectiveConvId <= 0 || resolvedBotId <= 0 || retrying) return;
    retrying = true;
    sendError = null;
    const targetConvId = msg.convId || effectiveConvId;
    const convUid = (msg.convId ? chatStore.getConversation(msg.convId)?.convUid : undefined) ?? effectiveConv?.convUid;
    try {
      const res = await continueConvMessage(targetConvId, resolvedBotId, {
        ...(convUid ? { convUid } : {}), ...(bot?.botUid ? { botUid: bot.botUid } : {}), ...(msg.turnUid ? { targetTurnUid: msg.turnUid } : {}),
      });
      if (res.outcome === 'busy') sendError = res.feedback ?? t('Bot 当前仍在处理中，已同步最新状态，请稍后再试');
    } catch (err) { sendError = await recoverDmPermSendError({ projId, convId: targetConvId, bot, err, tr: t }); }
    finally { retrying = false; }
  }
  function handleStreamTouchMove(ev: TouchEvent): void {
    const y = ev.touches[0]?.clientY;
    if (streamTouchStartY === null || y === undefined || Math.abs(y - streamTouchStartY) <= 16) return;
    const ae = document.activeElement;
    if (ae instanceof HTMLInputElement || ae instanceof HTMLTextAreaElement) ae.blur();
    streamTouchStartY = null;
  }
  function handleOpenBotSpace(targetBotId: number, targetProjId: number): void {
    closeComposerPopSeq += 1;
    closeHeaderPopSeq += 1;
    onOpenBotSpace(targetBotId, targetProjId);
  }
</script>

<div bind:this={rootEl} class="ph-chat-root" style:--bf-kb-fallback="{kbFallbackPx}px" data-kb-height={effectiveKbPx} data-testid="phone-chat-view" data-perspective={perspective}>
  <CompactChatHeader
    convId={effectiveConvId} {projId} {resolvedBotId} conv={routeConv ?? undefined} {bot} anchorBot={activePerspectiveBot}
    convTitle={routeConv?.title} {isStreaming} {perspective} {selectedSessionConvId} {selectedSessionLabel}
    {recentConvs} {peerBots} {onBack} onOpenBotSpace={handleOpenBotSpace} closeSignal={closeHeaderPopSeq}
    onPopoverOpen={() => (closeComposerPopSeq += 1)} onSelectPerspective={handleSelectPerspective}
    onSelectConv={handleSelectSession} onCreateDirect={() => { if (bot) void handleDirectBot(bot); }}
    onCreateDirectWithBot={(peer) => void handleDirectBot(peer)} onCreateGroup={() => routerStore.openGroupModal('create')}
    onSelectRetiredWorker={handleSelectRetiredWorker}
  />
  <div bind:this={listHostEl} class="ph-chat-list-host" role="presentation" ontouchstart={(ev) => (streamTouchStartY = ev.touches[0]?.clientY ?? null)} ontouchmove={handleStreamTouchMove} ontouchend={() => (streamTouchStartY = null)}>
    <VirtualMessageList
      bind:this={msgListRef} convId={effectiveConvId} listKey={perspective === 'bot' ? `compact:bot:${anchorBotId ?? 0}:${effectiveConvId}` : `compact:${perspective}:${effectiveConvId}`}
      items={timelineItems} containerTestId="phone-chat-messages" containerClass="ph-chat-stream bf-phone-chat-md"
      hasMoreTop={perspective === 'bot' ? botWindow.hiddenCount > 0 || pendingBotHydrateConvIds.length > 0 || botConvs.some((c) => chatStore.hasMoreHistory(c.id)) : chatStore.hasMoreHistory(effectiveConvId)}
      loadingMoreTop={perspective === 'bot' ? loadingPendingBotBatch || botConvs.some((c) => chatStore.isLoadingOlder(c.id)) : chatStore.isLoadingOlder(effectiveConvId)}
      onLoadMoreTop={handleLoadMoreTop} onPinnedChange={(p) => (listPinned = p)} onFarFromBottomChange={(far) => (showScrollBottomBtn = far)}
    >
      {#snippet emptySnippet()}
        <div class="ph-empty" data-testid="phone-chat-empty"><UiIcon name="message" size={26} /><span>{perspective === 'dialog' ? t('发送消息开始与 {name} 对话', { name: bot?.name ?? 'Bot' }) : t('当前视角暂无匹配消息')}</span></div>
      {/snippet}
      {#snippet renderItem(msg, idx)}
        <CompactMessageRow {msg} {idx} convId={effectiveConvId} {projId} {resolvedBotId} {bot} workspacePath={project?.workspacePath} perspective={perspective === 'bot' ? 'bot' : 'dialog'} {onOpenPreviewUrl} onOpenImageLightbox={(req) => openCompactMediaLightbox(req)} onQuote={handleQuoteMessage} onRetry={handleRetryMessage} />
      {/snippet}
    </VirtualMessageList>
    <SelectionQuotePill containerEl={listHostEl} convId={effectiveConvId} disabled={sendBlocked} fallbackSender={bot?.name ?? 'Bot'} />
    {#if showScrollBottomBtn && !listPinned && timelineItems.length > 0}
      <button type="button" class="bf-scroll-bottom-btn ph-scroll-bottom-btn" aria-label={t('回到底部')} data-testid="phone-scroll-bottom-btn" onclick={() => msgListRef?.scrollToBottom(true)}>
        <UiIcon name="arrow-down" size={16} />{#if isStreaming}<span class="bf-scroll-dot" data-testid="phone-scroll-pulse"></span>{/if}
      </button>
    {/if}
  </div>
  {#if retiredWorker}<RetiredWorkerBanner worker={retiredWorker} />{/if}
  <div class="ph-interaction-dock" data-testid="phone-interaction-dock"><InteractionHost {projId} convId={effectiveConvId} botId={resolvedBotId || undefined} onOpenWorkbenchTab={() => { if (resolvedBotId > 0) handleOpenBotSpace(resolvedBotId, projId); }} /></div>
  <CompactChatComposer
    {bot} {projId} convId={effectiveConvId} attachments={draftAttachments} replyTo={draftReplyTo} sendDisabled={sendBlocked}
    {queuedMessages} {draftText} {isStreaming} {isStreamingConv} {isBotBusyOtherConv} {sending} {sendError} {modelChipLabel} {modelBrand} {permLabel}
    contextUsed={telemetry?.contextUsed ?? 0} contextSize={telemetry?.contextSize ?? 0}
    onDraftChange={handleDraftChange} onClearReplyTo={() => draftsStore.clearReplyTo(effectiveConvId)} {onCaretChange}
    onSend={() => void handleSend()} onQueue={() => void handleSend('queue')}
    onWithdrawQueued={(qm) => void chatStore.withdrawQueuedMessage(effectiveConvId, qm).catch(() => undefined)}
    onPromoteQueued={(qm) => void chatStore.promoteQueuedMessage(effectiveConvId, qm).catch(() => undefined)}
    onStop={() => void handleStop()} onCompact={() => void handleCompactContext()}
    onPickNativeMedia={handlePickNativeMedia} onAddFiles={handleAddFiles}
    onRemoveAttachment={(id) => { if (effectiveConvId > 0) draftsStore.removeAttachment(effectiveConvId, id); }}
    closeSignal={closeComposerPopSeq} onPopoverOpen={() => (closeHeaderPopSeq += 1)} {onOpenVoiceSheet} {onOpenVoiceSettings}
  />
</div>
