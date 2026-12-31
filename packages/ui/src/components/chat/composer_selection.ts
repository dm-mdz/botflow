import type { VendorId, VendorPermMode } from '@botflow/core/protocol';
import { resolveMatchingCatalogModel } from '../../lib/model_display';
import { catalogStore } from '../../bindings/catalog.svelte';
import type { MessageDeliveryMode } from '../../bindings/chat_normalizers';
import type { BotPresenceEntry } from '../../bindings/presence.svelte';
import type { TurnStreamState } from '../../bindings/stream.svelte';
import type { ComposerSendPayload } from './composer_attachments';
import { createTransientVoiceHintTimer } from './voice_session_controller';
import {
  extractEmbeddedModelTier,
  formatReasoningTierLabel,
  modelHasEmbeddedTier,
  normalizeModelTierSelection,
  resolveComposerModelPill,
  resolveModelTierOptions,
  type ExtractedModelTier,
  type ResolvedModelTierOptions,
} from './composer_model_tier';

export {
  extractEmbeddedModelTier,
  formatReasoningTierLabel,
  modelHasEmbeddedTier,
  normalizeModelTierSelection,
  resolveComposerModelPill,
  resolveModelTierOptions,
  type ExtractedModelTier,
  type ResolvedModelTierOptions,
};

export type CodexServiceTier = '' | 'default' | 'fast' | 'flex';

export interface ComposerVendorCapability {
  readonly id: VendorId;
  readonly label: string;
  readonly shortLabel: string;
  readonly reserved: boolean;
  readonly exeAvailable: boolean;
  readonly modelsLive: boolean;
  readonly models: readonly string[];
  readonly modelLabels: Readonly<Record<string, string>>;
  readonly defaultModel: string;
  readonly reasoningTiers: readonly string[];
  readonly defaultTier: string;
  readonly permModes: readonly VendorPermMode[];
  readonly defaultPermMode: string;
  readonly supportsFast: boolean;
  readonly supportsSteer?: boolean;
  readonly capAudio: boolean;
}

export interface ComposerVendorChange {
  vendor: VendorId;
  model: string;
  tier: string;
  permMode: string;
  serviceTier?: CodexServiceTier;
}

export interface ComposerBarProps {
  convId: number;
  botId?: number;
  execDeviceId?: string;
  replyToMsgId?: number;
  initialVendor?: VendorId;
  initialModel?: string;
  initialTier?: string;
  initialPermMode?: string;
  initialServiceTier?: CodexServiceTier;
  remoteExecution?: boolean;
  vendors?: readonly ComposerVendorCapability[];
  disabled?: boolean;
  placeholder?: string;
  onSent?: () => void;
  onSend?: (payload: ComposerSendPayload) => boolean | void | Promise<boolean | void>;
  onStopTurn?: () => void | Promise<void>;
  onVendorChange?: (sel: ComposerVendorChange) => boolean | void | Promise<boolean | void>;
  onOpenAccountSettings?: () => void;
  onJumpToMessage?: (msgId: number) => void;
}

export interface ComposerSelectionState {
  vendor: VendorId;
  model: string;
  tier: string;
  permMode: string;
  serviceTier: CodexServiceTier;
  customModel: boolean;
}

/**
 * Builds the live composer vendor catalog strictly from P3 `catalogStore`,
 * optionally scoped to a Bot's `execDeviceId` (BF-658-FE).
 */
export function buildLiveVendorCatalog(execDeviceId?: string | null): ComposerVendorCapability[] {
  return catalogStore.buildLiveVendorCatalogForDevice(execDeviceId);
}

const ACTIVE_COMPOSER_PRESENCE_STATES = new Set([
  'STARTING',
  'THINKING',
  'TOOL_CALLING',
  'STREAMING',
]);

const TERMINAL_OR_WAITING_PRESENCE_STATES = new Set([
  'IDLE',
  'WAITING_USER',
  'ERROR',
  'PAUSED',
  'OFFLINE',
]);

