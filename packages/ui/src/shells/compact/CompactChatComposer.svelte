<script lang="ts">
  import { tick } from 'svelte';
  import type { VendorId } from '@botflow/core/protocol';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { resolveModelFamilyBrand, type BrandId } from '../../lib/model_brand';
  import { createCompactPasteController } from '../../app/host_platform_adapter';
  import type { BridgeNoticeBanner, MediaPickUploadReceipt, MobileBridgeResult } from '../../bindings/actions/mobile_bridge_actions';
  import { chatStore, type ChatMessage } from '../../bindings/chat.svelte';
  import { clusterStore } from '../../bindings/cluster.svelte';
  import { connStore } from '../../bindings/conn.svelte';
  import type { DraftAttachment, DraftReplyTo } from '../../bindings/drafts.svelte';
  import { voiceAsrConfigStore } from '../../bindings/voice_asr_config.svelte';
  import { workspaceStore, type BotItem } from '../../bindings/workspace.svelte';
  import {
    buildLiveVendorCatalog, ComposerAttachmentsBar, ComposerMentionMenu, ComposerModelPopover,
    ComposerPermPopover, ComposerSlashMenu, ComposerTelemetryPill, ComposerVoiceButton,
    createComposerVoiceFeedbackController, extractMentionQuery, extractSlashPrefix,
    filterMentionCandidates, replaceMentionQuery, replaceTrailingSlashCommand,
    resolveMentionMenuKeyDown, type VoiceVisualState,
  } from '../../components/chat';
  import { attachPopoverDismiss, BrandLogo, UiIcon } from '../../components/common';
  import { BACK_PRIORITY, registerCompactBackHandler } from './compact_back_stack';
  import {
    applyCompactComposerVoiceTranscript, buildCompactAttachmentViews, insertCompactPrefixAtCaret,
    resolveCompactComposerKeyAction, runCompactComposerMediaPick,
    syncCompactCaretAfterTick, syncCompactComposerHeight,
  } from './compact_chat_perspective';

  type CompactPopoverKind = 'add' | 'model' | 'perm' | null;
  const IDLE_VOICE: VoiceVisualState = { phase: 'idle', recording: false, inFlight: 0, commitSeq: 0 };
  interface Props {
    bot?: BotItem; projId?: number; convId?: number; sendDisabled?: boolean;
    attachments?: readonly DraftAttachment[]; queuedMessages?: readonly ChatMessage[]; replyTo?: DraftReplyTo | null;
    draftText: string; isStreaming: boolean; isStreamingConv?: boolean; isBotBusyOtherConv?: boolean;
    sending: boolean; sendError: string | null; modelChipLabel: string; modelBrand?: BrandId; permLabel: string;
    contextUsed?: number; contextSize?: number; closeSignal?: number;
    onDraftChange: (val: string) => void; onClearReplyTo?: () => void; onCaretChange?: (start: number, end: number) => void;
    onSend: () => void; onQueue?: () => void; onStop: () => void; onCompact?: () => void;
    onWithdrawQueued?: (qm: ChatMessage) => void; onPromoteQueued?: (qm: ChatMessage) => void;
    onOpenAttach?: () => void; onRemoveAttachment?: (id: string) => void;
    onPickNativeMedia?: (kind: 'image' | 'file' | 'audio') => Promise<MobileBridgeResult<MediaPickUploadReceipt>>;
    onAddFiles?: (files: FileList | File[], kind: 'image' | 'file' | 'audio') => void;
    onOpenVoiceSheet?: () => void; onOpenVoiceSettings?: () => void; onPopoverOpen?: () => void;
  }

  let {
    bot, projId = 0, convId = 0, attachments = [], queuedMessages = [], replyTo = null, sendDisabled = false,
    draftText, isStreaming, isStreamingConv, isBotBusyOtherConv = false, sending, sendError, modelChipLabel, modelBrand, permLabel,
    contextUsed: _contextUsed = 0, contextSize: _contextSize = 0, onDraftChange, onClearReplyTo, onCaretChange,
    onSend, onQueue, onWithdrawQueued, onPromoteQueued, onStop, onCompact, onOpenAttach: _onOpenAttach,
    onPickNativeMedia, onAddFiles, onRemoveAttachment, onOpenVoiceSheet: _onOpenVoiceSheet, onOpenVoiceSettings,
    closeSignal = 0, onPopoverOpen,
  }: Props = $props();

  let popoverEntry = $state<{ scope: string; kind: Exclude<CompactPopoverKind, null> } | null>(null);
  let telemetryOpen = $state(false), telemetryLocalCloseSeq = $state(0);
  let bridgeNotice = $state<BridgeNoticeBanner | null>(null);
  let popEl: HTMLDivElement | undefined = $state(), autoPopEl: HTMLDivElement | undefined = $state();
  let modelBtnEl: HTMLButtonElement | undefined = $state(), permBtnEl: HTMLButtonElement | undefined = $state(), addBtnEl: HTMLButtonElement | undefined = $state();
  let caretPos = $state(0), mentionIndex = $state(0), autoOpenCloseSig = $state(0), autoDismissKey = $state<string | null>(null);
  let voiceError = $state<string | null>(null), voiceHint = $state<string | null>(null);
  let voiceVisual = $state<VoiceVisualState>(IDLE_VOICE), voiceCommitPulse = $state(false), pickingMedia = $state(false);
  let voiceCommitTimer: ReturnType<typeof setTimeout> | null = null;
  const voiceFb = createComposerVoiceFeedbackController({
    onHintChange: (msg) => (voiceHint = msg),
    onErrorChange: (msg) => (voiceError = msg),
  });
  let lastCaret: { start: number; end: number } | null = null;
  let textareaEl: HTMLTextAreaElement | undefined = $state();
  let voiceBtnRef = $state<{ stopRecording: (opts?: { discardPending?: boolean }) => Promise<void> } | undefined>(undefined);
  let cameraInputEl: HTMLInputElement | undefined = $state(), imageInputEl: HTMLInputElement | undefined = $state(), fileInputEl: HTMLInputElement | undefined = $state(), audioInputEl: HTMLInputElement | undefined = $state();
  let expandedQueuedKeys = $state<Record<string, boolean>>({});
  const toggleQueuedExpand = (key: string): void => { expandedQueuedKeys = { ...expandedQueuedKeys, [key]: !expandedQueuedKeys[key] }; };

  const popScope = $derived(`${convId}:${closeSignal}`);
  const activePopover = $derived<CompactPopoverKind>(popoverEntry?.scope === popScope ? popoverEntry.kind : null);
  const telemetryCloseSignal = $derived(closeSignal + telemetryLocalCloseSeq);
  const closePopover = (): void => { popoverEntry = null; };
  const closeTelemetry = (): void => {
    if (!telemetryOpen) return;
    telemetryLocalCloseSeq += 1;
    telemetryOpen = false;
  };
  const activeConv = $derived(convId > 0 ? chatStore.getConversation(convId) : undefined);
  const mentionPool = $derived(projId > 0 ? workspaceStore.botsByProject(projId, false) : workspaceStore.bots);
  const mentionMatch = $derived(extractMentionQuery(draftText, caretPos));
  const mentionCandidates = $derived(mentionMatch ? filterMentionCandidates(activeConv?.isGroup ? workspaceStore.bots : (mentionPool.length ? mentionPool : bot ? [bot] : []), mentionMatch.query, activeConv?.isGroup ? activeConv.memberBotIds : null) : []);
  const slashPrefix = $derived(extractSlashPrefix(draftText));
  const slashSuggestions = $derived(slashPrefix === null ? [] : chatStore.slashCommands.filter((c) => c.name.toLowerCase().startsWith(slashPrefix)));
  const autoSuppressed = $derived(activePopover !== null || autoOpenCloseSig < closeSignal || autoDismissKey === `${convId}:${draftText}:${caretPos}`);
  const showMentionMenu = $derived(!autoSuppressed && mentionCandidates.length > 0);
  const showSlashMenu = $derived(!autoSuppressed && !showMentionMenu && slashSuggestions.length > 0);
  const safeMentionIndex = $derived(mentionIndex < mentionCandidates.length ? mentionIndex : 0);
  const dismissAutoMenu = (): void => { autoDismissKey = `${convId}:${draftText}:${caretPos}`; };
  const effectiveStreamingConv = $derived(isStreamingConv ?? isStreaming);
  const effectiveBusy = $derived(effectiveStreamingConv || isBotBusyOtherConv);
  const hasDraftInput = $derived(draftText.trim().length > 0 || attachments.length > 0);
  const showStop = $derived(effectiveStreamingConv && !hasDraftInput);
  const showQueue = $derived(effectiveBusy && hasDraftInput);
  const selectedVendor = $derived<VendorId>(bot?.vendor ?? 'agy');
  const catalog = $derived(buildLiveVendorCatalog(bot?.execDeviceId || undefined));
  const currentVendor = $derived(catalog.find((v) => v.id === selectedVendor) ?? catalog[0] ?? null);
  const resolvedModelBrand = $derived<BrandId>(modelBrand ?? resolveModelFamilyBrand(bot?.model || currentVendor?.defaultModel, modelChipLabel, selectedVendor));
  const effectiveError = $derived(sendError || voiceError);
  const attachmentViews = $derived(buildCompactAttachmentViews(attachments));

  $effect(() => { if (connStore.status === 'connected' && !voiceAsrConfigStore.loaded) void voiceAsrConfigStore.preheat(false); });
  $effect(() => { void draftText; syncCompactComposerHeight(textareaEl); });
  $effect(() => {
    const el = textareaEl;
    if (!el || typeof window === 'undefined') return;
    let rafId = typeof requestAnimationFrame === 'function' ? requestAnimationFrame(() => syncCompactComposerHeight(el)) : 0;
    const resync = (ev?: Event): void => { if (ev?.type === 'bf-orientation-settled') closePopover(); syncCompactComposerHeight(el); if (typeof requestAnimationFrame === 'function') { cancelAnimationFrame(rafId); rafId = requestAnimationFrame(() => syncCompactComposerHeight(el)); } };
    const evs = ['resize', 'orientationchange', 'bf-keyboard-inset', 'bf-orientation-settled'] as const;
    for (const n of evs) window.addEventListener(n, resync);
    return () => { if (rafId && typeof cancelAnimationFrame === 'function') cancelAnimationFrame(rafId); for (const n of evs) window.removeEventListener(n, resync); };
  });
  $effect(() => { if (convId > 0) void chatStore.loadSlashCommands(projId || bot?.projId || workspaceStore.projects[0]?.id || 1, convId, bot?.id ?? 0); });
  $effect(() => { void convId; lastCaret = null; voiceFb.clearAll(); });
  $effect(() => {
    const kind = activePopover;
    if (kind !== null) {
      const triggerEl = kind === 'model' ? modelBtnEl : kind === 'perm' ? permBtnEl : addBtnEl;
      return attachPopoverDismiss({ id: `compact-composer-${kind}-${convId}`, getInsideElements: () => [popEl, triggerEl], onClose: () => { if (activePopover === kind) closePopover(); } });
    }
    if (showMentionMenu || showSlashMenu) {
      return attachPopoverDismiss({ id: `compact-autocomplete-${convId}`, getInsideElements: () => [autoPopEl, textareaEl], onClose: dismissAutoMenu });
    }
  });
  $effect(() =>
    registerCompactBackHandler(BACK_PRIORITY.CHAT_POPOVER, 'composer_or_header_popover', () => {
      if (telemetryOpen) { closeTelemetry(); return true; }
      if (activePopover !== null) { closePopover(); return true; }
      if (showMentionMenu || showSlashMenu) { dismissAutoMenu(); return true; }
      return false;
    }),
  );
  $effect(() => () => { if (voiceCommitTimer) clearTimeout(voiceCommitTimer); voiceCommitTimer = null; voiceFb.clearAll(); });
  const pasteCtrl = createCompactPasteController({ isDisabled: () => sendDisabled, onAddFiles: (files, kind) => onAddFiles?.(files, kind) });
  $effect(() => pasteCtrl.attachNativeListener());
  const togglePopover = (kind: Exclude<CompactPopoverKind, null>): void => {
    const next = activePopover === kind ? null : kind;
    popoverEntry = next ? { scope: popScope, kind: next } : null;
    if (next !== null) { closeTelemetry(); dismissAutoMenu(); onPopoverOpen?.(); }
  };
  function handleTelemetryOpenChange(open: boolean): void {
    telemetryOpen = open;
    if (open) {
      closePopover();
      dismissAutoMenu();
      onPopoverOpen?.();
    }
  }
  function syncCaret(el: HTMLTextAreaElement): void {
    const start = el.selectionStart ?? el.value.length;
    const end = el.selectionEnd ?? start;
    caretPos = end; lastCaret = { start, end }; onCaretChange?.(start, end);
  }
  function handleVoiceStateChange(next: VoiceVisualState): void {
    const committed = next.commitSeq > voiceVisual.commitSeq;
    voiceVisual = next;
    if (next.phase === 'listening' || next.phase === 'speaking') voiceFb.clearAll();
    if (committed) {
      voiceCommitPulse = true;
      if (voiceCommitTimer) clearTimeout(voiceCommitTimer);
      voiceCommitTimer = setTimeout(() => { voiceCommitPulse = false; voiceCommitTimer = null; }, 180);
    }
  }
  function handleVoiceTranscript(targetConvId: number, text: string): void {
    applyCompactComposerVoiceTranscript({
      targetConvId, currentConvId: convId, text, draftText, lastCaret,
      getTextarea: () => textareaEl, onDraftChange, onCaretChange,
      onLastCaret: (caret) => (lastCaret = caret), afterTick: (fn) => void tick().then(fn),
    });
  }
  function handleNativeVoiceCaret(targetConvId: number, pos: number): void {
    if (targetConvId !== convId) return;
    lastCaret = { start: pos, end: pos };
    caretPos = pos;
    onCaretChange?.(pos, pos);
    syncCompactCaretAfterTick(() => textareaEl, pos, draftText.length, (fn) => void tick().then(fn));
  }
  function submitSend(): void { voiceFb.clearAll(); void voiceBtnRef?.stopRecording({ discardPending: true }); onSend(); }
  function submitQueue(): void { voiceFb.clearAll(); void voiceBtnRef?.stopRecording({ discardPending: true }); onQueue?.(); }

  function handleKeydown(ev: KeyboardEvent): void {
    if (ev.key === 'Escape' && (activePopover !== null || telemetryOpen || showMentionMenu || showSlashMenu)) {
      ev.preventDefault();
      if (telemetryOpen) closeTelemetry();
      else if (activePopover !== null) closePopover();
      else dismissAutoMenu();
      return;
    }
    if (showMentionMenu) {
      const m = resolveMentionMenuKeyDown(ev.key, mentionCandidates.length, safeMentionIndex);
      if (m.handled) {
        ev.preventDefault();
        if (m.nextIndex !== undefined) mentionIndex = m.nextIndex;
        if (m.pickIndex !== undefined && mentionCandidates[m.pickIndex]) pickMention(mentionCandidates[m.pickIndex]!);
        if (m.dismiss) dismissAutoMenu();
        return;
      }
    }
    const action = resolveCompactComposerKeyAction(ev, { isStreamingConv: effectiveStreamingConv, isBotBusyOtherConv });
    if (action === 'none') return;
    ev.preventDefault();
    if (!hasDraftInput || sending || sendDisabled) return;
    if (action === 'submit_queue' && onQueue) submitQueue();
    else submitSend();
  }
  function focusTextareaAt(pos: number): void {
    queueMicrotask(() => {
      textareaEl?.focus();
      try { textareaEl?.setSelectionRange(pos, pos); } catch (err) { void err; }
      syncCompactComposerHeight(textareaEl);
    });
  }
  function insertPrefix(prefix: '@' | '/'): void {
    const r = insertCompactPrefixAtCaret(draftText, prefix, lastCaret?.start ?? textareaEl?.selectionStart, lastCaret?.end ?? textareaEl?.selectionEnd);
    closePopover();
    autoOpenCloseSig = closeSignal; autoDismissKey = null; mentionIndex = 0; caretPos = r.caretPos;
    lastCaret = { start: r.caretPos, end: r.caretPos }; onCaretChange?.(r.caretPos, r.caretPos);
    onPopoverOpen?.(); onDraftChange(r.next); focusTextareaAt(r.caretPos);
  }
  function pickMention(picked: BotItem): void {
    if (!mentionMatch) return;
    const { next, caretPos: nextPos } = replaceMentionQuery(draftText, mentionMatch, picked.name);
    onDraftChange(next); caretPos = nextPos; mentionIndex = 0; autoDismissKey = null; focusTextareaAt(nextPos);
  }
  function pickSlash(name: string): void {
    const next = replaceTrailingSlashCommand(draftText, name);
    onDraftChange(next); caretPos = next.length; autoDismissKey = null; focusTextareaAt(next.length);
  }
  async function handleNativeMediaPick(kind: 'image' | 'file' | 'audio'): Promise<void> {
    if (pickingMedia) return;
    closePopover();
    pickingMedia = true;
    try {
      const outcome = await runCompactComposerMediaPick({
        kind, projId, bot, primaryDeviceId: clusterStore.status.primaryDeviceId ?? '', en: isEn(), onPickNativeMedia,
      });
      bridgeNotice = outcome.notice;
      if (outcome.triggerWebFallback) (kind === 'image' ? imageInputEl : kind === 'audio' ? audioInputEl : fileInputEl)?.click();
    } finally { pickingMedia = false; }
  }
  function handleFilePicked(ev: Event, kind: 'image' | 'file' | 'audio'): void {
    const input = ev.currentTarget as HTMLInputElement;
    if (input.files && input.files.length > 0) {
      onAddFiles?.(Array.from(input.files), kind);
      input.value = '';
    }
    closePopover();
  }
  async function handlePickModel(vendorId: VendorId, modelId: string, tier: string): Promise<void> {
    closePopover();
    if (bot) await workspaceStore.updateBotDiff(bot.id, { vendor: vendorId, model: modelId, reasoningTier: tier }).catch(() => undefined);
  }
  async function handleSelectTier(tier: string): Promise<void> {
    if (bot) await workspaceStore.updateBotDiff(bot.id, { reasoningTier: tier }).catch(() => undefined);
  }
  async function handleSelectPerm(modeId: string): Promise<void> {
    closePopover();
    if (bot) await workspaceStore.updateBotDiff(bot.id, { permMode: modeId }).catch(() => undefined);
  }
