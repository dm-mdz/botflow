<script lang="ts">
  import './composer_bar.css';
  import './composer_bar_popovers.css';
  import { tick, untrack } from 'svelte';
  import type { VendorId } from '@botflow/core/protocol';
  import { t } from '../../lib/i18n/index.svelte';
  import * as mt from '../../lib/model_tiers';
  import { isControlOnlyHost } from '../../app/host_platform_adapter';
  import { catalogStore } from '../../bindings/catalog.svelte';
  import { chatStore, type MessageDeliveryMode } from '../../bindings/chat.svelte';
  import { controlPrimaryRedirector } from '../../bindings/control_primary_redirector.svelte';
  import { draftsStore } from '../../bindings/drafts.svelte';
  import { overlayGate } from '../../bindings/overlay_gate.svelte';
  import { prefsStore } from '../../bindings/prefs.svelte';
  import { presenceStore } from '../../bindings/presence.svelte';
  import { routerStore } from '../../bindings/router.svelte';
  import { streamStore } from '../../bindings/stream.svelte';
  import { workspaceStore, type BotItem } from '../../bindings/workspace.svelte';
  import { attachPopoverDismiss } from '../common';
  import ComposerActionCluster from './ComposerActionCluster.svelte';
  import ComposerAddContextPopover from './ComposerAddContextPopover.svelte';
  import ComposerAttachmentsBar from './ComposerAttachmentsBar.svelte';
  import ComposerErrorBanner from './ComposerErrorBanner.svelte';
  import ComposerMentionMenu from './ComposerMentionMenu.svelte';
  import ComposerModelTrigger from './ComposerModelTrigger.svelte';
  import ComposerPermPopover from './ComposerPermPopover.svelte';
  import ComposerQuoteBar from './ComposerQuoteBar.svelte';
  import ComposerSlashMenu from './ComposerSlashMenu.svelte';
  import ComposerTelemetryPill from './ComposerTelemetryPill.svelte';
  import ComposerVoiceButton from './ComposerVoiceButton.svelte';
  import * as up from './attachment_uploader';
  import * as act from './chat_actions';
  import * as ca from './composer_attachments';
  import { createComposerAutosize, type ComposerAutosizeHandle } from './composer_autosize';
  import * as cf from './composer_focus';
  import { insertPrefixAtCaret, replaceTrailingSlashCommand, resolveComposerPlaceholder, resolveMentionMenuKeyDown, resolveVoiceStatusLabel } from './composer_input_helpers';
  import * as cs from './composer_selection';
  import * as csend from './composer_send';
  import type { VoiceVisualState } from './voice_wave_meter';

  const IDLE_VOICE: VoiceVisualState = { phase: 'idle', recording: false, inFlight: 0, commitSeq: 0 };

  let props: cs.ComposerBarProps = $props();
  const bot = $derived(props.botId ? (workspaceStore.getBot(props.botId) ?? null) : null);
  let manualSelOverride = $state<{ syncKey: string; state: cs.ComposerSelectionState } | null>(null);
  let sending = $state(false), composerError = $state<string | null>(null), voiceError = $state<string | null>(null), composerPrimaryUnreachable = $state(false);
  let composerHint = $state<string | null>(null), openPopover = $state<'model' | 'perm' | null>(null);
  let modelAnchorEl: HTMLDivElement | undefined = $state(), permAnchorEl: HTMLDivElement | undefined = $state();
  let textareaEl: HTMLTextAreaElement | undefined = $state();
  let voiceBtnRef = $state<{ stopRecording: (opts?: { discardPending?: boolean }) => Promise<void> } | undefined>(undefined);
  let voiceVisualEntry = $state<{ convId: number; state: VoiceVisualState }>({ convId: untrack(() => props.convId), state: IDLE_VOICE });
  let voiceCommitPulseConvId = $state<number | null>(null), caretPos = $state(0);
  let mentionDismissedConvId = $state<number | null>(null), mentionIndex = $state(0);

  let lastDraftScrollConvId: number | null = null, prevOverlayCount = 0, selCommitSeq = 0;
  let lastCaret: cf.CaretRange | null = null;
  let lastVoiceConvId: number = untrack(() => props.convId);
  let voiceCommitTimer: ReturnType<typeof setTimeout> | null = null;
  let autosize: ComposerAutosizeHandle | null = null;
  const voiceFb = cs.createComposerVoiceFeedbackController({
    onHintChange: (msg) => (composerHint = msg), onErrorChange: (msg) => (voiceError = msg),
  });
  const activeExecDeviceId = $derived((props.execDeviceId ?? bot?.execDeviceId ?? '').trim());
  const catalog = $derived<readonly cs.ComposerVendorCapability[]>(props.vendors ?? cs.buildLiveVendorCatalog(activeExecDeviceId || undefined));
  const derivedSel = $derived(cs.deriveComposerSelection({ props, botVendor: bot?.vendor, botModel: bot?.model, botTier: bot?.reasoningTier, botPermMode: bot?.permMode, manualOverride: manualSelOverride, catalog }));
  const syncKey = $derived(derivedSel.syncKey), sel = $derived(derivedSel.sel);
  const voiceVisual = $derived(voiceVisualEntry.convId === props.convId ? voiceVisualEntry.state : IDLE_VOICE);
  const voiceCommitPulse = $derived(voiceCommitPulseConvId === props.convId);
  const mentionDismissed = $derived(mentionDismissedConvId === props.convId);
  const currentVendor = $derived(catalog.find((v) => v.id === sel.vendor) ?? catalog[0] ?? null);
  const isReservedVendor = $derived(currentVendor?.reserved === true), canSendAudio = $derived(currentVendor?.capAudio === true);
  const supportsSteer = $derived(currentVendor?.supportsSteer ?? catalogStore.supportsSteer(currentVendor?.id ?? sel.vendor, activeExecDeviceId || undefined));

  const draft = $derived(draftsStore.get(props.convId)), draftText = $derived(draft.text);
  const attachmentViews = $derived(act.buildDraftAttachmentViews(draft.attachments));
  const hasDraftInput = $derived(draftText.trim().length > 0 || draft.attachments.length > 0);
  const streamState = $derived(streamStore.get(props.convId));
  const presenceEntry = $derived(props.botId ? presenceStore.get(props.botId) : null);
  const activeBotStreamConvId = $derived(props.botId ? streamStore.getActiveConvIdForBot(props.botId) : 0);
  const isStreamingConv = $derived(cs.isComposerConvStreaming({ convId: props.convId, streamState, presenceEntry, activeBotStreamConvId }));
  const isBotBusyOtherConv = $derived(!isStreamingConv && cs.isComposerBotBusyOtherConv(presenceEntry, props.convId, activeBotStreamConvId));
  const showStopBtn = $derived(isStreamingConv && !hasDraftInput), showQueueBtn = $derived((isStreamingConv || isBotBusyOtherConv) && hasDraftInput);
  const showSendBtn = $derived(!isStreamingConv || hasDraftInput);
  const effectivePlaceholder = $derived(resolveComposerPlaceholder({ customPlaceholder: props.placeholder, isStreamingConv, supportsSteer, isBotBusyOtherConv }));
  const canSubmit = $derived(!props.disabled && !sending && !isReservedVendor && currentVendor !== null && hasDraftInput);
  const voiceStatusLabel = $derived(resolveVoiceStatusLabel(voiceVisual.phase));

  const effectiveModelId = $derived(sel.model || currentVendor?.defaultModel || '');
  const currentVendorBases = $derived(currentVendor ? mt.aggregateBaseModels({ vendorId: currentVendor.id, models: currentVendor.models, modelLabels: currentVendor.modelLabels, vendorTiers: currentVendor.reasoningTiers, defaultTier: currentVendor.defaultTier }) : []);
  const activeBaseModel = $derived(mt.findBaseModelForId(currentVendorBases, effectiveModelId));
  const modelPill = $derived(cs.resolveComposerModelPill({ vendor: sel.vendor, effectiveModelId, tier: sel.tier, currentVendor, activeBaseModel, fallbackSelectLabel: t('选择模型') }));
  const supportsServiceTier = $derived(currentVendor?.supportsFast === true || currentVendor?.id === 'codex');
  const slashPrefix = $derived(act.extractSlashPrefix(draftText));
  const slashSuggestions = $derived(slashPrefix === null ? [] : chatStore.slashCommands.filter((c) => c.name.toLowerCase().startsWith(slashPrefix)));
  const activeConv = $derived(chatStore.getConversation(props.convId));
  const mentionMatch = $derived(activeConv?.isGroup ? cf.extractMentionQuery(draftText, caretPos) : null);
  const mentionCandidates = $derived.by<BotItem[]>(() => {
    if (!mentionMatch || !activeConv?.isGroup) return [];
    const q = mentionMatch.query.trim().toLowerCase(), memberSet = new Set(activeConv.memberBotIds);
    return workspaceStore.bots.filter((b) => memberSet.has(b.id) && (!q || b.name.toLowerCase().includes(q)));
  });
  const showMentionMenu = $derived(!mentionDismissed && mentionCandidates.length > 0);
  const safeMentionIndex = $derived(mentionIndex < mentionCandidates.length ? mentionIndex : 0);
  const isOverlayOpen = () => overlayGate.count > 0 || routerStore.notificationsOpen || cf.hasOpenOverlaySurface();

  $effect(() => { void chatStore.loadSlashCommands(routerStore.projId || bot?.projId || workspaceStore.projects[0]?.id || 1, props.convId, props.botId ?? 0); });
  $effect(() => { if (slashSuggestions.length > 0) return overlayGate.acquire('composer-slash-menu'); });
  $effect(() => {
    const el = textareaEl;
    if (!el) return;
    const handle = createComposerAutosize(el);
    autosize = handle;
    handle.syncHeight();
    let rafId = typeof requestAnimationFrame === 'function' ? requestAnimationFrame(() => handle.syncHeight()) : 0;
    const evs = ['orientationchange', 'bf-orientation-settled', 'bf-viewport-metrics'] as const;
    const onLayoutSettle = (ev: Event): void => {
      if (ev.type === 'bf-orientation-settled') {
        openPopover = null;
        handle.resetScrollLock();
      }
      handle.syncHeight();
      if (typeof requestAnimationFrame === 'function') {
        cancelAnimationFrame(rafId);
        rafId = requestAnimationFrame(() => handle.syncHeight());
      }
    };
    if (typeof window !== 'undefined') for (const n of evs) window.addEventListener(n, onLayoutSettle);
    return () => {
      if (rafId && typeof cancelAnimationFrame === 'function') cancelAnimationFrame(rafId);
      if (typeof window !== 'undefined') for (const n of evs) window.removeEventListener(n, onLayoutSettle);
      handle.destroy();
      if (autosize === handle) autosize = null;
    };
  });
  $effect(() => { void draftText; void tick().then(() => autosize?.syncHeight()); });
  $effect(() => {
    const cid = props.convId;
    if (cid === lastVoiceConvId) return;
    lastVoiceConvId = cid;
    lastCaret = null;
    if (voiceCommitTimer) { clearTimeout(voiceCommitTimer); voiceCommitTimer = null; }
    voiceFb.clearAll();
    autosize?.resetScrollLock();
  });
  $effect(() => {
    const cid = props.convId;
    if (!textareaEl || cid === lastDraftScrollConvId) return;
    lastDraftScrollConvId = cid;
    cf.restoreConvDraftFocus({
      shouldFocus: !props.disabled && overlayGate.count === 0 && routerStore.activePane === 'chat', restoredText: untrack(() => draftsStore.get(cid).text),
      getTextarea: () => textareaEl, isStillCurrent: () => props.convId === cid, isOverlayOpen,
      afterTick: (fn) => void tick().then(fn), onSyncHeight: () => autosize?.syncHeight(),
    });
  });

  $effect(() => {
    const cnt = overlayGate.count;
    if (prevOverlayCount > 0 && cnt === 0 && !props.disabled && routerStore.activePane === 'chat' && !cf.isTouchTabletHost()) {
      void tick().then(() => { if (!cf.isTouchTabletHost() && !isOverlayOpen() && !cf.isEditableElement(document.activeElement)) cf.focusComposerTextarea(textareaEl); });
    }
    prevOverlayCount = cnt;
  });
  $effect(() => {
    const isActive = () => routerStore.activePane === 'chat', isDisabled = () => Boolean(props.disabled);
    const detachType = cf.installGlobalTypeToFocus({
      getTextarea: () => textareaEl, isActive, isDisabled, isOverlayOpen,
      onInsertFirstChar: (ch) => {
        draftsStore.setText(props.convId, `${draftsStore.get(props.convId).text}${ch}`);
        void tick().then(() => { cf.focusComposerTextarea(textareaEl, { moveToEnd: true }); autosize?.syncHeight(); autosize?.ensureCaretVisible({ source: 'typing' }); });
      },
    });
    const detachFocus = cf.installWindowFocusAutoFocus({ getTextarea: () => textareaEl, isActive, isDisabled, isOverlayOpen });
    return () => {
      detachType();
      detachFocus();
      voiceFb.clearAll();
      if (voiceCommitTimer) clearTimeout(voiceCommitTimer);
      voiceCommitTimer = null;
    };
  });
  function commitSelection(next: cs.ComposerSelectionState, prev: cs.ComposerSelectionState): void {
    const seq = ++selCommitSeq;
    const keyAtCommit = syncKey;
    csend.commitComposerModelSelection({ convId: props.convId, bot, next, prev, onVendorChange: props.onVendorChange, setSelection: (v) => { if (seq === selCommitSeq) manualSelOverride = { syncKey: keyAtCommit, state: v }; }, setError: (m) => (composerError = m) });
  }
  function updateSelection(kind: 'vendor' | 'model' | 'tier' | 'custom' | 'permMode' | 'serviceTier', val: string): void {
    const res = csend.resolveComposerSelectionUpdate({ kind, val, cur: sel, effectiveModelId, activeBaseModel, currentVendor, catalog });
    if (!res) return;
    if (res.closePopover) openPopover = null;
    if (res.refreshCatalog) void catalogStore.refreshCatalog().catch(() => undefined);
    commitSelection(res.next, sel);
  }
  function handlePickVendorModel(vendorId: VendorId, modelId: string, tier: string): void {
    commitSelection(csend.buildVendorModelSelection({ vendorId, modelId, tier, cur: sel, catalog }), sel);
  }

  function setCaretAndFollow(pos: number, source: 'prefix' | 'voice', focus = false, forceFollow = false): void {
    caretPos = pos;
    lastCaret = { start: pos, end: pos };
    cf.restoreTextareaCaretAfterTick(() => textareaEl, pos, focus ? queueMicrotask : (fn) => void tick().then(fn), {
      focus,
      onDone: () => {
        autosize?.syncHeight();
        autosize?.ensureCaretVisible({ source, caretPos: pos, ...(forceFollow ? { forceFollow: true } : {}) });
      },
    });
  }
  function handleInsertPrefix(prefix: '@' | '/'): void {
    const r = cf.readTextareaCaretRange(textareaEl, lastCaret);
    const { next, caretPos: nextPos } = insertPrefixAtCaret(draftText, prefix, r?.start, r?.end);
    draftsStore.setText(props.convId, next);
    mentionDismissedConvId = null;
    setCaretAndFollow(nextPos, 'prefix', true);
  }
  function pickSlash(name: string): void {
    const replaced = replaceTrailingSlashCommand(draftText, name);
    draftsStore.setText(props.convId, replaced);
    setCaretAndFollow(replaced.length, 'prefix', true);
  }
  function pickMention(picked: BotItem): void {
    if (!mentionMatch) return;
    const { next, caretPos: nextPos } = cf.replaceMentionQuery(draftText, mentionMatch, picked.name);
    draftsStore.setText(props.convId, next);
    mentionDismissedConvId = null;
    mentionIndex = 0;
    setCaretAndFollow(nextPos, 'prefix', true);
  }
  async function addComposerAttachments(items: readonly ca.ComposerAttachmentItem[]): Promise<void> {
    composerError = await up.addComposerItemsToDraft(props.convId, items);
  }

  function handleTransfer(data: DataTransfer | null, ev: Event, isDrop: boolean): void {
    const resolved = ca.resolveTransferAttachments(data, ev, isDrop, (items) => void addComposerAttachments(items));
    if (resolved.handled) { if (resolved.items.length > 0) void addComposerAttachments(resolved.items); return; }
    if (!isDrop && data) {
      const res = up.handleLongTextPaste(props.convId, data.getData('text/plain'));
      if (res.preventDefault) ev.preventDefault();
      if (res.error) composerError = res.error;
      if (res.hint) voiceFb.showHint(res.hint);
      void tick().then(() => { autosize?.syncHeight(); autosize?.ensureCaretVisible({ source: 'paste' }); });
    }
  }

  function handleVoiceStateChange(next: VoiceVisualState): void {
    const committed = next.commitSeq > voiceVisual.commitSeq;
    const cid = props.convId;
    voiceVisualEntry = { convId: cid, state: next };
    if (next.phase === 'listening' || next.phase === 'speaking') voiceFb.clearAll();
    if (committed) {
      voiceCommitPulseConvId = cid;
      if (voiceCommitTimer) clearTimeout(voiceCommitTimer);
      voiceCommitTimer = setTimeout(() => { voiceCommitPulseConvId = null; voiceCommitTimer = null; }, 180);
    }
  }

  function handleNativeCaretChange(cid: number, pos: number): void {
    if (cid === props.convId) setCaretAndFollow(pos, 'voice');
  }
  function insertTranscriptForConv(targetConvId: number, text: string): void {
    const applyNow = (chunk: string) => cf.applyTranscriptForConv({
      targetConvId, currentConvId: props.convId, text: chunk,
      getDraftText: (cid) => draftsStore.get(cid).text, setDraftText: (cid, val) => draftsStore.setText(cid, val),
      getTextarea: () => (props.convId === targetConvId ? textareaEl : undefined), fallbackCaret: lastCaret, isOverlayOpen,
      afterTick: (fn) => void tick().then(fn),
      onAfterApply: (pos) => setCaretAndFollow(pos, 'voice', false, true),
    });
    if (targetConvId === props.convId && autosize) autosize.enqueueOrApplyVoice(text, applyNow);
    else applyNow(text);
  }

  async function sendPayloadText(submitText: string, clearDraft: boolean, deliveryMode?: MessageDeliveryMode): Promise<void> {
    if (!currentVendor || sending || props.disabled || isReservedVendor) return;
    voiceFb.clearAll();
    [sending, openPopover, composerError] = [true, null, null];
    composerPrimaryUnreachable = false;
    try {
      composerError = await csend.dispatchComposerPayload({
        convId: props.convId, botId: props.botId, bot, submitText, clearDraft, deliveryMode,
        replyTo: draft.replyTo, quotes: draft.quotes, propReplyToMsgId: props.replyToMsgId, currentVendor, effectiveModelId,
        activeTierValue: modelPill.tierValue, permMode: sel.permMode, onSend: props.onSend, onSent: props.onSent,
        onPrimaryUnreachable: (flag) => (composerPrimaryUnreachable = flag),
      });
    } finally { sending = false; }
  }

  async function handleComposerSwitchPrimary(): Promise<void> {
    const ok = await controlPrimaryRedirector.triggerUrgentRedirect('composer_manual_btn');
    if (ok) { composerError = null; composerPrimaryUnreachable = false; }
    else if (isControlOnlyHost()) routerStore.openPairGuide();
  }

  async function handleSubmit(explicitMode?: MessageDeliveryMode): Promise<void> {
    if (!canSubmit || !currentVendor) return;
    const spilled = up.spillLongTextToAttachment(props.convId, draftText);
    if (spilled.error) return void (composerError = spilled.error);
    void voiceBtnRef?.stopRecording({ discardPending: true });
    await sendPayloadText(spilled.text, true, cs.resolveComposerDeliveryMode(isStreamingConv, supportsSteer, explicitMode, isBotBusyOtherConv));
  }

  function handleKeyDown(ev: KeyboardEvent): void {
    if (ev.isComposing || autosize?.isComposing) return;
    if (showMentionMenu) {
      const m = resolveMentionMenuKeyDown(ev.key, mentionCandidates.length, safeMentionIndex);
      if (m.handled) {
        ev.preventDefault();
        if (m.nextIndex !== undefined) mentionIndex = m.nextIndex;
        if (m.pickIndex !== undefined && mentionCandidates[m.pickIndex]) pickMention(mentionCandidates[m.pickIndex]!);
        if (m.dismiss) mentionDismissedConvId = props.convId;
        return;
      }
    }
    const action = cs.resolveComposerEnterAction(ev, { isStreamingConv, isBotBusyOtherConv, autosizeComposing: autosize?.isComposing });
    if (action === 'submit_queue') { ev.preventDefault(); void handleSubmit('queue'); return; }
    if (action === 'submit_default') { ev.preventDefault(); void handleSubmit(); }
  }

  function syncCaretFromEl(el: HTMLTextAreaElement): void {
    const next = cf.captureTextareaCaret(el);
    caretPos = next?.end ?? el.value.length;
    if (next) lastCaret = next;
  }
  function handleTextareaFocus(ev: FocusEvent): void {
    if (composerHint || voiceError) voiceFb.clearAll();
    syncCaretFromEl(ev.currentTarget as HTMLTextAreaElement);
    autosize?.syncHeight();
  }
  $effect(() => {
    const active = openPopover;
    if (active === null) return;
    return attachPopoverDismiss({ id: `composer-${active}`, getInsideElements: () => [active === 'model' ? modelAnchorEl : permAnchorEl], onClose: () => (openPopover = null) });
  });
