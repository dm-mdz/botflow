<script lang="ts">
  import type { BotItem } from '../../bindings/workspace.svelte';
  import {
    HandoffDivider,
    MessageBubble,
    TurnTraceRow,
    isHandoffTimelineMsg,
    isTurnTraceTimelineMsg,
    type ChatTimelineMsg,
    type ImageLightboxRequest,
  } from '../../components/chat';
  import type { PhoneChatPerspectiveId } from './compact_chat_perspective';

  interface Props {
    msg: ChatTimelineMsg;
    idx: number;
    convId: number;
    projId: number;
    resolvedBotId: number;
    bot?: BotItem;
    workspacePath?: string;
    perspective: PhoneChatPerspectiveId;
    onOpenPreviewUrl: (url: string, title?: string) => void;
    onOpenImageLightbox?: (img: ImageLightboxRequest) => void;
    onQuote: (msg: ChatTimelineMsg) => void;
    onRetry: (msg: ChatTimelineMsg) => void | Promise<void>;
  }

  let {
    msg, idx, convId, projId, resolvedBotId, bot, workspacePath,
    perspective, onOpenPreviewUrl, onOpenImageLightbox, onQuote, onRetry,
  }: Props = $props();

  const isHandoff = $derived(isHandoffTimelineMsg(msg));
  const isTurnTrace = $derived(isTurnTraceTimelineMsg(msg));
  const rowKeyId = $derived(msg.id > 0 ? msg.id : (msg.key || `idx-${idx}`));
  const rowTestId = $derived(
    msg.senderRole === 'user' ? `phone-msg-user-${rowKeyId}` : `phone-msg-bot-${rowKeyId}`,
  );
  const normalizedMsg = $derived(msg.convId > 0 ? msg : { ...msg, convId });
</script>

{#if isHandoff}
  <HandoffDivider msg={normalizedMsg} />
{:else if isTurnTrace}
  <TurnTraceRow msg={normalizedMsg} compact={true} workspacePath={workspacePath ?? ''} onOpenExternal={onOpenPreviewUrl} />
{:else}
  <MessageBubble
    msg={normalizedMsg}
    compact={true}
    {projId}
    fallbackBotId={resolvedBotId || bot?.id}
    {workspacePath}
    {perspective}
    {rowTestId}
    {rowKeyId}
    onOpenExternal={onOpenPreviewUrl}
    {onOpenPreviewUrl}
    {onOpenImageLightbox}
    onReply={onQuote}
    onContinue={onRetry}
  />
{/if}
