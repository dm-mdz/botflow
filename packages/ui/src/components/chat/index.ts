/**
 * Shared chat UI components barrel (ChatPane, VirtualMessageList, MessageBubble, ComposerBar, etc.).
 * Owns cross-platform chat rendering and interaction surfaces without direct RPC calls (BF-ARCH-19).
 * Dependency boundary: @botflow/core, ../../bindings/**, ../../lib/**, ../common/** only.
 */
export { default as ChatApprovalDock } from './ChatApprovalDock.svelte';
export { default as ChatFileCard } from './ChatFileCard.svelte';
export { default as ChatConvSwitcher } from './ChatConvSwitcher.svelte';
export { default as ChatHeaderBar } from './ChatHeaderBar.svelte';
export { default as ChatMessageRail } from './ChatMessageRail.svelte';
export { default as ChatOfflinePendingBar } from './ChatOfflinePendingBar.svelte';
export { default as ChatPane } from './ChatPane.svelte';
export { default as ChatPaneFooter } from './ChatPaneFooter.svelte';
export { default as ChatPaneTimeline } from './ChatPaneTimeline.svelte';
export { default as ChatSearchBar } from './ChatSearchBar.svelte';
export { default as ChatStatusBanners } from './ChatStatusBanners.svelte';
export { default as ComposerActionCluster } from './ComposerActionCluster.svelte';
export { default as ComposerAddContextPopover } from './ComposerAddContextPopover.svelte';
export { default as ComposerAttachmentsBar } from './ComposerAttachmentsBar.svelte';
export { default as ComposerBar } from './ComposerBar.svelte';
export { default as ComposerErrorBanner } from './ComposerErrorBanner.svelte';
export { default as ComposerExecDeviceSection } from './ComposerExecDeviceSection.svelte';
export { default as ComposerMentionMenu } from './ComposerMentionMenu.svelte';
export { default as ComposerModelPopover } from './ComposerModelPopover.svelte';
export { default as ComposerModelTrigger } from './ComposerModelTrigger.svelte';
export { default as ComposerPermPopover } from './ComposerPermPopover.svelte';
export { default as ComposerQuoteBar } from './ComposerQuoteBar.svelte';
export { default as ComposerSlashMenu } from './ComposerSlashMenu.svelte';
export { default as ComposerStopButton } from './ComposerStopButton.svelte';
export { default as ComposerTelemetryPill } from './ComposerTelemetryPill.svelte';
export { default as ComposerTierFooter } from './ComposerTierFooter.svelte';
export { default as ComposerVoiceButton } from './ComposerVoiceButton.svelte';
export { default as GroupMembersPopover } from './GroupMembersPopover.svelte';
export { default as HandoffDivider } from './HandoffDivider.svelte';
export { default as InteractionHost } from './InteractionHost.svelte';
export { default as MessageBubble } from './MessageBubble.svelte';
export { default as MessageTimelineBlocks } from './MessageTimelineBlocks.svelte';
export { default as RetiredWorkerBanner } from './RetiredWorkerBanner.svelte';
export { default as SelectionQuotePill } from './SelectionQuotePill.svelte';
export { default as TurnProcessPanel } from './TurnProcessPanel.svelte';
export { default as TurnTraceRow } from './TurnTraceRow.svelte';
export { default as VirtualMessageList } from './VirtualMessageList.svelte';
export { default as StructuredQuestionCard } from './cards/StructuredQuestionCard.svelte';
export { sendConvMessage, loadConvHistory, buildCombinedConvMessages, extractSlashPrefix } from './chat_actions';
export { extractMentionQuery, replaceMentionQuery } from './composer_focus';
export { appendPrefixToDraftText, filterMentionCandidates, replaceTrailingSlashCommand, resolveMentionMenuKeyDown } from './composer_input_helpers';
export { BOT_PERSPECTIVE_INITIAL_RENDER_WINDOW, BOT_PERSPECTIVE_RENDER_WINDOW_STEP, buildBotPerspectiveMessages, buildUnifiedBotTimeline, fetchBotTimelinePage, formatConvDisplayName, listBotConvs, listSwitcherConvs, openOrCreatePeerBotConv, pickOldestLoadMoreConvIds, resolveDirectBotForConv, resolvePerspectiveSendTarget, sliceBotPerspectiveRenderWindow, type ChatPerspective } from './bot_perspective';
export { executeBotPerspectiveLoadMoreTop, launchBotPerspectiveHydration } from './bot_perspective_hydrator';
export { isHideableOrdinarySystemNotice } from './system_notice_parser';
export { filterTimelineBlocksForPerspective, type ChatPerspectiveFilter } from './message_bubble_model';
export { attachKeyboardAvoidance, scheduleKeyboardSettleRepin } from './chat_pane_keyboard';
export { buildConvTimeline, continueConvMessage, toTimelineMsg, type ChatTimelineMsg } from './chat_timeline_merge';
export { isDmPermSendError, isHandoffTimelineMsg, isTurnTraceTimelineMsg, recoverDmPermSendError, resolveDirectHumanBotConvId, resolveHumanSendConvId, scheduleBoundedSelfHealResume } from './chat_pane_controller';
export { normalizeRawToolSteps } from './turn_process_model';
export {
  createVoiceWaveMeter,
  IDLE_BARS,
  type VoiceVisualPhase,
  type VoiceVisualState,
  type VoiceWaveBars5,
  type VoiceWaveMeterController,
} from './voice_wave_meter';
export {
  createActiveVoiceSession,
  flushOrderedVoiceSession,
  type ActiveVoiceSession,
} from './composer_voice_session';
export {
  attachVoiceBackgroundStop,
  createTransientVoiceHintTimer,
  formatDeviceFallbackMessage,
  formatVoiceEmptyAudioHint,
  mapVoiceError,
  mapVoiceWarnCode,
  VoiceSessionController,
  type TransientHintTimer,
  type VoiceSessionCallbacks,
  type VoiceSessionStartOptions,
} from './voice_session_controller';
export {
  DOWNWARD_INTENT_MIN_DELTA_PX,
  PROGRAMMATIC_SCROLL_TOLERANCE_PX,
  SCROLL_BTN_THRESHOLD_PX,
  UNPIN_GRACE_MS,
  isFarFromBottom,
  resolveUserScrollTransition,
  shouldPinOnKeyboardGrow,
} from './virtual_list_helper';
export {
  readingAnchorStore,
  captureReadingAnchorSnapshot,
  findAnchorIndexInItems,
  resolveRestoredAnchorOffsetPx,
  type ReadingAnchorMode,
  type ReadingAnchorSnapshot,
} from './reading_anchor_dom';
export * from './attachment_uploader';
export * from './composer_attachments';
export {
  isImageAttachmentView,
  isImageFileOrMime,
  isVideoAttachmentView,
  partitionBubbleAttachments,
  resolveVideoStreamUrl,
  videoPosterCacheKey,
  type ImageGridLayout,
  type ImageLightboxItem,
  type ImageLightboxRequest,
} from './composer_attachments_preview';
export {
  clampVideoAspectRatioCss,
  classifyVideoOrientation,
  clearFailedVideoPosterCache,
  clearVideoPosterCache,
  formatVideoDuration,
  getCachedVideoPoster,
  observeVideoPosterElement,
  probeVideoPoster,
  releaseVideoElement,
  seedVideoPosterCache,
  type VideoOrientation,
  type VideoPosterMeta,
} from './video_poster_cache';
export * from './composer_selection';
export * from './register_builtin_interactions';
export * from './tool_media_path';