/**
 * BF-518 (QA-W1-11): Determines whether the active conversation is genuinely streaming
 * so ComposerBar placeholder / steer UI immediately reverts on stop/cancel or return to IDLE.
 */
export function isComposerConvStreaming(opts: {
  convId: number;
  streamState: TurnStreamState | null;
  presenceEntry: BotPresenceEntry | null;
  activeBotStreamConvId?: number;
}): boolean {
  const { convId, streamState, presenceEntry, activeBotStreamConvId = 0 } = opts;
  const knownOtherStreamConv = activeBotStreamConvId > 0 && activeBotStreamConvId !== convId;
  // Addendum #4 (P1): Remote Follower presence often omits canStop (false / activeTurnId=0)
  // while actively THINKING/TOOL_CALLING/STREAMING/STARTING — treat active state as streaming
  // unless an authoritative stream conv index already pins this bot to a different conversation.
  const presenceRunningHere = Boolean(
    presenceEntry &&
      ACTIVE_COMPOSER_PRESENCE_STATES.has(presenceEntry.state) &&
      (presenceEntry.activeConvId === convId ||
        ((!presenceEntry.activeConvId || presenceEntry.activeConvId <= 0) && !knownOtherStreamConv)),
  );
  if (presenceRunningHere) return true;

  if (!streamState?.active) return false;
  if (streamState.phase === 'cancelling') return false;

  if (
    presenceEntry &&
    presenceEntry.presenceSeq > 0 &&
    TERMINAL_OR_WAITING_PRESENCE_STATES.has(presenceEntry.state) &&
    !streamState.optimistic
  ) {
    return false;
  }
  return true;
}

export function isComposerBotBusyOtherConv(
  presenceEntry: BotPresenceEntry | null,
  convId: number,
  activeBotStreamConvId = 0,
): boolean {
  if (activeBotStreamConvId > 0 && activeBotStreamConvId !== convId) return true;
  if (!presenceEntry || !ACTIVE_COMPOSER_PRESENCE_STATES.has(presenceEntry.state)) return false;
  if (presenceEntry.activeConvId && presenceEntry.activeConvId > 0) {
    return presenceEntry.activeConvId !== convId;
  }
  return true;
}

export function resolveComposerDeliveryMode(
  isBusy: boolean,
  supportsSteer: boolean,
  explicit?: MessageDeliveryMode,
  isBusyOtherConv = false,
): MessageDeliveryMode | undefined {
  if (explicit) return explicit;
  if (isBusyOtherConv) return 'interrupt';
  if (!isBusy) return undefined;
  return supportsSteer ? 'steer' : 'auto';
}

export type ComposerEnterAction = 'none' | 'submit_default' | 'submit_queue';

export function resolveComposerEnterAction(
  ev: Pick<KeyboardEvent, 'key' | 'altKey' | 'shiftKey' | 'ctrlKey' | 'metaKey' | 'isComposing'>,
  state: {
    isStreamingConv: boolean;
    isBotBusyOtherConv: boolean;
    autosizeComposing?: boolean;
  },
): ComposerEnterAction {
  if (ev.isComposing || state.autosizeComposing) return 'none';
  if (ev.key !== 'Enter') return 'none';
  if (ev.altKey && !ev.shiftKey && !ev.ctrlKey && !ev.metaKey) {
    return state.isStreamingConv || state.isBotBusyOtherConv
      ? 'submit_queue'
      : 'submit_default';
  }
  if (!ev.shiftKey || ev.ctrlKey || ev.metaKey) {
    return 'submit_default';
  }
  return 'none';
}

export function normalizeComposerServiceTier(
  vendor: VendorId,
  raw: string | undefined,
): CodexServiceTier {
  if (vendor !== 'codex') return '';
  if (raw === 'fast' || raw === 'flex' || raw === 'default') return raw;
  return '';
}

