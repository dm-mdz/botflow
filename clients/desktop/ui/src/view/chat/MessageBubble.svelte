<script lang="ts">
  import './message-bubble.css';
  import { copyTextToClipboard } from '../../lib/clipboard';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { hostBridge, isTouchTabletHost } from '../../rpc/host_bridge';
  import { chatStore, type ChatMessage } from '../../stores/chat.svelte';
  import { draftsStore } from '../../stores/drafts.svelte';
  import {
    formatCompletedRelative,
    minuteClock,
    resolveMsgCompletedAtMs,
  } from '../../stores/minute_clock.svelte';
  import { presenceStore } from '../../stores/presence.svelte';
  import { prefsStore } from '../../stores/prefs.svelte';
  import type { WorkbenchTab } from '../../stores/router.svelte';
  import { workspaceStore } from '../../stores/workspace.svelte';
  import ContextMenu from '../common/ContextMenu.svelte';
  import SafeMarkdown from '../common/SafeMarkdown.svelte';
  import type { ContextMenuItem } from '../common/context-menu-types';
  import { QUICK_REACTIONS } from '../common/quick-reactions';
  import ComposerAttachmentsBar from './ComposerAttachmentsBar.svelte';
  import MessageBubbleErrorBar from './MessageBubbleErrorBar.svelte';
  import MessageBubbleFooter from './MessageBubbleFooter.svelte';
  import MessageBubbleMeta from './MessageBubbleMeta.svelte';
  import MessageMultiQuoteCard from './MessageMultiQuoteCard.svelte';
  import { resolveMessageQuoteGroup } from './message-quote-helpers';
  import MessageQuoteCard, { formatQuoteSnippet, parseLegacyQuotedContent } from './MessageQuoteCard.svelte';
  import MessageTimelineBlocks from './MessageTimelineBlocks.svelte';
  import SystemNoticeCard from './SystemNoticeCard.svelte';
  import TurnProcessPanel from './TurnProcessPanel.svelte';
  import ChatAppStreamCard from './cards/ChatAppStreamCard.svelte';
  import { getMsgReactions, toggleMsgReaction } from './chat-actions';
  import { getSelectedTextInElement, resolveMsgAppStreamCard } from './chat-app-stream-model';
  import { resolveCrossProjectSenderName } from './bot-perspective-timeline';
  import { continueConvMessage, type ChatTimelineMsg } from './chat-timeline-merge';
  import { stripAttachmentMarkerLines } from './composer-attachments';
  import { isCriticalSystemNotice, isSystemNoticeTimelineMsg } from './system-notice-parser';
  import type { ProcessMsgStatus } from './turn-process-model';

  interface Props {
    msg: ChatTimelineMsg;
    convMessages?: readonly ChatMessage[];
    fallbackBotId?: number;
    prevMsgId?: number;
    alignRight?: boolean;
    pendingReview?: boolean;
    isLatestAssistantInConv?: boolean;
    sourceConvTitle?: string;
    sourceConvCrossProj?: string;
    onSelectSourceConv?: (convId: number) => void;
    onJumpToMessage?: (msgId: number, unloaded?: boolean) => void;
    onOpenExternal?: (url: string) => void;
    onOpenWorkbenchTab?: (tab: WorkbenchTab) => void;
    onOpenAccountSettings?: () => void;
    onReply?: (msg: ChatTimelineMsg) => void;
    onContinue?: (msg: ChatTimelineMsg) => void | Promise<void>;
  }

  let {
    msg,
    convMessages,
    fallbackBotId,
    prevMsgId,
    alignRight,
    pendingReview = false,
    isLatestAssistantInConv,
    sourceConvTitle,
    sourceConvCrossProj,
    onSelectSourceConv,
    onJumpToMessage,
    onOpenExternal,
    onOpenWorkbenchTab,
    onOpenAccountSettings,
    onReply,
    onContinue,
  }: Props = $props();

  let bubbleEl: HTMLElement | undefined = $state();
  let ctxMenu = $state<{ open: boolean; x: number; y: number; selectedText: string }>({
    open: false,
    x: 0,
    y: 0,
    selectedText: '',
  });
  let continuing = $state(false);
  let continueErr = $state<string | null>(null);
  let copiedJustNow = $state(false);
  let copyTimer: ReturnType<typeof setTimeout> | null = null;
  let longPressTimer: ReturnType<typeof setTimeout> | null = null;
  let pressOrigin: { x: number; y: number } | null = null;

  const LONG_PRESS_MS = 450;

  $effect(() => {
    return () => {
      if (copyTimer) clearTimeout(copyTimer);
      if (longPressTimer) clearTimeout(longPressTimer);
    };
  });

  const isUser = $derived(msg.senderRole === 'user');
  const isSystemNotice = $derived(isSystemNoticeTimelineMsg(msg));
  const isHiddenSystemNotice = $derived(
    isSystemNotice &&
      prefsStore.systemNoticeDisplayMode === 'hide' &&
      !isCriticalSystemNotice(msg),
  );
  const isRightAligned = $derived(alignRight ?? isUser);
  const effectiveBotId = $derived(
    !isUser ? (msg.senderBotId && msg.senderBotId > 0 ? msg.senderBotId : fallbackBotId) : undefined,
  );
  const bot = $derived(effectiveBotId ? (workspaceStore.getBot(effectiveBotId) ?? null) : null);
  const senderName = $derived.by(() => {
    if (isUser) return t('我');
    if (msg.senderRole === 'system') return msg.senderName || t('系统');
    return resolveCrossProjectSenderName(
      effectiveBotId,
      chatStore.getConversation(msg.convId),
      msg.senderName,
    );
  });

  const NON_CONTINUABLE_ABORT_REASONS = new Set(['user_stop', 'preempt_human', 'superseded']);

  const abortReason = $derived((msg.abortReason ?? '').trim().toLowerCase());
  const isBotBusy = $derived.by(() => {
    if (!effectiveBotId) return false;
    const st = presenceStore.get(effectiveBotId).state;
    return (
      st === 'QUEUED' ||
      st === 'STARTING' ||
      st === 'STREAMING' ||
      st === 'CANCELLING' ||
      st === 'THINKING' ||
      st === 'TOOL_CALLING' ||
      st === 'WAITING_USER'
    );
  });
  const resolvedIsLatestAssistant = $derived.by(() => {
    if (isLatestAssistantInConv !== undefined) return isLatestAssistantInConv;
    if (isUser) return false;
    const convMsgs = convMessages ?? chatStore.getMessages(msg.convId);
    if (convMsgs.length === 0) return true;
    for (let i = convMsgs.length - 1; i >= 0; i -= 1) {
      const m = convMsgs[i]!;
      if (m.senderRole !== 'assistant') continue;
      if (m.msgKind === 'turn_trace' || m.isTurnTrace === true) continue;
      if (m.msgKind === 'session_handoff' || m.cardMeta?.kind === 'handoff') continue;
      const mUid = (m as typeof m & { msgUid?: string }).msgUid;
      if (msg.msgUid && mUid) return mUid === msg.msgUid;
      if (m.id > 0 && msg.id > 0) return m.id === msg.id;
      return Boolean(msg.clientMsgId && m.clientMsgId === msg.clientMsgId);
    }
    return true;
  });
  const stopChipLabel = $derived(
    abortReason === 'user_stop' || (msg.cancelled === true && !abortReason)
      ? (isEn() ? 'Stopped' : '已停止')
      : abortReason === 'preempt_human' || abortReason === 'superseded'
        ? (isEn() ? 'Switched to new request' : '已切换新请求')
        : '',
  );
  const canContinue = $derived(
    !isUser &&
      !msg.streaming &&
      !msg.cancelled &&
      resolvedIsLatestAssistant &&
      !isBotBusy &&
      !NON_CONTINUABLE_ABORT_REASONS.has(abortReason) &&
      (msg.aborted === true || msg.status === 'FAILED'),
  );
  const needsAuthAction = $derived(
    Boolean(
      msg.errorCode === 'AUTH_REQUIRED' ||
        msg.errorCode === 'CLI_NOT_FOUND' ||
        (msg.errorMessage && /auth|login|登录|鉴权|未找到|缺失/i.test(msg.errorMessage)),
    ),
  );
  const processStatus = $derived<ProcessMsgStatus>(
    msg.streaming
      ? 'streaming'
      : msg.errorMessage
        ? 'error'
        : msg.aborted || msg.cancelled || msg.status === 'FAILED'
          ? 'aborted'
          : 'done',
  );
  const reactions = $derived(getMsgReactions(msg.id));
  const reactionEntries = $derived(Object.entries(reactions).filter(([, count]) => count > 0));
  const attachments = $derived(msg.attachments ?? []);
  const appStreamCard = $derived(
    resolveMsgAppStreamCard(msg, { httpBase: hostBridge.apiBaseUrl }),
  );
  const strippedUserText = $derived(
    isUser ? stripAttachmentMarkerLines(msg.content, attachments.length > 0) : msg.content,
  );
  const legacyParsed = $derived(
    isUser ? parseLegacyQuotedContent(strippedUserText) : { quote: null, body: strippedUserText },
  );
  const displayText = $derived(isUser ? legacyParsed.body : msg.content);
  const EMPTY_CONV_MSGS: readonly ChatMessage[] = [];
  const needsQuoteLookup = $derived(
    Boolean((msg.replyToMsgId && msg.replyToMsgId > 0) || (msg.fedMsgIds && msg.fedMsgIds.length > 0)),
  );
  const quoteSourceMsgs = $derived(
    needsQuoteLookup ? (convMessages ?? chatStore.getMessages(msg.convId)) : EMPTY_CONV_MSGS,
  );
  const quoteGroup = $derived(
    resolveMessageQuoteGroup(
      msg,
      quoteSourceMsgs,
      prevMsgId,
      isUser ? legacyParsed.quote : null,
    ),
  );
  const timeLabel = $derived.by(() => {
    const d = new Date(msg.createdAtMs || Date.now());
    const hh = String(d.getHours()).padStart(2, '0');
    const mm = String(d.getMinutes()).padStart(2, '0');
    return `${d.getMonth() + 1}/${d.getDate()} ${hh}:${mm}`;
  });
  const completedAtMs = $derived(
    !isUser &&
      msg.senderRole === 'assistant' &&
      !msg.streaming &&
      !msg.aborted &&
      !msg.cancelled &&
      !msg.errorMessage &&
      msg.status !== 'FAILED'
      ? resolveMsgCompletedAtMs(msg)
      : 0,
  );
  const completedRelLabel = $derived(
    completedAtMs > 0
      ? formatCompletedRelative(completedAtMs, minuteClock.nowMs, { pendingReview })
      : '',
  );
  const hasRenderableTimelineBlocks = $derived.by(() => {
    if (isUser || !msg.blocks || msg.blocks.length === 0) return false;
    return msg.blocks.some(
      (b) =>
        b.kind === 'tool' ||
        (b.kind === 'thinking' && (b.text ?? '').trim().length > 0) ||
        (b.kind === 'text' && (b.text ?? '').length > 0),
    );
  });
  const effectiveProjId = $derived(
    chatStore.getConversation(msg.convId)?.projId || bot?.projId || workspaceStore.activeProject?.id || 0,
  );
  const projectWorkspacePath = $derived.by(() => {
    return (
      (effectiveProjId > 0 ? workspaceStore.getProject(effectiveProjId)?.workspacePath : undefined) ||
      workspaceStore.activeProject?.workspacePath ||
      ''
    );
  });

  async function handleContinue(): Promise<void> {
    if (continuing || !effectiveBotId) return;
    continuing = true;
    continueErr = null;
    try {
      if (onContinue) await onContinue(msg);
      else {
        const botUid = (bot as { botUid?: string } | null)?.botUid;
        await continueConvMessage(msg.convId, effectiveBotId, {
          ...(botUid ? { botUid } : {}),
          ...(msg.turnUid ? { targetTurnUid: msg.turnUid } : {}),
        });
      }
    } catch (err) {
      const rawMsg = err instanceof Error ? err.message : '';
      continueErr = rawMsg && !/DM_BUSY|DM_|BF_/i.test(rawMsg) ? rawMsg : '继续生成失败';
    } finally {
      continuing = false;
    }
  }

  function buildReplySnippet(): string {
    const fallbackStatus = msg.cancelled
      ? t('已取消')
      : msg.aborted || msg.status === 'FAILED'
        ? t('已中断')
        : '';
    for (const raw of [msg.content, msg.errorMessage, msg.thinking, fallbackStatus]) {
      const snippet = formatQuoteSnippet(raw ?? '', 96);
      if (snippet) return snippet;
    }
    return '';
  }

  function handleReply(): void {
    const snippet = buildReplySnippet();
    draftsStore.setReplyTo(msg.convId, {
      msgId: msg.id || -1,
      sender: senderName,
      snippet,
    });
    onReply?.(msg);
    if (typeof document !== 'undefined') {
      document.querySelector<HTMLTextAreaElement>('[data-testid="composer-textarea"]')?.focus();
    }
  }

  const menuItems = $derived<ContextMenuItem[]>([
    { id: 'reply', label: '回复（引用）', onClick: handleReply },
    {
      id: 'copy-content',
      label: '复制',
      ...(ctxMenu.selectedText ? { hint: '选中内容' } : {}),
      onClick: () => {
        const toCopy =
          ctxMenu.selectedText || getSelectedTextInElement(bubbleEl) || msg.content || msg.errorMessage || '';
        void copyTextToClipboard(toCopy);
      },
    },
    {
      id: 'copy-req-id',
      label: '复制请求 ID',
      disabled: !msg.turnId,
      ...(!msg.turnId ? { hint: '无请求 ID' } : {}),
      onClick: () => {
        if (msg.turnId) void copyTextToClipboard(String(msg.turnId));
      },
    },
  ]);

  async function handleQuickCopy(): Promise<void> {
    const toCopy = msg.content || msg.errorMessage || '';
    const ok = await copyTextToClipboard(toCopy);
    if (!ok) {
      copiedJustNow = false;
      return;
    }
    copiedJustNow = true;
    if (copyTimer) clearTimeout(copyTimer);
    copyTimer = setTimeout(() => {
      copiedJustNow = false;
      copyTimer = null;
    }, 1500);
  }

  function clearLongPress(): void {
    if (longPressTimer) {
      clearTimeout(longPressTimer);
      longPressTimer = null;
    }
    pressOrigin = null;
  }

  function handlePointerDown(ev: PointerEvent): void {
    if (ev.pointerType === 'touch' || ev.pointerType === 'pen' || isTouchTabletHost()) return;
    if (ev.button !== 0) return;
    const target = ev.target as HTMLElement | null;
    if (target?.closest('button, a, input, textarea, select')) return;
    clearLongPress();
    pressOrigin = { x: ev.clientX, y: ev.clientY };
    const x = ev.clientX;
    const y = ev.clientY;
    longPressTimer = setTimeout(() => {
      longPressTimer = null;
      ctxMenu = {
        open: true,
        x,
        y,
        selectedText: getSelectedTextInElement(bubbleEl),
      };
    }, LONG_PRESS_MS);
  }

  function handlePointerMove(ev: PointerEvent): void {
    if (!pressOrigin || !longPressTimer) return;
    if (Math.hypot(ev.clientX - pressOrigin.x, ev.clientY - pressOrigin.y) > 8) {
      clearLongPress();
    }
  }

  function openBubbleMenu(ev: MouseEvent): void {
    ev.preventDefault();
    ctxMenu = {
      open: true,
      x: ev.clientX,
      y: ev.clientY,
      selectedText: getSelectedTextInElement(bubbleEl),
    };
  }
