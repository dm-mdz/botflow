<script lang="ts">
  import './composer-bar.css';
  import './composer-bar-popovers.css';
  import { tick, untrack } from 'svelte';
  import type { VendorId } from '../../gen/vendors.gen';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import * as mt from '../../lib/model-tiers';
  import { isControlOnlyHost } from '../../rpc/host_bridge';
  import { catalogStore } from '../../stores/catalog.svelte';
  import { chatStore, type MessageDeliveryMode } from '../../stores/chat.svelte';
  import { clusterStore } from '../../stores/cluster.svelte';
  import { controlPrimaryRedirector } from '../../stores/control_primary_redirector.svelte';
  import { draftsStore } from '../../stores/drafts.svelte';
  import { overlayGate } from '../../stores/overlay_gate.svelte';
  import { prefsStore } from '../../stores/prefs.svelte';
  import { presenceStore } from '../../stores/presence.svelte';
  import { routerStore } from '../../stores/router.svelte';
  import { streamStore } from '../../stores/stream.svelte';
  import { workspaceStore, type BotItem } from '../../stores/workspace.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import { attachPopoverDismiss } from '../common/popover-dismiss';
  import ComposerAddContextPopover from './ComposerAddContextPopover.svelte';
  import ComposerAttachmentsBar from './ComposerAttachmentsBar.svelte';
  import ComposerMentionMenu from './ComposerMentionMenu.svelte';
  import ComposerModelTrigger from './ComposerModelTrigger.svelte';
  import ComposerPermPopover from './ComposerPermPopover.svelte';
  import ComposerQuoteBar from './ComposerQuoteBar.svelte';
  import ComposerSlashMenu from './ComposerSlashMenu.svelte';
  import ComposerStopButton from './ComposerStopButton.svelte';
  import ComposerTelemetryPill from './ComposerTelemetryPill.svelte';
  import ComposerVoiceButton from './ComposerVoiceButton.svelte';
  import * as up from './attachment-uploader';
  import * as act from './chat-actions';
  import * as ca from './composer-attachments';
  import {
    createComposerAutosize,
    type ComposerAutosizeHandle,
  } from './composer-autosize';
  import * as cf from './composer-focus';
  import * as cs from './composer-selection';
  import * as csend from './composer-send';
  import type { VoiceVisualState } from './voice-wave-meter';

  const IDLE_VOICE: VoiceVisualState = { phase: 'idle', recording: false, inFlight: 0, commitSeq: 0 };

  let props: cs.ComposerBarProps = $props();
  const bot = $derived(props.botId ? (workspaceStore.getBot(props.botId) ?? null) : null);
  let sel = $state(untrack(() => cs.createInitialComposerSelection(props, bot?.vendor, bot?.model, bot?.reasoningTier, bot?.permMode)));
  let sending = $state(false);
  let composerError = $state<string | null>(null);
  let composerPrimaryUnreachable = $state(false);
  let composerHint = $state<string | null>(null);
  let openPopover = $state<'model' | 'perm' | null>(null);
  let modelAnchorEl: HTMLDivElement | undefined = $state();
  let permAnchorEl: HTMLDivElement | undefined = $state();
  let textareaEl: HTMLTextAreaElement | undefined = $state();
  let voiceBtnRef = $state<{ stopRecording: (opts?: { discardPending?: boolean }) => Promise<void> } | undefined>(undefined);
  let voiceVisual = $state<VoiceVisualState>(IDLE_VOICE);
  let voiceCommitPulse = $state(false);
  let caretPos = $state(0);
  let mentionDismissed = $state(false);
  let mentionIndex = $state(0);

  let lastSyncKey = '', lastDraftScrollConvId: number | null = null, prevOverlayCount = 0, selCommitSeq = 0;
  let lastVoiceConvId: number = untrack(() => props.convId);
  let voiceCommitTimer: ReturnType<typeof setTimeout> | null = null;
  let autosize: ComposerAutosizeHandle | null = null;

  const activeExecDeviceId = $derived((props.execDeviceId ?? bot?.execDeviceId ?? '').trim());
  const catalog = $derived<readonly cs.ComposerVendorCapability[]>(
    props.vendors ?? cs.buildLiveVendorCatalog(activeExecDeviceId || undefined),
  );
  const currentVendor = $derived(catalog.find((v) => v.id === sel.vendor) ?? catalog[0] ?? null);
  const isReservedVendor = $derived(currentVendor?.reserved === true);
  const canSendAudio = $derived(currentVendor?.capAudio === true);
  const supportsSteer = $derived(
    currentVendor?.supportsSteer ?? catalogStore.supportsSteer(currentVendor?.id ?? sel.vendor, activeExecDeviceId || undefined),
  );

  const draft = $derived(draftsStore.get(props.convId));
  const draftText = $derived(draft.text);
  const attachmentViews = $derived(act.buildDraftAttachmentViews(draft.attachments));
  const hasDraftInput = $derived(draftText.trim().length > 0 || draft.attachments.length > 0);
  const streamState = $derived(streamStore.get(props.convId));
  const presenceEntry = $derived(props.botId ? presenceStore.get(props.botId) : null);
  const isStreamingConv = $derived(cs.isComposerConvStreaming({ convId: props.convId, streamState, presenceEntry }));
  const isBotBusyOtherConv = $derived(!isStreamingConv && cs.isComposerBotBusyOtherConv(presenceEntry, props.convId));
  const showStopBtn = $derived(isStreamingConv && !hasDraftInput);
  const showQueueBtn = $derived((isStreamingConv || isBotBusyOtherConv) && hasDraftInput);
  const showSendBtn = $derived(!isStreamingConv || hasDraftInput);
  const effectivePlaceholder = $derived(
    props.placeholder ??
      (isStreamingConv
        ? supportsSteer
          ? t('输入补充指示，Enter 立即插队介入，Alt+Enter 本轮后排队…')
          : t('Bot 运行中，Enter 直接发送（安全打断），Alt+Enter 本轮后排队…')
        : isBotBusyOtherConv
          ? t('Bot 在其他会话运行中，Enter 直接发送打断，Alt+Enter 排队等待…')
          : t('输入消息，Enter 发送，Shift+Enter 换行…')),
  );
  const canSubmit = $derived(!props.disabled && !sending && !isReservedVendor && currentVendor !== null && hasDraftInput);
  const voiceStatusLabel = $derived(
    voiceVisual.phase === 'transcribing' ? t('听写中…') : voiceVisual.phase === 'speaking' ? t('正在收音…') : voiceVisual.phase === 'listening' ? t('聆听中…') : '',
  );

  const effectiveModelId = $derived(sel.model || currentVendor?.defaultModel || '');
  const currentVendorBases = $derived(
    currentVendor
      ? mt.aggregateBaseModels({
          vendorId: currentVendor.id, models: currentVendor.models, modelLabels: currentVendor.modelLabels,
          vendorTiers: currentVendor.reasoningTiers, defaultTier: currentVendor.defaultTier,
        })
      : [],
  );
  const activeBaseModel = $derived(mt.findBaseModelForId(currentVendorBases, effectiveModelId));
  const modelPill = $derived(
    cs.resolveComposerModelPill({
      vendor: sel.vendor, effectiveModelId, tier: sel.tier, currentVendor, activeBaseModel, fallbackSelectLabel: t('选择模型'),
    }),
  );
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
  const isOverlayOpen = () => overlayGate.count > 0 || routerStore.notificationsOpen || cf.hasOpenOverlaySurface();

  $effect(() => { void chatStore.loadSlashCommands(routerStore.projId || bot?.projId || workspaceStore.projects[0]?.id || 1, props.convId, props.botId ?? 0); });
  $effect(() => { if (slashSuggestions.length > 0) return overlayGate.acquire('composer-slash-menu'); });
  $effect(() => { if (mentionIndex >= mentionCandidates.length) mentionIndex = 0; });

  $effect(() => {
    const el = textareaEl;
    if (!el) return;
    const handle = createComposerAutosize(el);
    autosize = handle;
    handle.syncHeight();
    return () => { handle.destroy(); if (autosize === handle) autosize = null; };
  });

  $effect(() => { void draftText; void tick().then(() => autosize?.syncHeight()); });

  $effect(() => {
    const cid = props.convId;
    if (cid === lastVoiceConvId) return;
    lastVoiceConvId = cid;
    voiceVisual = IDLE_VOICE;
    voiceCommitPulse = false;
    if (voiceCommitTimer) { clearTimeout(voiceCommitTimer); voiceCommitTimer = null; }
    autosize?.resetScrollLock();
    mentionDismissed = false;
  });

  $effect(() => {
    const initVendor = props.initialVendor ?? bot?.vendor ?? 'agy', initModel = props.initialModel ?? bot?.model ?? '';
    const initTier = props.initialTier ?? bot?.reasoningTier ?? '', initPerm = props.initialPermMode ?? bot?.permMode ?? '';
    const initSvc = props.initialServiceTier ?? '';
    const syncKey = cs.buildComposerSyncKey(props.convId, initVendor, initModel, initTier, initPerm, initSvc, Boolean(props.remoteExecution));
    const cat = catalog;
    untrack(() => {
      selCommitSeq += 1;
      sel = cs.reconcileComposerSelection({ syncChanged: syncKey !== lastSyncKey, initialVendor: initVendor, initialModel: initModel, initialTier: initTier, initialPermMode: initPerm, initialServiceTier: initSvc, cur: sel, catalog: cat });
      lastSyncKey = syncKey;
    });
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
    return () => { detachType(); detachFocus(); if (voiceCommitTimer) { clearTimeout(voiceCommitTimer); voiceCommitTimer = null; } };
  });

  function commitSelection(next: cs.ComposerSelectionState, prev: cs.ComposerSelectionState): void {
    const seq = ++selCommitSeq;
    csend.commitComposerModelSelection({ convId: props.convId, bot, next, prev, onVendorChange: props.onVendorChange, setSelection: (v) => { if (seq === selCommitSeq) sel = v; }, setError: (m) => (composerError = m) });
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

  function handleInsertPrefix(prefix: '@' | '/'): void {
    const next = `${draftText}${draftText.length > 0 && !/\s$/.test(draftText) ? ' ' : ''}${prefix}`;
    draftsStore.setText(props.convId, next); caretPos = next.length; mentionDismissed = false;
    queueMicrotask(() => {
      textareaEl?.focus(); textareaEl?.setSelectionRange(next.length, next.length);
      autosize?.syncHeight(); autosize?.ensureCaretVisible({ source: 'prefix', caretPos: next.length });
    });
  }

  function pickSlash(name: string): void {
    const replaced = draftText.replace(/(^|\s)\/[a-zA-Z0-9_-]*$/, `$1/${name} `);
    draftsStore.setText(props.convId, replaced); caretPos = replaced.length;
    queueMicrotask(() => textareaEl?.focus());
  }

  function pickMention(picked: BotItem): void {
    if (!mentionMatch) return;
    const { next, caretPos: nextPos } = cf.replaceMentionQuery(draftText, mentionMatch, picked.name);
    draftsStore.setText(props.convId, next); caretPos = nextPos; mentionDismissed = false; mentionIndex = 0;
    queueMicrotask(() => {
      textareaEl?.focus();
      try { textareaEl?.setSelectionRange(nextPos, nextPos); } catch { /* ignore */ }
      autosize?.syncHeight(); autosize?.ensureCaretVisible({ source: 'prefix', caretPos: nextPos });
    });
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
      if (res.hint) composerHint = res.hint;
      void tick().then(() => { autosize?.syncHeight(); autosize?.ensureCaretVisible({ source: 'paste' }); });
    }
  }

  function handleVoiceStateChange(next: VoiceVisualState): void {
    const committed = next.commitSeq > voiceVisual.commitSeq;
    voiceVisual = next;
    if (committed) {
      voiceCommitPulse = true;
      if (voiceCommitTimer) clearTimeout(voiceCommitTimer);
      voiceCommitTimer = setTimeout(() => { voiceCommitPulse = false; voiceCommitTimer = null; }, 180);
    }
  }

  function insertTranscriptForConv(targetConvId: number, text: string): void {
    const applyNow = (chunk: string) => cf.applyTranscriptForConv({
      targetConvId, currentConvId: props.convId, text: chunk,
      getDraftText: (cid) => draftsStore.get(cid).text, setDraftText: (cid, val) => draftsStore.setText(cid, val),
      getTextarea: () => (props.convId === targetConvId ? textareaEl : undefined), isOverlayOpen,
      afterTick: (fn) => void tick().then(fn),
      onAfterApply: (pos) => { caretPos = pos; autosize?.syncHeight(); autosize?.ensureCaretVisible({ source: 'voice', caretPos: pos }); },
    });
    if (targetConvId === props.convId && autosize) autosize.enqueueOrApplyVoice(text, applyNow);
    else applyNow(text);
  }

  async function sendPayloadText(submitText: string, clearDraft: boolean, deliveryMode?: MessageDeliveryMode): Promise<void> {
    if (!currentVendor || sending || props.disabled || isReservedVendor) return;
    [sending, openPopover, composerError, composerHint] = [true, null, null, null];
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
    if (ok) {
      composerError = null;
      composerPrimaryUnreachable = false;
    } else if (isControlOnlyHost()) {
      routerStore.openPairGuide();
    }
  }

  async function handleSubmit(explicitMode?: MessageDeliveryMode): Promise<void> {
    if (!canSubmit || !currentVendor) return;
    const spilled = up.spillLongTextToAttachment(props.convId, draftText);
    if (spilled.error) return void (composerError = spilled.error);
    void voiceBtnRef?.stopRecording({ discardPending: true });
    await sendPayloadText(
      spilled.text,
      true,
      cs.resolveComposerDeliveryMode(isStreamingConv, supportsSteer, explicitMode, isBotBusyOtherConv),
    );
  }

  function handleKeyDown(ev: KeyboardEvent): void {
    if (ev.isComposing || autosize?.isComposing) return;
    if (showMentionMenu) {
      if (ev.key === 'ArrowDown') { ev.preventDefault(); mentionIndex = (mentionIndex + 1) % mentionCandidates.length; return; }
      if (ev.key === 'ArrowUp') { ev.preventDefault(); mentionIndex = (mentionIndex - 1 + mentionCandidates.length) % mentionCandidates.length; return; }
      if (ev.key === 'Enter' || ev.key === 'Tab') { ev.preventDefault(); const pick = mentionCandidates[mentionIndex]; if (pick) pickMention(pick); return; }
      if (ev.key === 'Escape') { ev.preventDefault(); mentionDismissed = true; return; }
    }
    const action = cs.resolveComposerEnterAction(ev, {
      isStreamingConv,
      isBotBusyOtherConv,
      autosizeComposing: autosize?.isComposing,
    });
    if (action === 'submit_queue') { ev.preventDefault(); void handleSubmit('queue'); return; }
    if (action === 'submit_default') { ev.preventDefault(); void handleSubmit(); }
  }

  function syncCaretFromEl(el: HTMLTextAreaElement): void { caretPos = el.selectionEnd ?? el.value.length; }

  $effect(() => {
    const active = openPopover;
    if (active === null) return;
    return attachPopoverDismiss({ id: `composer-${active}`, getInsideElements: () => [active === 'model' ? modelAnchorEl : permAnchorEl], onClose: () => (openPopover = null) });
  });