export function createInitialComposerSelection(
  props: ComposerBarProps,
  fallbackVendor?: VendorId,
  fallbackModel?: string,
  fallbackTier?: string,
  fallbackPermMode?: string,
): ComposerSelectionState {
  const vendor = props.initialVendor ?? fallbackVendor ?? 'agy';
  return {
    vendor,
    model: props.initialModel ?? fallbackModel ?? '',
    tier: props.initialTier ?? fallbackTier ?? '',
    permMode: props.initialPermMode ?? fallbackPermMode ?? '',
    serviceTier: normalizeComposerServiceTier(vendor, props.initialServiceTier),
    customModel: false,
  };
}

export function buildComposerSyncKey(
  convId: number,
  vendor: VendorId,
  model: string,
  tier: string,
  permMode: string,
  serviceTier: string,
  remoteExecution: boolean,
): string {
  return `${convId}|${vendor}|${model}|${tier}|${permMode}|${serviceTier}|${remoteExecution ? '1' : '0'}`;
}

export function reconcileComposerSelection(opts: {
  syncChanged: boolean;
  initialVendor: VendorId;
  initialModel: string;
  initialTier: string;
  initialPermMode: string;
  initialServiceTier?: CodexServiceTier;
  cur: ComposerSelectionState;
  catalog: readonly ComposerVendorCapability[];
}): ComposerSelectionState {
  let { vendor, model, tier, permMode, serviceTier, customModel } = opts.cur;
  if (opts.syncChanged) {
    vendor = opts.initialVendor;
    const initMeta = opts.catalog.find((v) => v.id === opts.initialVendor);
    if (opts.initialModel) {
      const matchedInit = resolveMatchingCatalogModel(opts.initialModel, initMeta?.models);
      model = matchedInit ?? opts.initialModel;
      customModel = Boolean(initMeta && initMeta.models.length > 0 && !matchedInit);
    } else {
      model = '';
      customModel = false;
    }
    if (opts.initialTier) tier = opts.initialTier;
    if (opts.initialPermMode) permMode = opts.initialPermMode;
    serviceTier = normalizeComposerServiceTier(vendor, opts.initialServiceTier);
  }
  const tv = opts.catalog.find((v) => v.id === vendor) ?? opts.catalog[0] ?? null;
  if (tv) {
    if (model) {
      const matched = resolveMatchingCatalogModel(model, tv.models);
      if (matched) {
        model = matched;
        customModel = false;
      } else if (!customModel && tv.models.length > 0 && tv.defaultModel) {
        model = tv.defaultModel;
      }
    } else if (!customModel && tv.defaultModel) {
      model = tv.defaultModel;
    }
    if (tv.reasoningTiers.length > 0 && !tv.reasoningTiers.includes(tier)) {
      tier = tv.defaultTier;
    }
    const validModes = tv.permModes ?? [];
    if (validModes.length > 0 && !validModes.some((m) => m.id === permMode)) {
      permMode = tv.defaultPermMode ?? validModes[0]!.id;
    }
  }
  serviceTier = normalizeComposerServiceTier(vendor, serviceTier);
  return { vendor, model, tier, permMode, serviceTier, customModel };
}