</script>

<footer class="ph-composer-wrap" data-testid="phone-chat-composer">
  <!-- svelte-ignore a11y_click_events_have_key_events, a11y_no_noninteractive_element_interactions -->
  {#if effectiveError}<div class="ph-send-err" role="alert" data-testid="phone-composer-error" onclick={() => { if (voiceError) voiceFb.clearError(); }}>{effectiveError}</div>{/if}
  <!-- svelte-ignore a11y_click_events_have_key_events, a11y_no_noninteractive_element_interactions -->
  {#if voiceHint}<div class="ph-bridge-notice" role="status" data-testid="phone-composer-voice-hint" onclick={() => voiceFb.clearHint()}><span>{voiceHint}</span></div>{/if}
  {#if bridgeNotice}<div class="ph-bridge-notice" role="status" data-testid="phone-composer-bridge-notice" data-bridge-status={bridgeNotice.status}><span>{bridgeNotice.text}</span></div>{/if}
  {#if replyTo}
    <div class="ph-quote-bar" data-testid="phone-composer-quote-bar">
      <span class="ph-quote-bar-txt">{replyTo.sender}: {replyTo.snippet}</span>
      {#if onClearReplyTo}
        <button type="button" class="ph-quote-bar-clear" aria-label={t('取消引用')} data-testid="phone-composer-quote-clear" onclick={onClearReplyTo}><UiIcon name="x" size={12} /></button>
      {/if}
    </div>
  {/if}
  {#if attachments.length > 0}
    <ComposerAttachmentsBar variant="composer" items={attachmentViews} testId="phone-composer-attachments" {projId} {convId} botId={bot?.id} deviceId={bot?.execDeviceId || undefined} onRemove={onRemoveAttachment} />
  {/if}
  {#if queuedMessages.length > 0}
    <div class="ph-queued-strip" data-testid="phone-queued-strip">
      {#each queuedMessages as qm (qm.id || qm.clientMsgId)}
        {@const qKey = String(qm.id || qm.clientMsgId)}
        {@const qExpanded = Boolean(expandedQueuedKeys[qKey])}
        <div class="ph-queued-item" class:is-expanded={qExpanded}>
          <button type="button" class="ph-queued-txt-btn" class:is-expanded={qExpanded} aria-expanded={qExpanded} data-testid="phone-queued-expand-{qKey}" onclick={() => toggleQueuedExpand(qKey)}>{qm.content}</button>
          <div class="ph-queued-acts">
            {#if onPromoteQueued}<button type="button" class="ph-queued-promote" aria-label={t('插队发送')} data-testid="phone-queued-promote-{qKey}" onclick={() => onPromoteQueued(qm)}><UiIcon name="arrow-up" size={12} /></button>{/if}
            {#if onWithdrawQueued}<button type="button" class="ph-queued-withdraw" aria-label={t('撤回排队消息')} data-testid="phone-queued-withdraw-{qKey}" onclick={() => onWithdrawQueued(qm)}><UiIcon name="x" size={13} /></button>{/if}
          </div>
        </div>
      {/each}
    </div>
  {/if}

  {#if activePopover === 'model'}
    <div bind:this={popEl} class="ph-composer-pop-host" data-testid="phone-composer-model-popover">
      <ComposerModelPopover open={true} botId={bot?.id} execDeviceId={bot?.execDeviceId} {catalog} {currentVendor} {selectedVendor} selectedModel={bot?.model ?? ''} selectedTier={bot?.reasoningTier ?? ''} onPickModel={(v, m, tr) => void handlePickModel(v, m, tr)} onSelectTier={(tr) => void handleSelectTier(tr)} />
    </div>
  {:else if activePopover === 'perm'}
    <div bind:this={popEl} class="ph-composer-pop-host" data-testid="phone-composer-perm-popover">
      <ComposerPermPopover open={true} hideTrigger={true} vendorLabel={currentVendor?.label ?? 'Agent'} modes={currentVendor?.permModes ?? []} selectedMode={bot?.permMode || currentVendor?.defaultPermMode || ''} defaultMode={currentVendor?.defaultPermMode ?? ''} onToggle={closePopover} onSelect={(m) => void handleSelectPerm(m)} />
    </div>
  {:else if activePopover === 'add'}
    <div bind:this={popEl} class="ph-add-ctx-menu" role="menu" aria-label={t('添加附件或上下文')} data-testid="phone-add-context-menu">
      <button type="button" role="menuitem" class="ph-add-ctx-item" data-testid="phone-add-ctx-camera" onclick={() => { closePopover(); cameraInputEl?.click(); }}><svg width="14" height="14" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M14.5 4h-5L7 7H4a2 2 0 0 0-2 2v9a2 2 0 0 0 2 2h16a2 2 0 0 0 2-2V9a2 2 0 0 0-2-2h-3l-2.5-3z" /><circle cx="12" cy="13" r="3" /></svg><span>{t('拍照')}</span></button>
      <button type="button" role="menuitem" class="ph-add-ctx-item" data-testid="phone-add-ctx-image" onclick={() => void handleNativeMediaPick('image')}><UiIcon name="image" size={14} /><span>{isEn() ? 'Photo / Image' : '图片 / 相册'}</span></button>
      <button type="button" role="menuitem" class="ph-add-ctx-item" data-testid="phone-add-ctx-file" onclick={() => void handleNativeMediaPick('file')}><UiIcon name="paperclip" size={14} /><span>{isEn() ? 'Attach File' : '文件附件'}</span></button>
      <button type="button" role="menuitem" class="ph-add-ctx-item" data-testid="phone-add-ctx-audio" onclick={() => void handleNativeMediaPick('audio')}><UiIcon name="mic" size={14} /><span>{isEn() ? 'Audio File' : '语音文件'}</span></button>
      <button type="button" role="menuitem" class="ph-add-ctx-item" data-testid="phone-add-ctx-mention" onclick={() => insertPrefix('@')}><UiIcon name="bot" size={14} /><span>{isEn() ? '@ Mention Bot' : '@ 提及 Bot'}</span></button>
      <button type="button" role="menuitem" class="ph-add-ctx-item" data-testid="phone-add-ctx-slash" onclick={() => insertPrefix('/')}><UiIcon name="terminal" size={14} /><span>{isEn() ? '/ Slash Command' : '/ 快捷命令'}</span></button>
    </div>
  {:else if showMentionMenu || showSlashMenu}
    <div bind:this={autoPopEl} class="ph-composer-pop-host ph-autocomplete-host" data-testid="phone-composer-autocomplete-host">
      <ComposerMentionMenu open={showMentionMenu} items={mentionCandidates} selectedIndex={safeMentionIndex} onPick={pickMention} onHover={(i) => (mentionIndex = i)} />
      <ComposerSlashMenu items={showSlashMenu ? slashSuggestions : []} onPick={pickSlash} />
    </div>
  {/if}

  <input bind:this={cameraInputEl} type="file" accept="image/*" capture="environment" data-testid="phone-camera-file-input" hidden onchange={(ev) => handleFilePicked(ev, 'image')} />
  <input bind:this={imageInputEl} type="file" accept="image/*" hidden onchange={(ev) => handleFilePicked(ev, 'image')} />
  <input bind:this={fileInputEl} type="file" hidden onchange={(ev) => handleFilePicked(ev, 'file')} />
  <input bind:this={audioInputEl} type="file" accept="audio/*" hidden onchange={(ev) => handleFilePicked(ev, 'audio')} />

  <div class="ph-composer-controls" data-testid="phone-composer-controls-row">
    <div class="ph-controls-left">
      <button bind:this={modelBtnEl} type="button" class="ph-ctrl-pill" aria-expanded={activePopover === 'model'} data-testid="phone-composer-model-pill" onclick={() => togglePopover('model')}><BrandLogo brand={resolvedModelBrand} size={13} /><span>{modelChipLabel}</span><UiIcon name="chevron-down" size={12} /></button>
      <button bind:this={permBtnEl} type="button" class="ph-ctrl-pill is-amber" aria-expanded={activePopover === 'perm'} data-testid="phone-composer-perm-pill" onclick={() => togglePopover('perm')}><UiIcon name="shield" size={12} /><span>{permLabel}</span></button>
    </div>
    <ComposerTelemetryPill {convId} vendor={bot?.vendor ?? null} model={bot?.model ?? null} execDeviceId={bot?.execDeviceId ?? null} {onCompact} closeSignal={telemetryCloseSignal} onOpenChange={handleTelemetryOpenChange} />
  </div>

  <div class="phone-capsule" class:is-voice-listening={voiceVisual.phase === 'listening'} class:is-voice-speaking={voiceVisual.phase === 'speaking'} class:is-voice-transcribing={voiceVisual.phase === 'transcribing'} class:is-voice-commit={voiceCommitPulse} data-voice-phase={voiceVisual.phase} data-multiline={draftText.includes('\n') ? 'true' : 'false'} data-testid="phone-composer-capsule">
    <button bind:this={addBtnEl} type="button" class="ph-cap-ico-btn" aria-expanded={activePopover === 'add'} aria-label={t('添加附件或上下文')} data-testid="phone-composer-attach-btn" onclick={() => togglePopover('add')}><UiIcon name="plus" size={17} /></button>
    <textarea
      bind:this={textareaEl} rows={1} class="ph-cap-input"
      placeholder={effectiveBusy ? t('输入补充指示，直接发送…') : t('发送消息…')}
      value={draftText}
      oninput={(ev) => {
        if (voiceHint || voiceError) voiceFb.clearAll();
        const el = ev.currentTarget as HTMLTextAreaElement;
        if (activePopover !== null) closePopover();
        if (telemetryOpen) closeTelemetry();
        autoOpenCloseSig = closeSignal; autoDismissKey = null;
        onDraftChange(el.value); syncCaret(el); syncCompactComposerHeight(el);
        const pos = el.selectionEnd ?? el.value.length;
        if (extractMentionQuery(el.value, pos) || extractSlashPrefix(el.value) !== null) onPopoverOpen?.();
      }}
      onfocus={(ev) => { syncCompactComposerHeight(ev.currentTarget as HTMLTextAreaElement); syncCaret(ev.currentTarget as HTMLTextAreaElement); }}
      onclick={(ev) => { if (voiceHint || voiceError) voiceFb.clearAll(); syncCaret(ev.currentTarget as HTMLTextAreaElement); }}
      onkeyup={(ev) => syncCaret(ev.currentTarget as HTMLTextAreaElement)}
      onselect={(ev) => syncCaret(ev.currentTarget as HTMLTextAreaElement)}
      onkeydown={handleKeydown} onpaste={(ev) => pasteCtrl.handlePaste(ev)}
      data-testid="phone-composer-input"
    ></textarea>
    <ComposerVoiceButton bind:this={voiceBtnRef} {convId} buttonTestId="phone-composer-voice-btn" disabled={sendDisabled}
      onInsertTranscriptForConv={handleVoiceTranscript}
      getCaretRange={(cid) => (cid === convId ? lastCaret : null)}
      onNativeCaretChange={handleNativeVoiceCaret}
      onBeforeStartRecording={() => {
        voiceFb.clearAll();
        if (textareaEl) syncCaret(textareaEl);
        if (textareaEl && document.activeElement === textareaEl) textareaEl.blur();
      }}
      onError={(msg) => voiceFb.showError(msg)} onHint={(msg) => voiceFb.showHint(msg)}
      {onOpenVoiceSettings} onVoiceStateChange={handleVoiceStateChange} />
    {#if showStop}
      <button type="button" class="ph-cap-action-btn is-stop" aria-label={t('停止生成')} data-testid="phone-composer-stop-btn" onclick={onStop}><UiIcon name="stop" size={13} filled={true} /></button>
    {:else}
      {#if showQueue}<button type="button" class="ph-cap-action-btn is-queue" disabled={!hasDraftInput || sending || sendDisabled} aria-label={t('本轮后排队')} data-testid="phone-composer-queue-btn" onclick={submitQueue}><UiIcon name="corner-down-left" size={16} /></button>{/if}
      <button type="button" class="ph-cap-action-btn is-send" class:is-steer={effectiveBusy && hasDraftInput} disabled={!hasDraftInput || sending || sendDisabled} aria-label={effectiveBusy ? t('插队发送') : t('发送消息')} data-testid="phone-composer-send-btn" onclick={submitSend}><UiIcon name="arrow-up" size={16} /></button>
    {/if}
  </div>
</footer>
