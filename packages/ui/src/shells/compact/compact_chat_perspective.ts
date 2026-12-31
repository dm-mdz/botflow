import type { VendorId } from '@botflow/core/protocol';
import { formatMediaBridgeOutcome, pickAndUploadNativeMedia, type BridgeNoticeBanner, type MediaPickUploadReceipt, type MobileBridgeResult } from '../../bindings/actions/mobile_bridge_actions';
import { insertVoiceTranscriptIntoDraft, mergeVoiceTextAtCursor } from '../../bindings/actions/voice_rpc_actions';
import type { ChatMessage } from '../../bindings/chat.svelte';
import type { DraftAttachment } from '../../bindings/drafts.svelte';
import { resolveCleanModelLabel } from '../../lib/model_display';
import { aggregateBaseModels, findBaseModelForId, formatThinkingTierPill } from '../../lib/model_tiers';
import { getVendorShortName } from '../../lib/vendor_connection';
import { buildUnifiedBotTimeline, getAttachmentPreviewUrl, inferAttachmentKind, resolveComposerEnterAction, type ChatTimelineMsg, type MsgAttachmentView } from '../../components/chat';

export type PhoneChatPerspectiveId = 'dialog' | 'bot';
export interface PhoneChatPerspectiveOption { readonly id: PhoneChatPerspectiveId; readonly label: string; readonly enLabel: string; }
export const MAX_MOBILE_INLINE_UPLOAD_BYTES = 16 * 1024 * 1024;
export const PERSPECTIVE_LABEL_REVEAL_MS = 1600;
export type MobilePickDeliveryTarget = 'primary_http' | 'inline_base64';

export const PHONE_CHAT_PERSPECTIVES: readonly PhoneChatPerspectiveOption[] = [
  { id: 'dialog', label: '对话视角', enLabel: 'Dialog' },
  { id: 'bot', label: 'Bot 视角', enLabel: 'Bot View' },
];

export function getPhonePerspectiveLabel(id: PhoneChatPerspectiveId, en = false): string {
  const opt = PHONE_CHAT_PERSPECTIVES.find((o) => o.id === id) ?? PHONE_CHAT_PERSPECTIVES[0]!;
  return en ? opt.enLabel : opt.label;
}

export function resolveConfirmedExecutorDeviceId(bot?: { execDeviceId?: string }): string {
  return (bot?.execDeviceId ?? '').trim();
}

export function resolveMobilePickDeliveryTarget(confirmedExecDeviceId: string, connectedPrimaryDeviceId: string): MobilePickDeliveryTarget {
  const execId = confirmedExecDeviceId.trim(), primaryId = connectedPrimaryDeviceId.trim();
  return execId !== '' && primaryId !== '' && execId === primaryId ? 'primary_http' : 'inline_base64';
}

export function syncCompactComposerHeight(el: HTMLTextAreaElement | undefined): void {
  if (!el) return;
  const rawVh = typeof window !== 'undefined' && window.innerHeight > 0 ? window.innerHeight : 900;
  const kbRaw = typeof document !== 'undefined' ? Number.parseFloat(document.documentElement?.style.getPropertyValue('--bf-kb-inset') ?? '') : 0;
  const cap = Math.min(124, Math.max(96, Math.floor(Math.max(200, rawVh - (Number.isFinite(kbRaw) && kbRaw > 0 ? kbRaw : 0)) * 0.3)));
  const w = el.getBoundingClientRect?.().width || el.clientWidth;
  let sh = el.scrollHeight;
  if (w > 0 && typeof document !== 'undefined' && document.body) {
    const p = document.createElement('textarea');
    const cs = typeof window !== 'undefined' ? window.getComputedStyle?.(el) : null;
    p.style.cssText = `position:fixed;top:-9999px;left:-9999px;height:0;min-height:0;max-height:none;visibility:hidden;pointer-events:none;overflow:hidden;box-sizing:border-box;width:${w}px;font-family:${cs?.fontFamily ?? ''};font-size:${cs?.fontSize ?? ''};font-weight:${cs?.fontWeight ?? ''};line-height:${cs?.lineHeight ?? ''};padding:${cs?.paddingTop ?? '0'} ${cs?.paddingRight ?? '0'} ${cs?.paddingBottom ?? '0'} ${cs?.paddingLeft ?? '0'};`;
    document.body.appendChild(p);
    try {
      p.value = el.value;
      if (p.scrollHeight > 0) sh = p.scrollHeight;
    } finally {
      p.remove();
    }
  }
  const nextH = `${Math.max(34, Math.min(cap, sh))}px`, nextOv = sh > cap ? 'auto' : 'hidden';
  if (el.style.height !== nextH) el.style.height = nextH;
  if (el.style.overflowY !== nextOv) el.style.overflowY = nextOv;
}