</script>

<div class="bf-cp-wrap">
  <!-- svelte-ignore a11y_click_events_have_key_events, a11y_no_noninteractive_element_interactions -->
  <div class="bf-cp-box" class:is-voice-listening={voiceVisual.phase === 'listening'} class:is-voice-speaking={voiceVisual.phase === 'speaking'} class:is-voice-transcribing={voiceVisual.phase === 'transcribing'} class:is-voice-commit={voiceCommitPulse}
    role="region" aria-label={t('消息发送区')} data-testid="composer-bar" data-voice-phase={voiceVisual.phase}
    onclick={(ev) => { if (composerHint || voiceError) voiceFb.clearAll(); cf.handleComposerBoxClick(ev, textareaEl, Boolean(props.disabled)); }}
    ondragover={(ev) => ev.preventDefault()} ondrop={(ev) => handleTransfer(ev.dataTransfer, ev, true)} onpaste={(ev) => handleTransfer(ev.clipboardData, ev, false)}
  >
    <ComposerErrorBanner composerError={composerError || voiceError} {composerPrimaryUnreachable} {composerHint} {isBotBusyOtherConv} onSwitchPrimary={() => void handleComposerSwitchPrimary()} />
    <ComposerSlashMenu items={slashSuggestions} onPick={pickSlash} />
    <ComposerMentionMenu open={showMentionMenu} items={mentionCandidates} selectedIndex={safeMentionIndex} onPick={pickMention} onHover={(i) => (mentionIndex = i)} />
    <ComposerQuoteBar replyTo={draft.replyTo} quotes={draft.quotes} onClear={() => draftsStore.clearReplyTo(props.convId)} onRemove={(idx) => draftsStore.removeQuote(props.convId, idx)} onJump={props.onJumpToMessage} />
    <ComposerAttachmentsBar items={attachmentViews} convId={props.convId} testId="composer-attachments-bar" onRemove={(id) => (ca.revokeAttachmentPreviewUrl(id), up.clearStreamingUploadFile(id), draftsStore.removeAttachment(props.convId, id))} />
    <textarea bind:this={textareaEl} class="bf-cp-input" rows="2" placeholder={effectivePlaceholder} aria-label={t('消息输入框')} data-testid="composer-textarea"
      spellcheck={prefsStore.spellcheck} value={draftText} disabled={Boolean(props.disabled)}
      oninput={(ev) => {
        if (composerHint || voiceError) voiceFb.clearAll();
        const el = ev.currentTarget as HTMLTextAreaElement;
        draftsStore.setText(props.convId, el.value); syncCaretFromEl(el); mentionDismissedConvId = null;
        autosize?.syncHeight(); autosize?.ensureCaretVisible({ source: 'typing', caretPos });
      }}
      onfocus={handleTextareaFocus}
      onclick={(ev) => syncCaretFromEl(ev.currentTarget as HTMLTextAreaElement)}
      onkeyup={(ev) => syncCaretFromEl(ev.currentTarget as HTMLTextAreaElement)}
      onselect={(ev) => syncCaretFromEl(ev.currentTarget as HTMLTextAreaElement)}
      onkeydown={handleKeyDown}
    ></textarea>
    <div class="bf-cp-bar">
      <div class="bf-cp-grp">
        <ComposerAddContextPopover disabled={Boolean(props.disabled)} {canSendAudio}
          onPickAudioFile={(file) => { composerError = null; if (canSendAudio) void up.addAudioFileToDraft(props.convId, file).then((e) => (composerError = e)); }}
          onAddAttachments={(atts) => void addComposerAttachments(atts)} onInsertPrefix={handleInsertPrefix} />
        <ComposerModelTrigger open={openPopover === 'model'} botId={props.botId} execDeviceId={activeExecDeviceId || undefined} bind:anchorEl={modelAnchorEl}
          {catalog} {currentVendor} selectedVendor={sel.vendor} selectedModel={effectiveModelId} selectedTier={modelPill.tierValue}
          tiers={modelPill.tiers} activeModelLabel={modelPill.modelLabel} activeTierShort={modelPill.tierShort}
          {supportsServiceTier} selectedServiceTier={sel.serviceTier}
          onToggle={() => { openPopover = openPopover === 'model' ? null : 'model'; if (openPopover === 'model' && !catalogStore.hasLiveModels(sel.vendor, activeExecDeviceId || undefined) && !catalogStore.loading) void catalogStore.refreshCatalog(false, activeExecDeviceId || undefined).catch(() => undefined); }}
          onPickModel={handlePickVendorModel} onSelectTier={(tier) => updateSelection('tier', tier)} onSelectServiceTier={(st) => updateSelection('serviceTier', st)} />
        <ComposerTelemetryPill convId={props.convId} vendor={currentVendor?.id ?? sel.vendor} model={effectiveModelId} execDeviceId={activeExecDeviceId || undefined} onCompact={() => void sendPayloadText('/compact', false)} />
        {#if voiceStatusLabel}<span class="bf-cp-voice-status" data-testid="composer-voice-status" aria-live="polite">{voiceStatusLabel}</span>{/if}
      </div>
      <div class="bf-cp-grp">
        <div class="bf-cp-anchor" bind:this={permAnchorEl}>
          <ComposerPermPopover open={openPopover === 'perm'} vendorLabel={currentVendor?.label ?? 'Agent'} modes={currentVendor?.permModes ?? []}
            selectedMode={sel.permMode || currentVendor?.defaultPermMode || ''} defaultMode={currentVendor?.defaultPermMode ?? ''}
            onToggle={() => (openPopover = openPopover === 'perm' ? null : 'perm')} onSelect={(modeId) => updateSelection('permMode', modeId)} />
        </div>
        <ComposerVoiceButton bind:this={voiceBtnRef} convId={props.convId} disabled={Boolean(props.disabled)}
          onBeforeStartRecording={() => { voiceFb.clearAll(); if (textareaEl) syncCaretFromEl(textareaEl); cf.dismissTouchComposerFocus(textareaEl); }}
          getCaretRange={(cid) => (cid === props.convId ? cf.readTextareaCaretRange(textareaEl, lastCaret) : null)}
          onNativeCaretChange={handleNativeCaretChange} onInsertTranscriptForConv={insertTranscriptForConv}
          onError={(msg) => voiceFb.showError(msg)} onHint={(msg) => voiceFb.showHint(msg)} onVoiceStateChange={handleVoiceStateChange} />
        <ComposerActionCluster convId={props.convId} botId={props.botId} {showQueueBtn} {showSendBtn} {showStopBtn} {isStreamingConv} {isBotBusyOtherConv} {hasDraftInput} {supportsSteer} {canSubmit} onQueue={() => void handleSubmit('queue')} onSend={() => void handleSubmit()} onStopTurn={props.onStopTurn} />
      </div>
    </div>
  </div>
</div>
