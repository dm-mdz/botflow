<script lang="ts">
  import './message_bubble.css';
  import { copyTextToClipboard } from '../../lib/clipboard';
  import { t } from '../../lib/i18n/index.svelte';
  import { hostBridge, isTouchTabletHost } from '../../app/host_platform_adapter';
  import { chatStore, type ChatMessage } from '../../bindings/chat.svelte';
  import { draftsStore } from '../../bindings/drafts.svelte';
  import {
    formatCompletedRelative,
    minuteClock,
    resolveMsgCompletedAtMs,
  } from '../../bindings/minute_clock.svelte';
  import { presenceStore } from '../../bindings/presence.svelte';
  import { prefsStore } from '../../bindings/prefs.svelte';
  import type { WorkbenchTab } from '../../bindings/router.svelte';
  import { workspaceStore } from '../../bindings/workspace.svelte';
  import { ContextMenu, QUICK_REACTIONS, SafeMarkdown, toCoreImageOriginalUrl, type ContextMenuItem } from '../common';
  import { resolveCrossProjectSenderName } from './bot_perspective';
  import { getMsgReactions, toggleMsgReaction } from './chat_actions';
  import { getSelectedTextInElement, resolveMsgAppStreamCard } from './chat_app_stream_model';
  import { continueConvMessage, type ChatTimelineMsg } from './chat_timeline_merge';
  import { stripAttachmentMarkerLines } from './composer_attachments';
  import {
    buildBubbleImageLightboxItem, isImageAttachmentView, openUnifiedMediaLightbox, resolveCoreAssetUrl,
    type ImageLightboxItem, type ImageLightboxRequest,
  } from './composer_attachments_preview';
  import MessageBubbleBody from './MessageBubbleBody.svelte';
  import MessageBubbleFooter from './MessageBubbleFooter.svelte';
  import MessageBubbleMeta from './MessageBubbleMeta.svelte';
  import {
    buildMessageReplySnippet,
    canContinueAssistantMsg,
    formatBubbleTimestamp,
    hasRenderableMessageBlocks,
    isPresenceBusyForContinue,
    needsAuthErrorAction,
    resolveIsLatestAssistantMsg,
    resolveMessageProcessStatus,
    resolveStopChipLabel,
    type ChatPerspectiveFilter,
  } from './message_bubble_model';
  import { resolveMessageQuoteGroup } from './message_quote_helpers';
  import { formatQuoteSnippet, parseLegacyQuotedContent } from './MessageQuoteCard.svelte';
  import SubbotReplyPill from './SubbotReplyPill.svelte';
  import { parseSubbotReplyMsg } from './subbot_reply_parser';
  import SystemNoticeCard from './SystemNoticeCard.svelte';
  import { isCriticalSystemNotice, isSystemNoticeTimelineMsg } from './system_notice_parser';

  interface Props {
    msg: ChatTimelineMsg;
    compact?: boolean;
    projId?: number;
    workspacePath?: string;
    perspective?: ChatPerspectiveFilter;
    rowTestId?: string;
    rowKeyId?: number | string;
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
    onOpenPreviewUrl?: (url: string, title?: string) => void;
    onOpenImageLightbox?: (img: ImageLightboxRequest) => void;
    onOpenWorkbenchTab?: (tab: WorkbenchTab) => void;
    onOpenAccountSettings?: () => void;
    onReply?: (msg: ChatTimelineMsg) => void;
    onContinue?: (msg: ChatTimelineMsg) => void | Promise<void>;
  }

  let {
    msg, compact = false, projId, workspacePath, perspective = 'dialog', rowTestId, rowKeyId,
    convMessages, fallbackBotId, prevMsgId, alignRight,
    pendingReview = false, isLatestAssistantInConv, sourceConvTitle, sourceConvCrossProj,
    onSelectSourceConv, onJumpToMessage, onOpenExternal, onOpenPreviewUrl, onOpenImageLightbox,
    onOpenWorkbenchTab, onOpenAccountSettings, onReply, onContinue,
  }: Props = $props();

  let bubbleEl: HTMLElement | undefined = $state();
  let ctxMenu = $state<{ open: boolean; x: number; y: number; selectedText: string }>({
    open: false, x: 0, y: 0, selectedText: '',
  });
  let continuing = $state(false);
  let continueErr = $state<string | null>(null);
  let copiedJustNow = $state(false);
  let copyTimer: ReturnType<typeof setTimeout> | null = null;
  let longPressTimer: ReturnType<typeof setTimeout> | null = null;
  let pressOrigin: { x: number; y: number } | null = null;

  const LONG_PRESS_MS = 450;
  const EMPTY_CONV_MSGS: readonly ChatMessage[] = [];

  $effect(() => () => {
    if (copyTimer) clearTimeout(copyTimer);
    if (longPressTimer) clearTimeout(longPressTimer);
  });

  const isUser = $derived(msg.senderRole === 'user');
  const subbotReply = $derived(!isUser ? parseSubbotReplyMsg(msg) : null);
  const isSystemNotice = $derived(!subbotReply && isSystemNoticeTimelineMsg(msg));
  const isHiddenSystemNotice = $derived(
    isSystemNotice && prefsStore.systemNoticeDisplayMode === 'hide' && !isCriticalSystemNotice(msg),
  );
  const isRightAligned = $derived(alignRight ?? isUser);
  const effectiveBotId = $derived(
    !isUser ? (msg.senderBotId && msg.senderBotId > 0 ? msg.senderBotId : fallbackBotId) : undefined,
  );
  const bot = $derived(effectiveBotId ? (workspaceStore.getBotOrRetired(effectiveBotId) ?? null) : null);
  const senderName = $derived.by(() => {
    if (isUser) return t('我');
    if (msg.senderRole === 'system') return msg.senderName || t('系统');
    return resolveCrossProjectSenderName(effectiveBotId, chatStore.getConversation(msg.convId), msg.senderName);
  });
  const isBotBusy = $derived(
    effectiveBotId ? isPresenceBusyForContinue(presenceStore.get(effectiveBotId).state) : false,
  );
  const resolvedIsLatestAssistant = $derived.by(() => {
    if (isLatestAssistantInConv !== undefined) return isLatestAssistantInConv;
    if (isUser || msg.streaming || msg.cancelled || (!msg.aborted && msg.status !== 'FAILED')) {
      return false;
    }
    return resolveIsLatestAssistantMsg(msg, convMessages ?? chatStore.getMessages(msg.convId));
  });
  const stopChipLabel = $derived(resolveStopChipLabel(msg));
  const canContinue = $derived(
    canContinueAssistantMsg({ msg, isUser, isLatestAssistant: resolvedIsLatestAssistant, isBotBusy }),
  );
  const needsAuthAction = $derived(needsAuthErrorAction(msg));
  const processStatus = $derived(resolveMessageProcessStatus(msg));
  const reactionEntries = $derived(Object.entries(getMsgReactions(msg.id)).filter(([, count]) => count > 0));
  const attachments = $derived(msg.attachments ?? []);
  const appStreamCard = $derived(resolveMsgAppStreamCard(msg, { httpBase: hostBridge.apiBaseUrl }));
  const strippedUserText = $derived(isUser ? stripAttachmentMarkerLines(msg.content, attachments.length > 0) : msg.content);
  const legacyParsed = $derived(isUser ? parseLegacyQuotedContent(strippedUserText) : { quote: null, body: strippedUserText });
  const displayText = $derived(isUser ? legacyParsed.body : msg.content);
  const needsQuoteLookup = $derived(
    Boolean((msg.replyToMsgId && msg.replyToMsgId > 0) || (msg.fedMsgIds && msg.fedMsgIds.length > 0)),
  );
  const quoteSourceMsgs = $derived(
    needsQuoteLookup ? (convMessages ?? chatStore.getMessages(msg.convId)) : EMPTY_CONV_MSGS,
  );
  const quoteGroup = $derived(
    resolveMessageQuoteGroup(msg, quoteSourceMsgs, prevMsgId, isUser ? legacyParsed.quote : null),
  );
  const timeLabel = $derived(formatBubbleTimestamp(msg.createdAtMs));
  const completedAtMs = $derived(
    !isUser && msg.senderRole === 'assistant' && !msg.streaming && !msg.aborted && !msg.cancelled && !msg.errorMessage && msg.status !== 'FAILED'
      ? resolveMsgCompletedAtMs(msg)
      : 0,
  );
  const completedRelLabel = $derived(
    completedAtMs > 0 ? formatCompletedRelative(completedAtMs, minuteClock.nowMs, { pendingReview }) : '',
  );
  const hasRenderableTimelineBlocks = $derived(hasRenderableMessageBlocks(msg, isUser));
  const effectiveProjId = $derived(
    projId || chatStore.getConversation(msg.convId)?.projId || bot?.projId || workspaceStore.activeProject?.id || 0,
  );
  const projectWorkspacePath = $derived(
    workspacePath ||
      (effectiveProjId > 0 ? workspaceStore.getProject(effectiveProjId)?.workspacePath : undefined) ||
      workspaceStore.activeProject?.workspacePath ||
      '',
  );

  async function handleContinue(): Promise<void> {
    if (continuing || !effectiveBotId) return;
    continuing = true;
    continueErr = null;
    try {
      if (onContinue) await onContinue(msg);
      else {
        const convUid = chatStore.getConversation(msg.convId)?.convUid;
        const botUid = (bot as { botUid?: string } | null)?.botUid;
        const res = await continueConvMessage(msg.convId, effectiveBotId, {
          ...(convUid ? { convUid } : {}),
          ...(botUid ? { botUid } : {}),
          ...(msg.turnUid ? { targetTurnUid: msg.turnUid } : {}),
        });
        if (res.outcome === 'busy') {
          continueErr = res.feedback ?? t('Bot 当前仍在处理中，已同步最新状态，请稍后再试');
        }
      }
    } catch (err) {
      const rawMsg = err instanceof Error ? err.message : '';
      continueErr = rawMsg && !/DM_BUSY|DM_|BF_/i.test(rawMsg) ? rawMsg : t('继续生成失败');
    } finally {
      continuing = false;
    }
  }

  function handleReply(): void {
    draftsStore.setReplyTo(msg.convId, {
      msgId: msg.id || -1,
      sender: senderName,
      snippet: buildMessageReplySnippet(msg, formatQuoteSnippet),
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
        const toCopy = ctxMenu.selectedText || getSelectedTextInElement(bubbleEl) || msg.content || msg.errorMessage || '';
        void copyTextToClipboard(toCopy);
      },
    },
    {
      id: 'copy-req-id',
      label: '复制请求 ID',
      disabled: !msg.turnId,
      ...(!msg.turnId ? { hint: '无请求 ID' } : {}),
      onClick: () => { if (msg.turnId) void copyTextToClipboard(String(msg.turnId)); },
    },
  ]);

  async function handleQuickCopy(): Promise<void> {
    const ok = await copyTextToClipboard(msg.content || msg.errorMessage || '');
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
    const x = ev.clientX, y = ev.clientY;
    longPressTimer = setTimeout(() => {
      longPressTimer = null;
      ctxMenu = { open: true, x, y, selectedText: getSelectedTextInElement(bubbleEl) };
    }, LONG_PRESS_MS);
  }

  function handlePointerMove(ev: PointerEvent): void {
    if (!pressOrigin || !longPressTimer) return;
    if (Math.hypot(ev.clientX - pressOrigin.x, ev.clientY - pressOrigin.y) > 8) clearLongPress();
  }

  function openBubbleMenu(ev: MouseEvent): void {
    ev.preventDefault();
    ctxMenu = { open: true, x: ev.clientX, y: ev.clientY, selectedText: getSelectedTextInElement(bubbleEl) };
  }

  function handleOpenInlineImage(clicked: { src: string; name: string }): void {
    const norm = (raw?: string): string => {
      const resolved = resolveCoreAssetUrl(raw) ?? (raw ?? '').trim();
      return resolved ? toCoreImageOriginalUrl(resolved) : '';
    };
    const clickedOrig = norm(clicked.src);
    const seen = new Set<string>();
    const items: ImageLightboxItem[] = [];
    const pushItem = (item: ImageLightboxItem): void => {
      const key = norm(item.src) || norm(item.fallbackSrc) || item.path || '';
      if (!key || seen.has(key)) return;
      seen.add(key);
      items.push(item);
    };
    for (const imgEl of bubbleEl?.querySelectorAll<HTMLImageElement>('.bf-markdown img[src], img.bf-md-img[src]') ?? []) {
      const rawSrc = (imgEl.getAttribute('src') ?? '').trim();
      const orig = norm(rawSrc);
      if (!orig) continue;
      const localPath = (imgEl.getAttribute('data-bf-local-img') ?? '').trim();
      const name = (imgEl.getAttribute('alt') ?? '').trim() || localPath.split(/[\\/]/).pop() || orig.split('?')[0]?.split('/').pop() || 'image';
      pushItem({ path: localPath || orig, src: orig, ...(rawSrc && rawSrc !== orig ? { fallbackSrc: resolveCoreAssetUrl(rawSrc) ?? rawSrc } : {}), name });
    }
    const emptyMap = new Map<string, string>();
    const scope = { effectiveProjId, convId: msg.convId, botId: effectiveBotId, deviceId: bot?.execDeviceId, effectiveWorkdir: projectWorkspacePath || null };
    for (const att of attachments) {
      if (isImageAttachmentView(att)) pushItem(buildBubbleImageLightboxItem(att, scope, emptyMap, async () => null));
    }
    let idx = items.findIndex((it) => norm(it.src) === clickedOrig || norm(it.fallbackSrc) === clickedOrig);
    if (idx < 0 && clickedOrig) {
      items.unshift({ path: clickedOrig, src: clickedOrig, name: clicked.name || 'image' });
      idx = 0;
    }
    const primary = items[Math.max(0, idx)] ?? { path: clickedOrig, src: clickedOrig, name: clicked.name || 'image' };
    openUnifiedMediaLightbox({ ...primary, ...(items.length > 1 ? { items, initialIndex: Math.max(0, idx) } : {}) }, onOpenImageLightbox);
  }
