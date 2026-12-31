<script lang="ts">
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { chatStore, type ConversationItem } from '../../bindings/chat.svelte';
  import type { WorkbenchTab } from '../../bindings/router.svelte';
  import type { BotItem } from '../../bindings/workspace.svelte';
  import { openExternalSafeUrl } from '../../app/app_actions';
  import { UiIcon } from '../common';
  import * as bp from './bot_perspective';
  import * as ctrl from './chat_pane_controller';
  import type { ChatTimelineMsg } from './chat_timeline_merge';
  import ChatMessageRail from './ChatMessageRail.svelte';
  import HandoffDivider from './HandoffDivider.svelte';
  import { resolvePrevSemanticMsgId } from './message_quote_helpers';
  import MessageBubble from './MessageBubble.svelte';
  import TurnTraceRow from './TurnTraceRow.svelte';
  import type { ReadingAnchorSnapshot } from '../../bindings/reading_anchor';
  import VirtualMessageList from './VirtualMessageList.svelte';

  export interface ChatPaneTimelineHandle {
    scrollToIndex: (i: number) => void;
    scrollToBottom: (s?: boolean) => void;
    captureCurrentAnchor?: () => ReadingAnchorSnapshot | null;
  }

  interface Props {
    convId: number;
    listKey: string;
    perspective: bp.ChatPerspective;
    anchorBotId: number | null;
    effectiveConv: ConversationItem | null;
    primaryBot: BotItem | null;
    activePerspectiveBot: BotItem | null;
    workspacePath: string;
    visibleMessages: readonly ChatTimelineMsg[];
    windowVisible: readonly ChatTimelineMsg[];
    windowOffset: number;
    activeMsgIndex: number;
    latestAssistantKey: string;
    pendingReviewKey: string;
    hasMoreTop: boolean;
    loadingMoreTop: boolean;
    hasActiveStream: boolean;
    listPinned: boolean;
    showScrollBottomBtn: boolean;
    listWrapEl?: HTMLDivElement;
    msgListRef?: ChatPaneTimelineHandle;
    onLoadMoreTop: () => Promise<number>;
    onJumpCombinedIndex: (idx: number) => void;
    onVisibleIndexChange: (visIdx: number) => void;
    onPinnedChange: (pinned: boolean) => void;
    onFarFromBottomChange: (far: boolean) => void;
    onSelectSourceConv: (cid: number) => void;
    onJumpQuoteMessage: (id: number, unloaded?: boolean) => void;
    onOpenExternal?: (url: string) => void;
    onOpenWorkbenchTab: (tab: WorkbenchTab) => void;
    onOpenAccountSettings: () => void;
  }

  let {
    convId,
    listKey,
    perspective,
    anchorBotId,
    effectiveConv,
    primaryBot,
    activePerspectiveBot,
    workspacePath,
    visibleMessages,
    windowVisible,
    windowOffset,
    activeMsgIndex,
    latestAssistantKey,
    pendingReviewKey,
    hasMoreTop,
    loadingMoreTop,
    hasActiveStream,
    listPinned,
    showScrollBottomBtn,
    listWrapEl = $bindable(),
    msgListRef = $bindable(),
    onLoadMoreTop,
    onJumpCombinedIndex,
    onVisibleIndexChange,
    onPinnedChange,
    onFarFromBottomChange,
    onSelectSourceConv,
    onJumpQuoteMessage,
    onOpenExternal,
    onOpenWorkbenchTab,
    onOpenAccountSettings,
  }: Props = $props();
</script>

<div class="bf-list" bind:this={listWrapEl}>
  <ChatMessageRail
    items={visibleMessages}
    activeIndex={activeMsgIndex}
    botName={primaryBot?.name ?? 'Bot'}
    onJump={onJumpCombinedIndex}
  />
  <VirtualMessageList
    bind:this={msgListRef}
    {convId}
    {listKey}
    items={windowVisible}
    {hasMoreTop}
    {loadingMoreTop}
    {onLoadMoreTop}
    onVisibleIndexChange={(visIdx) => onVisibleIndexChange(visIdx + windowOffset)}
    {onPinnedChange}
    {onFarFromBottomChange}
  >
    {#snippet renderItem(msg, index)}
      {#if ctrl.isHandoffTimelineMsg(msg)}
        <HandoffDivider {msg} />
      {:else if ctrl.isTurnTraceTimelineMsg(msg)}
        <TurnTraceRow
          {msg}
          {workspacePath}
          onOpenExternal={onOpenExternal ?? openExternalSafeUrl}
        />
      {:else}
        {@const srcConv = perspective === 'bot' ? chatStore.getConversation(msg.convId) : undefined}
        {@const rowAlignRight = bp.shouldAlignMessageRight(msg, {
          perspective,
          perspectiveBotId: anchorBotId,
          conv: perspective === 'bot' ? srcConv : effectiveConv,
        })}
        {@const badge = srcConv
          ? bp.resolveBotPerspectiveBadge({
              srcConv,
              anchorBot: activePerspectiveBot,
              alignRight: rowAlignRight,
              isEn: isEn(),
            })
          : undefined}
        <MessageBubble
          {msg}
          fallbackBotId={primaryBot?.id}
          prevMsgId={resolvePrevSemanticMsgId(visibleMessages, index + windowOffset)}
          pendingReview={pendingReviewKey !== '' && msg.key === pendingReviewKey}
          alignRight={rowAlignRight}
          sourceConvTitle={badge?.label}
          sourceConvCrossProj={badge?.crossProjectName}
          {...({ isLatestAssistantInConv: msg.key === latestAssistantKey } as Record<string, unknown>)}
          {onSelectSourceConv}
          onJumpToMessage={onJumpQuoteMessage}
          onOpenExternal={onOpenExternal ?? openExternalSafeUrl}
          {onOpenWorkbenchTab}
          {onOpenAccountSettings}
        />
      {/if}
    {/snippet}
  </VirtualMessageList>
  {#if showScrollBottomBtn && !listPinned && visibleMessages.length > 0}
    <button
      type="button"
      class="bf-scroll-bottom-btn"
      aria-label={t('回到底部')}
      data-testid="chat-scroll-bottom-btn"
      onclick={() => msgListRef?.scrollToBottom(true)}
    >
      <UiIcon name="arrow-down" size={16} />
      {#if hasActiveStream}<span class="bf-scroll-dot" data-testid="chat-scroll-pulse"></span>{/if}
    </button>
  {/if}
</div>