</script>

<div class="bf-cp-wrap">
  <!-- svelte-ignore a11y_click_events_have_key_events, a11y_no_noninteractive_element_interactions -->
  <div
    class="bf-cp-box"
    class:is-voice-listening={voiceVisual.phase === 'listening'}
    class:is-voice-speaking={voiceVisual.phase === 'speaking'}
    class:is-voice-transcribing={voiceVisual.phase === 'transcribing'}
    class:is-voice-commit={voiceCommitPulse}
    role="region" aria-label={t('消息发送区')} data-testid="composer-bar" data-voice-phase={voiceVisual.phase}
    onclick={(ev) => cf.handleComposerBoxClick(ev, textareaEl, Boolean(props.disabled))}
    ondragover={(ev) => ev.preventDefault()}
    ondrop={(ev) => handleTransfer(ev.dataTransfer, ev, true)}
    onpaste={(ev) => handleTransfer(ev.clipboardData, ev, false)}
  >
    {#if composerError}
      <div class="bf-cp-err" role="alert">
        <span>{composerError}</span>
        {#if composerPrimaryUnreachable}
          <span class="bf-cp-err-acts">
            {#if isControlOnlyHost()}
              <button type="button" class="bf-cp-err-btn" data-testid="composer-switch-primary-btn" onclick={() => void handleComposerSwitchPrimary()}>
                {t('切回主设备')}
              </button>
            {:else}
              <button type="button" class="bf-cp-err-btn" data-testid="composer-resync-primary-btn" onclick={() => void clusterStore.refreshCluster()}>
                {t('重新同步')}
              </button>
            {/if}
            <button type="button" class="bf-cp-err-btn" data-testid="composer-open-primary-settings-btn" onclick={() => routerStore.openSettings('devices')}>
              {t('主设备管理')}
            </button>
          </span>
        {/if}
      </div>
    {:else if composerHint}<div class="bf-cp-hint" role="status">{composerHint}</div>
    {:else if isBotBusyOtherConv}<div class="bf-cp-hint" role="status" data-testid="composer-busy-other-conv-hint">{isEn() ? 'Bot is busy in another conversation — queue or send to interrupt' : '当前 Bot 正在其他会话中执行，可排队等待或直接发送打断'}</div>{/if}

    <ComposerSlashMenu items={slashSuggestions} onPick={pickSlash} />
    <ComposerMentionMenu open={showMentionMenu} items={mentionCandidates} selectedIndex={mentionIndex} onPick={pickMention} onHover={(i) => (mentionIndex = i)} />
    <ComposerQuoteBar
      replyTo={draft.replyTo}
      quotes={draft.quotes}
      onClear={() => draftsStore.clearReplyTo(props.convId)}
      onRemove={(idx) => draftsStore.removeQuote(props.convId, idx)}
      onJump={props.onJumpToMessage}
    />
    <ComposerAttachmentsBar items={attachmentViews} convId={props.convId} testId="composer-attachments-bar"
      onRemove={(id) => (ca.revokeAttachmentPreviewUrl(id), up.clearStreamingUploadFile(id), draftsStore.removeAttachment(props.convId, id))} />
    <textarea
      bind:this={textareaEl}
      class="bf-cp-input" rows="2" placeholder={effectivePlaceholder} aria-label={t('消息输入框')} data-testid="composer-textarea"
      spellcheck={prefsStore.spellcheck} value={draftText} disabled={Boolean(props.disabled)}
      oninput={(ev) => {
        const el = ev.currentTarget as HTMLTextAreaElement;
        draftsStore.setText(props.convId, el.value); syncCaretFromEl(el); mentionDismissed = false;
        autosize?.syncHeight(); autosize?.ensureCaretVisible({ source: 'typing', caretPos });
      }}
      onclick={(ev) => syncCaretFromEl(ev.currentTarget as HTMLTextAreaElement)}
      onkeyup={(ev) => syncCaretFromEl(ev.currentTarget as HTMLTextAreaElement)}
      onkeydown={handleKeyDown}
    ></textarea>
    <div class="bf-cp-bar">
      <div class="bf-cp-grp">
        <ComposerAddContextPopover disabled={Boolean(props.disabled)} {canSendAudio}
          onPickAudioFile={(file) => { composerError = null; if (canSendAudio) void up.addAudioFileToDraft(props.convId, file).then((e) => (composerError = e)); }}
          onAddAttachments={(atts) => void addComposerAttachments(atts)} onInsertPrefix={handleInsertPrefix} />
        <ComposerModelTrigger open={openPopover === 'model'} botId={props.botId} execDeviceId={activeExecDeviceId || undefined} bind:anchorEl={modelAnchorEl}
          {catalog} {currentVendor} selectedVendor={sel.vendor} selectedModel={sel.model} selectedTier={modelPill.tierValue}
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
          onBeforeStartRecording={() => cf.dismissTouchComposerFocus(textareaEl)}
          onInsertTranscriptForConv={insertTranscriptForConv}
          onError={(msg) => (composerError = msg)}
          onHint={(msg) => { composerHint = msg; }}
          onVoiceStateChange={handleVoiceStateChange} />
        {#if showQueueBtn}
          <button type="button" class="bf-cp-queue"
            aria-label={isBotBusyOtherConv ? (isEn() ? 'Queue message' : '排队等待执行') : t('本轮后排队')}
            data-testid="composer-queue-btn" disabled={!canSubmit} onclick={() => void handleSubmit('queue')}>
            <UiIcon name="corner-down-left" size={16} />
          </button>
        {/if}
        {#if showSendBtn}
          <button type="button" class="bf-cp-send" class:is-steer={(isStreamingConv || isBotBusyOtherConv) && hasDraftInput}
            aria-label={isBotBusyOtherConv ? (isEn() ? 'Send and interrupt other conversation' : '直接发送并打断其他会话') : isStreamingConv ? (supportsSteer ? t('立即插队发送') : t('直接发送')) : t('发送消息')}
            data-testid="composer-send-btn" disabled={!canSubmit} onclick={() => void handleSubmit()}>
            <UiIcon name="arrow-up" size={16} />
          </button>
        {/if}
        {#if showStopBtn}<ComposerStopButton convId={props.convId} botId={props.botId} onStopTurn={props.onStopTurn} />{/if}
      </div>
    </div>
  </div>
</div>