export function insertCompactPrefixAtCaret(draftText: string, prefix: '@' | '/', start?: number, end?: number): { next: string; caretPos: number } {
  const s = typeof start === 'number' && start >= 0 && start <= draftText.length ? start : draftText.length;
  const e = typeof end === 'number' && end >= s && end <= draftText.length ? end : s;
  const spacer = s > 0 && !/\s$/.test(draftText.slice(0, s)) ? ' ' : '';
  return { next: `${draftText.slice(0, s)}${spacer}${prefix}${draftText.slice(e)}`, caretPos: s + spacer.length + 1 };
}

export function syncCompactCaretAfterTick(getEl: () => HTMLTextAreaElement | undefined, pos: number, textLen: number, afterTick: (fn: () => void) => void): void {
  afterTick(() => {
    const curEl = getEl();
    if (!curEl) return;
    syncCompactComposerHeight(curEl);
    if (document.activeElement === curEl) {
      try {
        curEl.setSelectionRange(pos, pos);
      } catch (err) {
        void err;
      }
    }
    if (pos >= textLen - 1) scrollTextareaToBottomRaf(getEl);
  });
}

export function mergeUnifiedBotMessages(convLists: readonly (readonly ChatMessage[])[]): ChatMessage[] {
  const mapped: ChatTimelineMsg[][] = convLists.map((list) =>
    list.map((m, i) => ({ ...m, key: m.id > 0 ? `m-${m.convId}-${m.id}` : `c-${m.convId}-${m.clientMsgId || i}` })),
  );
  return buildUnifiedBotTimeline(mapped);
}

export function hasAnyStreamingMessage(messages: readonly ChatMessage[]): boolean {
  return messages.some((m) => m.msgStatus === 'streaming' || String(m.status ?? '').toLowerCase() === 'streaming');
}

export function hasActiveTimelineStreaming(messages: readonly (ChatMessage & { streaming?: boolean })[]): boolean {
  return messages.some(
    (m) =>
      Boolean(m.streaming) ||
      m.msgStatus === 'streaming' ||
      String(m.status ?? '').toLowerCase() === 'streaming' ||
      Boolean(m.toolSteps?.some((s) => s.status === 'running')) ||
      Boolean(m.blocks?.some((b) => b.kind === 'tool' && b.status === 'running')),
  );
}

export function buildCompactAttachmentViews(attachments: readonly DraftAttachment[]): MsgAttachmentView[] {
  return attachments.map((att) => {
    const previewUrl = getAttachmentPreviewUrl(att.id) ?? (att.dataBase64 && att.mime.toLowerCase().startsWith('image/') ? `data:${att.mime};base64,${att.dataBase64}` : undefined);
    return {
      id: att.id, name: att.name, mime: att.mime, size: att.sizeBytes, kind: inferAttachmentKind(att.mime, att.name),
      ...(att.localPath ? { path: att.localPath } : {}), ...(att.deliveryMode ? { deliveryMode: att.deliveryMode } : {}),
      ...(att.thumbUrl ? { thumbUrl: att.thumbUrl } : {}), ...(previewUrl ? { previewUrl } : {}),
    };
  });
}

export type CompactComposerKeyAction = 'none' | 'submit_direct' | 'submit_queue';

export function resolveCompactComposerKeyAction(
  ev: Pick<KeyboardEvent, 'key' | 'altKey' | 'shiftKey' | 'ctrlKey' | 'metaKey' | 'isComposing'>,
  state: { isStreamingConv: boolean; isBotBusyOtherConv: boolean },
): CompactComposerKeyAction {
  const action = resolveComposerEnterAction(ev, state);
  if (action === 'submit_queue') return 'submit_queue';
  if (action === 'submit_default') return 'submit_direct';
  return 'none';
}