</script>

{#if !isHiddenSystemNotice}
<article
  bind:this={bubbleEl}
  class="bf-bubble-row"
  class:is-user={isRightAligned}
  data-align={isRightAligned ? 'right' : 'left'}
  data-testid="msg-bubble-{msg.id}"
  data-msg-id={msg.id}
  data-sender-name={senderName}
  data-role={msg.senderRole}
  oncontextmenu={openBubbleMenu}
  onpointerdown={handlePointerDown}
  onpointermove={handlePointerMove}
  onpointerup={clearLongPress}
  onpointercancel={clearLongPress}
  onpointerleave={clearLongPress}
>
  {#if isSystemNotice}
    <SystemNoticeCard {msg} {timeLabel} {onOpenExternal} />
  {:else}
  <MessageBubbleMeta
    {msg}
    {isUser}
    {effectiveBotId}
    botVendor={bot?.vendor}
    {senderName}
    {timeLabel}
    {sourceConvTitle}
    {sourceConvCrossProj}
    {pendingReview}
    {completedAtMs}
    {completedRelLabel}
    {onSelectSourceConv}
  />

  <div class="bf-bubble-body" class:bf-user-pill={isUser}>
    {#if quoteGroup.kind === 'multi'}
      <MessageMultiQuoteCard
        quotes={quoteGroup.quotes}
        testId="msg-multi-quote-{msg.id}"
        {onJumpToMessage}
      />
    {:else if quoteGroup.kind === 'single'}
      <MessageQuoteCard
        quote={quoteGroup.quote}
        testId="msg-reply-ref-{msg.id}"
        onJump={onJumpToMessage ? (id) => onJumpToMessage(id, false) : undefined}
      />
    {/if}
    {#if isUser}
      {#if displayText}<p class="bf-user-text">{displayText}</p>{/if}
    {:else if hasRenderableTimelineBlocks && msg.blocks}
      <MessageTimelineBlocks
        blocks={msg.blocks}
        msgKey={msg.key}
        status={processStatus}
        phase={msg.phase ?? ''}
        phaseLabel={msg.phaseLabel ?? ''}
        startedAt={msg.startedAt}
        updatedAt={msg.createdAtMs}
        elapsedMs={msg.elapsedMs}
        streaming={Boolean(msg.streaming)}
        convId={msg.convId}
        workspacePath={projectWorkspacePath}
        {onOpenExternal}
      />
    {:else}
      <TurnProcessPanel
        status={processStatus}
        reasoning={msg.thinking ?? ''}
        toolSteps={msg.normalizedTools ?? []}
        phase={msg.phase ?? ''}
        phaseLabel={msg.phaseLabel ?? ''}
        hasContent={msg.content.trim().length > 0}
        startedAt={msg.startedAt}
        updatedAt={msg.createdAtMs}
        elapsedMs={msg.elapsedMs}
        projId={effectiveProjId || undefined}
        convId={msg.convId}
        botId={effectiveBotId}
        workspacePath={projectWorkspacePath}
      />
      {#if msg.content.trim().length > 0 || attachments.length === 0}
        <SafeMarkdown
          source={msg.content}
          cacheKey={msg.key}
          streaming={Boolean(msg.streaming)}
          projId={effectiveProjId || undefined}
          convId={msg.convId}
          botId={effectiveBotId}
          deviceId={bot?.execDeviceId}
          {onOpenExternal}
        />
      {/if}
    {/if}
    {#if appStreamCard}
      <ChatAppStreamCard card={appStreamCard} {onOpenWorkbenchTab} />
    {/if}
    {#if attachments.length > 0}
      <ComposerAttachmentsBar
        items={attachments}
        variant="bubble"
        projId={effectiveProjId || undefined}
        convId={msg.convId}
        botId={effectiveBotId}
        deviceId={bot?.execDeviceId}
        testId="msg-attachments-{msg.id}"
      />
    {/if}
    <MessageBubbleErrorBar
      msgId={msg.id}
      streaming={Boolean(msg.streaming)}
      errorMessage={msg.errorMessage}
      {canContinue}
      {stopChipLabel}
      {effectiveBotId}
      {continuing}
      {continueErr}
      {needsAuthAction}
      onContinue={() => void handleContinue()}
      {onOpenAccountSettings}
    />
  </div>
  {/if}

  <MessageBubbleFooter
    msgId={msg.id}
    {isUser}
    {isRightAligned}
    streaming={Boolean(msg.streaming)}
    {isSystemNotice}
    {effectiveBotId}
    {continuing}
    {copiedJustNow}
    {pendingReview}
    {completedAtMs}
    {completedRelLabel}
    {reactionEntries}
    onQuickCopy={handleQuickCopy}
    onReply={handleReply}
    onContinue={() => void handleContinue()}
    onToggleReaction={(key) => toggleMsgReaction(msg.id, key)}
  />
</article>

<ContextMenu
  open={ctxMenu.open}
  x={ctxMenu.x}
  y={ctxMenu.y}
  quickReactions={QUICK_REACTIONS}
  items={menuItems}
  overlayId="msg-bubble-ctx"
  onSelectReaction={(reactionId) => toggleMsgReaction(msg.id, reactionId)}
  onClose={() => (ctxMenu = { ...ctxMenu, open: false, selectedText: '' })}
/>
{/if}