export function applyComposerSelection(opts: {
  kind: 'vendor' | 'model' | 'tier' | 'custom' | 'permMode' | 'serviceTier';
  val: string;
  cur: ComposerSelectionState;
  currentVendor: ComposerVendorCapability | null;
  catalog: readonly ComposerVendorCapability[];
}): ComposerSelectionState | null {
  if (opts.kind === 'vendor') {
    const found = opts.catalog.find((v) => v.id === opts.val);
    if (!found) return null;
    const norm = normalizeModelTierSelection({
      vendor: found.id,
      model: found.defaultModel,
      tier: found.defaultTier,
      changed: 'vendor',
      meta: found,
    });
    return {
      vendor: found.id,
      model: norm.model,
      tier: norm.tier,
      permMode: found.defaultPermMode ?? found.permModes?.[0]?.id ?? 'default',
      serviceTier: found.id === 'codex' ? opts.cur.serviceTier : '',
      customModel: false,
    };
  }
  if (opts.kind === 'tier') {
    const norm = normalizeModelTierSelection({
      vendor: opts.cur.vendor,
      model: opts.cur.model,
      tier: opts.val,
      changed: 'tier',
      meta: opts.currentVendor,
    });
    return { ...opts.cur, model: norm.model, tier: norm.tier };
  }
  if (opts.kind === 'permMode') return { ...opts.cur, permMode: opts.val };
  if (opts.kind === 'serviceTier') {
    return {
      ...opts.cur,
      serviceTier: normalizeComposerServiceTier(opts.cur.vendor, opts.val),
    };
  }
  const norm = normalizeModelTierSelection({
    vendor: opts.cur.vendor,
    model: opts.val,
    tier: opts.cur.tier,
    changed: 'model',
    meta: opts.currentVendor,
  });
  return {
    ...opts.cur,
    model: norm.model,
    tier: norm.tier,
    customModel:
      opts.kind === 'custom' ||
      Boolean(
        opts.currentVendor &&
          opts.currentVendor.models.length > 0 &&
          !opts.currentVendor.models.includes(norm.model),
      ),
  };
}

export function deriveComposerSelection(opts: {
  props: ComposerBarProps;
  botVendor?: VendorId;
  botModel?: string;
  botTier?: string;
  botPermMode?: string;
  manualOverride: { syncKey: string; state: ComposerSelectionState } | null;
  catalog: readonly ComposerVendorCapability[];
}): { syncKey: string; sel: ComposerSelectionState } {
  const initVendor = opts.props.initialVendor ?? opts.botVendor ?? 'agy';
  const initModel = opts.props.initialModel ?? opts.botModel ?? '';
  const initTier = opts.props.initialTier ?? opts.botTier ?? '';
  const initPerm = opts.props.initialPermMode ?? opts.botPermMode ?? '';
  const initSvc = opts.props.initialServiceTier ?? '';
  const syncKey = buildComposerSyncKey(
    opts.props.convId,
    initVendor,
    initModel,
    initTier,
    initPerm,
    initSvc,
    Boolean(opts.props.remoteExecution),
  );
  const manualState =
    opts.manualOverride !== null && opts.manualOverride.syncKey === syncKey
      ? opts.manualOverride.state
      : null;
  const seed =
    manualState ??
    createInitialComposerSelection(
      opts.props,
      opts.botVendor,
      opts.botModel,
      opts.botTier,
      opts.botPermMode,
    );
  const sel = reconcileComposerSelection({
    syncChanged: manualState === null,
    initialVendor: initVendor,
    initialModel: initModel,
    initialTier: initTier,
    initialPermMode: initPerm,
    initialServiceTier: initSvc,
    cur: seed,
    catalog: opts.catalog,
  });
  return { syncKey, sel };
}

export interface ComposerVoiceFeedbackController {
  showHint(msg: string | null): void;
  clearHint(): void;
  showError(msg: string | null): void;
  clearError(): void;
  clearAll(): void;
}

export function createComposerVoiceFeedbackController(opts: {
  onHintChange: (msg: string | null) => void;
  onErrorChange: (msg: string | null) => void;
  hintMs?: number;
  errorMs?: number;
}): ComposerVoiceFeedbackController {
  const hTimer = createTransientVoiceHintTimer(opts.hintMs ?? 3500);
  const eTimer = createTransientVoiceHintTimer(opts.errorMs ?? 3800);
  const clearHint = (): void => { hTimer.clear(); opts.onHintChange(null); };
  const clearError = (): void => { eTimer.clear(); opts.onErrorChange(null); };
  return {
    clearHint,
    clearError,
    clearAll: () => { clearHint(); clearError(); },
    showHint: (msg) => {
      clearHint();
      if (!msg) return;
      opts.onHintChange(msg);
      hTimer.schedule(() => opts.onHintChange(null));
    },
    showError: (msg) => {
      clearError();
      if (!msg) return;
      opts.onErrorChange(msg);
      eTimer.schedule(() => opts.onErrorChange(null));
    },
  };
}
