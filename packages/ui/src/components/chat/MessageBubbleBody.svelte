<script lang="ts">
  import type { Snippet } from 'svelte';
  import type { WorkbenchTab } from '../../bindings/router.svelte';
  import ChatAppStreamCard from './cards/ChatAppStreamCard.svelte';
  import type { resolveMsgAppStreamCard } from './chat_app_stream_model';
  import type { ChatTimelineMsg } from './chat_timeline_merge';
  import type { MsgAttachmentView } from './composer_attachments';
  import type { ImageLightboxRequest } from './composer_attachments_preview';
  import ComposerAttachmentsBar from './ComposerAttachmentsBar.svelte';
  import MessageBubbleErrorBar from './MessageBubbleErrorBar.svelte';
  import MessageMultiQuoteCard from './MessageMultiQuoteCard.svelte';
  import MessageQuoteCard from './MessageQuoteCard.svelte';
  import {
    filterTimelineBlocksForPerspective,
    type ChatPerspectiveFilter,
  } from './message_bubble_model';
  import type { resolveMessageQuoteGroup } from './message_quote_helpers';
  import MessageTimelineBlocks from './MessageTimelineBlocks.svelte';
  import TurnProcessPanel from './TurnProcessPanel.svelte';
  import { normalizeRawToolSteps, type ProcessMsgStatus } from './turn_process_model';

  interface Props {
    msg: ChatTimelineMsg;
    compact?: boolean;
    perspective?: ChatPerspectiveFilter;
    isUser: boolean;
    displayText: string;
    quoteGroup: ReturnType<typeof resolveMessageQuoteGroup>;
    hasRenderableTimelineBlocks: boolean;
    processStatus: ProcessMsgStatus;
    effectiveProjId: number;
    effectiveBotId?: number;
    execDeviceId?: string;
    projectWorkspacePath: string;
    appStreamCard: ReturnType<typeof resolveMsgAppStreamCard>;
    attachments: readonly MsgAttachmentView[];
    canContinue: boolean;
    stopChipLabel: string;
    continuing: boolean;
    continueErr: string | null;
    needsAuthAction: boolean;
    onJumpToMessage?: (msgId: number, unloaded?: boolean) => void;
    onOpenExternal?: (url: string) => void;
    onOpenPreviewUrl?: (url: string, title?: string) => void;
    onOpenImageLightbox?: (img: ImageLightboxRequest) => void;
    onOpenWorkbenchTab?: (tab: WorkbenchTab) => void;
    onOpenAccountSettings?: () => void;
    onContinue: () => void;
    markdownBody?: Snippet;
  }

  let {
    msg,
    compact = false,
    perspective = 'dialog',
    isUser,
    displayText,
    quoteGroup,
    hasRenderableTimelineBlocks,
    processStatus,
    effectiveProjId,
    effectiveBotId,
    execDeviceId,
    projectWorkspacePath,
    appStreamCard,
    attachments,
    canContinue,
    stopChipLabel,
    continuing,
    continueErr,
    needsAuthAction,
    onJumpToMessage,
    onOpenExternal,
    onOpenPreviewUrl,
    onOpenImageLightbox,
    onOpenWorkbenchTab,
    onOpenAccountSettings,
    onContinue,
    markdownBody,
  }: Props = $props();
  const hasUserPillContent = $derived(
    Boolean(displayText.trim() || quoteGroup.kind !== 'none' || appStreamCard),
  );
  const filteredBlocks = $derived(
    hasRenderableTimelineBlocks && msg.blocks
      ? filterTimelineBlocksForPerspective(msg.blocks, perspective)
      : [],
  );
  const effectiveToolSteps = $derived(
    msg.normalizedTools ?? normalizeRawToolSteps(msg.toolSteps ?? []),
  );
</script>