</script>

{#if !isHiddenSystemNotice}
  <article
    bind:this={bubbleEl}
    class="bf-bubble-row"
    class:is-user={isRightAligned}
    class:is-compact={compact}
    data-align={isRightAligned ? 'right' : 'left'}
    data-testid={rowTestId ?? `msg-bubble-${msg.id}`}
    data-msg-id={msg.id}
    data-sender-name={senderName}
    data-role={msg.senderRole}
    data-streaming={msg.streaming ? 'true' : undefined}
    oncontextmenu={openBubbleMenu}
    onpointerdown={handlePointerDown}
    onpointermove={handlePointerMove}
    onpointerup={clearLongPress}
    onpointercancel={clearLongPress}
    onpointerleave={clearLongPress}
  >
    {#if subbotReply}
      <SubbotReplyPill
        {msg}
        parsed={subbotReply}
        {timeLabel}
        projId={effectiveProjId}
        {onOpenExternal}
        {onOpenPreviewUrl}
        onOpenImage={handleOpenInlineImage}
      />
    {:else if isSystemNotice}
      <SystemNoticeCard {msg} {timeLabel} {onOpenExternal} />
    {:else}
      <MessageBubbleMeta
        {msg} {isUser} {effectiveBotId} botVendor={bot?.vendor} {senderName} {timeLabel}
        {sourceConvTitle} {sourceConvCrossProj} {pendingReview} {completedAtMs} {completedRelLabel}
        {onSelectSourceConv}
      />
      <MessageBubbleBody
        {msg} {compact} {perspective} {isUser} {displayText} {quoteGroup} {hasRenderableTimelineBlocks} {processStatus}
        {effectiveProjId} {effectiveBotId} execDeviceId={bot?.execDeviceId} {projectWorkspacePath}
        {appStreamCard} {attachments} {canContinue} {stopChipLabel} {continuing} {continueErr}
        {needsAuthAction} {onJumpToMessage} {onOpenExternal} {onOpenPreviewUrl} {onOpenImageLightbox}
        {onOpenWorkbenchTab} {onOpenAccountSettings}
        onContinue={() => void handleContinue()}
      >
        {#snippet markdownBody()}
          <SafeMarkdown
            source={msg.content}
            cacheKey={msg.key}
            streaming={Boolean(msg.streaming)}
            projId={effectiveProjId || undefined}
            convId={msg.convId}
            botId={effectiveBotId}
            deviceId={bot?.execDeviceId}
            {onOpenExternal}
            {onOpenPreviewUrl}
            onOpenImage={handleOpenInlineImage}
          />
        {/snippet}
      </MessageBubbleBody>
    {/if}
    {#if !subbotReply}
      <MessageBubbleFooter
        msgId={msg.id} {compact} {rowKeyId} {isUser} {isRightAligned} streaming={Boolean(msg.streaming)} {isSystemNotice}
        {effectiveBotId} {continuing} {copiedJustNow} {pendingReview} {completedAtMs} {completedRelLabel}
        {reactionEntries} onQuickCopy={handleQuickCopy} onReply={handleReply}
        onContinue={() => void handleContinue()}
        onToggleReaction={(key) => toggleMsgReaction(msg.id, key)}
      />
    {/if}
  </article>
  <ContextMenu
    open={ctxMenu.open} x={ctxMenu.x} y={ctxMenu.y} quickReactions={QUICK_REACTIONS}
    items={menuItems} overlayId="msg-bubble-ctx"
    onSelectReaction={(reactionId) => toggleMsgReaction(msg.id, reactionId)}
    onClose={() => (ctxMenu = { ...ctxMenu, open: false, selectedText: '' })}
  />
{/if}