export async function runCompactComposerMediaPick(opts: {
  kind: 'image' | 'file' | 'audio';
  projId: number;
  bot?: { execDeviceId?: string };
  primaryDeviceId: string;
  en: boolean;
  onPickNativeMedia?: (kind: 'image' | 'file' | 'audio') => Promise<MobileBridgeResult<MediaPickUploadReceipt>>;
}): Promise<{ notice: BridgeNoticeBanner | null; triggerWebFallback: boolean }> {
  const deliveryTarget = resolveMobilePickDeliveryTarget(
    resolveConfirmedExecutorDeviceId(opts.bot),
    opts.primaryDeviceId,
  );
  const fallbackReq = {
    projId: opts.projId,
    accept: opts.kind === 'image' ? 'image' : 'file',
    deliveryTarget,
    ...(deliveryTarget === 'inline_base64' ? { maxInlineBytes: MAX_MOBILE_INLINE_UPLOAD_BYTES } : {}),
  } as Parameters<typeof pickAndUploadNativeMedia>[0];
  const res = opts.onPickNativeMedia
    ? await opts.onPickNativeMedia(opts.kind)
    : await pickAndUploadNativeMedia(fallbackReq);
  return formatMediaBridgeOutcome(res, opts.en);
}

export function applyCompactComposerVoiceTranscript(opts: {
  targetConvId: number;
  currentConvId: number;
  text: string;
  draftText: string;
  lastCaret: { start: number; end: number } | null;
  getTextarea: () => HTMLTextAreaElement | undefined;
  onDraftChange: (val: string) => void;
  onCaretChange?: (start: number, end: number) => void;
  onLastCaret: (caret: { start: number; end: number }) => void;
  afterTick: (fn: () => void) => void;
}): void {
  const clean = opts.text.trim();
  if (!clean) return;
  const isCur = opts.targetConvId === opts.currentConvId;
  const el = opts.getTextarea();
  const start = isCur ? (opts.lastCaret?.start ?? el?.selectionStart ?? opts.draftText.length) : undefined;
  const end = isCur ? (opts.lastCaret?.end ?? el?.selectionEnd ?? start) : undefined;
  const merged = opts.targetConvId > 0
    ? insertVoiceTranscriptIntoDraft({ convId: opts.targetConvId, text: clean, caretStart: start, caretEnd: end })
    : mergeVoiceTextAtCursor(opts.draftText, clean, start, end);
  if (!isCur) return;
  opts.onLastCaret({ start: merged.caretPos, end: merged.caretPos });
  opts.onCaretChange?.(merged.caretPos, merged.caretPos);
  if (opts.targetConvId <= 0) opts.onDraftChange(merged.text);
  syncCompactCaretAfterTick(opts.getTextarea, merged.caretPos, merged.text.length, opts.afterTick);
}

export function scrollTextareaToBottomRaf(getEl: () => HTMLTextAreaElement | undefined): void {
  const sync = (): void => {
    const el = getEl();
    if (el) el.scrollTop = el.scrollHeight;
  };
  sync();
  if (typeof requestAnimationFrame === 'function') requestAnimationFrame(sync);
}

export function formatPhoneModelChip(
  bot?: { model?: string; vendor?: string; reasoningTier?: string },
  vendorMeta?: {
    id?: VendorId; models?: readonly string[]; modelLabels?: Readonly<Record<string, string>>;
    reasoningTiers?: readonly string[]; defaultTier?: string; defaultModel?: string;
  } | null,
): string {
  const vendor = (bot?.vendor || vendorMeta?.id || 'claude') as VendorId;
  const rawModel = (bot?.model || vendorMeta?.defaultModel || '').trim();
  const fallback = getVendorShortName(vendor);
  if (!rawModel) return fallback;
  const bases = vendorMeta?.models?.length
    ? aggregateBaseModels({ vendorId: vendor, models: vendorMeta.models, modelLabels: vendorMeta.modelLabels, vendorTiers: vendorMeta.reasoningTiers, defaultTier: vendorMeta.defaultTier })
    : [];
  const activeBase = findBaseModelForId(bases, rawModel);
  const label = resolveCleanModelLabel({
    modelId: rawModel, vendorId: vendor, modelLabels: vendorMeta?.modelLabels, baseLabel: activeBase?.label, fallbackLabel: fallback,
  });
  const tier = (bot?.reasoningTier ?? '').trim();
  const tierShort = tier ? formatThinkingTierPill(tier, true) : '';
  return tierShort ? `${label} · ${tierShort}` : label;
}

export function resolvePhonePermLabelKey(permMode?: string): string {
  const p = (permMode ?? '').toLowerCase();
  return p === 'turbo' || p === 'full_auto' || p === 'yolo' ? '全自动' : p === 'read_only' || p === 'readonly' ? '只读' : '标准审批';
}