{#if isUser}
  <div class="bf-user-bubble-stack" data-testid="msg-user-stack-{msg.id}">
    {#if hasUserPillContent}
      <div class="bf-bubble-body bf-user-pill">
        {#if quoteGroup.kind === 'multi'}
          <MessageMultiQuoteCard quotes={quoteGroup.quotes} testId="msg-multi-quote-{msg.id}" {onJumpToMessage} />
        {:else if quoteGroup.kind === 'single'}
          <MessageQuoteCard quote={quoteGroup.quote} testId="msg-reply-ref-{msg.id}" onJump={onJumpToMessage ? (id) => onJumpToMessage(id, false) : undefined} />
        {/if}
        {#if displayText}<p class="bf-user-text">{displayText}</p>{/if}
        {#if appStreamCard}<ChatAppStreamCard card={appStreamCard} {onOpenWorkbenchTab} />{/if}
      </div>
    {/if}
    {#if attachments.length > 0}
      <div class="bf-msg-attachments bf-user-attachments" class:ph-msg-attachments={compact} class:is-user={compact} data-testid="msg-user-attachments-{msg.id}">
        <ComposerAttachmentsBar
          items={attachments}
          variant="bubble"
          projId={effectiveProjId || undefined}
          convId={msg.convId}
          botId={effectiveBotId}
          deviceId={execDeviceId}
          projectWorkdir={projectWorkspacePath || null}
          testId="msg-attachments-{msg.id}"
          {onOpenImageLightbox}
          onOpenNonImageUrl={onOpenPreviewUrl}
        />
      </div>
    {/if}
    <MessageBubbleErrorBar
      msgId={msg.id} streaming={Boolean(msg.streaming)} errorMessage={msg.errorMessage}
      {canContinue} {stopChipLabel} {effectiveBotId} {continuing} {continueErr}
      {needsAuthAction} {onContinue} {onOpenAccountSettings}
    />
  </div>
{:else}
  <div class="bf-bubble-body">
    {#if quoteGroup.kind === 'multi'}
      <MessageMultiQuoteCard quotes={quoteGroup.quotes} testId="msg-multi-quote-{msg.id}" {onJumpToMessage} />
    {:else if quoteGroup.kind === 'single'}
      <MessageQuoteCard quote={quoteGroup.quote} testId="msg-reply-ref-{msg.id}" onJump={onJumpToMessage ? (id) => onJumpToMessage(id, false) : undefined} />
    {/if}
    {#if hasRenderableTimelineBlocks && msg.blocks}
      {#if filteredBlocks.length > 0}
        <MessageTimelineBlocks
          blocks={filteredBlocks} msgKey={perspective === 'dialog' || perspective === 'bot' ? msg.key : `${perspective}-${msg.key}`} status={processStatus}
          phase={msg.phase ?? ''} phaseLabel={msg.phaseLabel ?? ''}
          startedAt={msg.startedAt} updatedAt={msg.createdAtMs} elapsedMs={msg.elapsedMs}
          streaming={Boolean(msg.streaming)} projId={effectiveProjId || undefined}
          convId={msg.convId} botId={effectiveBotId} deviceId={execDeviceId}
          workspacePath={projectWorkspacePath} {onOpenExternal} {onOpenPreviewUrl}
        />
      {:else if perspective !== 'chat_only' && Boolean(msg.streaming)}
        <TurnProcessPanel
          msgKey={msg.key} status={processStatus} reasoning={msg.thinking ?? ''} toolSteps={effectiveToolSteps}
          phase={msg.phase ?? ''} phaseLabel={msg.phaseLabel ?? ''}
          hasContent={false} startedAt={msg.startedAt}
          updatedAt={msg.createdAtMs} elapsedMs={msg.elapsedMs} projId={effectiveProjId || undefined}
          convId={msg.convId} botId={effectiveBotId} workspacePath={projectWorkspacePath}
        />
      {/if}
    {:else}
      {#if perspective !== 'chat_only'}
        <TurnProcessPanel
          msgKey={msg.key} status={processStatus} reasoning={msg.thinking ?? ''} toolSteps={effectiveToolSteps}
          phase={msg.phase ?? ''} phaseLabel={msg.phaseLabel ?? ''}
          hasContent={perspective !== 'process_tools' && msg.content.trim().length > 0} startedAt={msg.startedAt}
          updatedAt={msg.createdAtMs} elapsedMs={msg.elapsedMs} projId={effectiveProjId || undefined}
          convId={msg.convId} botId={effectiveBotId} workspacePath={projectWorkspacePath}
        />
      {/if}
      {#if perspective !== 'process_tools' && (msg.content.trim().length > 0 || attachments.length === 0) && markdownBody}
        {@render markdownBody()}
      {/if}
    {/if}
    {#if appStreamCard}<ChatAppStreamCard card={appStreamCard} {onOpenWorkbenchTab} />{/if}
    {#if attachments.length > 0}
      <div class="bf-msg-attachments" class:ph-msg-attachments={compact}>
        <ComposerAttachmentsBar
          items={attachments} variant="bubble" projId={effectiveProjId || undefined}
          convId={msg.convId} botId={effectiveBotId} deviceId={execDeviceId}
          projectWorkdir={projectWorkspacePath || null}
          testId="msg-attachments-{msg.id}"
          {onOpenImageLightbox}
          onOpenNonImageUrl={onOpenPreviewUrl}
        />
      </div>
    {/if}
    <MessageBubbleErrorBar
      msgId={msg.id} streaming={Boolean(msg.streaming)} errorMessage={msg.errorMessage}
      {canContinue} {stopChipLabel} {effectiveBotId} {continuing} {continueErr}
      {needsAuthAction} {onContinue} {onOpenAccountSettings}
    />
  </div>
{/if}

<style>
  .bf-user-bubble-stack {
    display: flex;
    flex-direction: column;
    align-items: flex-end;
    gap: 6px;
    width: 100%;
    max-width: 100%;
    min-width: 0;
  }
  .bf-user-attachments {
    display: flex;
    flex-direction: column;
    align-items: flex-end;
    max-width: min(74%, 640px);
    min-width: 0;
  }
</style>
