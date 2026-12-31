import type { VendorId } from '@botflow/core/protocol';
import { t } from '../../lib/i18n/index.svelte';
import * as mt from '../../lib/model_tiers';
import { formatRpcError, isPrimaryUnreachableError } from '../../bindings/actions/chat_rpc_actions';
import { catalogStore } from '../../bindings/catalog.svelte';
import type { MessageDeliveryMode } from '../../bindings/chat.svelte';
import { controlPrimaryRedirector } from '../../bindings/control_primary_redirector.svelte';
import { draftsStore, type DraftReplyTo } from '../../bindings/drafts.svelte';
import { routerStore } from '../../bindings/router.svelte';
import { streamStore } from '../../bindings/stream.svelte';
import { workspaceStore, type BotItem } from '../../bindings/workspace.svelte';
import * as act from './chat_actions';
import type * as ca from './composer_attachments';
import * as cs from './composer_selection';

export function commitComposerModelSelection(opts: {
  convId: number;
  bot: BotItem | null;
  next: cs.ComposerSelectionState;
  prev: cs.ComposerSelectionState;
  onVendorChange?: cs.ComposerBarProps['onVendorChange'];
  setSelection: (val: cs.ComposerSelectionState) => void;
  setError: (msg: string | null) => void;
}): void {
  opts.setSelection(opts.next);
  opts.setError(null);
  if (opts.next.vendor !== opts.prev.vendor || opts.next.model !== opts.prev.model) {
    const nextModelKey = `${opts.next.vendor}:${(opts.next.model || '').trim().toLowerCase()}`;
    streamStore.onModelChanged(opts.convId, nextModelKey);
  }
  const payload = {
    vendor: opts.next.vendor,
    model: opts.next.model,
    tier: opts.next.tier,
    permMode: opts.next.permMode,
    serviceTier: opts.next.serviceTier,
  };
  const rollback = (err?: unknown): void => {
    opts.setSelection(opts.prev);
    if (err !== undefined) {
      opts.setError(formatRpcError(err, t('更新模型配置失败，已恢复原配置')));
    }
  };
  if (opts.onVendorChange) {
    try {
      const res = opts.onVendorChange(payload);
      if (res === false) {
        rollback();
      } else if (res && typeof (res as Promise<unknown>).then === 'function') {
        void (res as Promise<boolean | void>).then(
          (ok) => {
            if (ok === false) rollback();
          },
          (err) => {
            rollback(err);
          },
        );
      }
    } catch (err) {
      rollback(err);
    }
  } else if (opts.bot) {
    void act.syncBotModelSelection(opts.bot, payload).catch((err) => {
      rollback(err);
    });
  }
}

export function resolveComposerSelectionUpdate(opts: {
  kind: 'vendor' | 'model' | 'tier' | 'custom' | 'permMode' | 'serviceTier';
  val: string;
  cur: cs.ComposerSelectionState;
  effectiveModelId: string;
  activeBaseModel: ReturnType<typeof mt.findBaseModelForId>;
  currentVendor: cs.ComposerVendorCapability | null;
  catalog: readonly cs.ComposerVendorCapability[];
}): { next: cs.ComposerSelectionState; closePopover: boolean; refreshCatalog: boolean } | null {
  if (opts.kind === 'tier' && opts.activeBaseModel) {
    const mapped = mt.resolveModelIdForTier(opts.activeBaseModel, opts.val, opts.effectiveModelId);
    return {
      next: { ...opts.cur, model: mapped.modelId, tier: mapped.tier },
      closePopover: false,
      refreshCatalog: false,
    };
  }
  const next = cs.applyComposerSelection({
    kind: opts.kind,
    val: opts.val,
    cur: opts.cur,
    currentVendor: opts.currentVendor,
    catalog: opts.catalog,
  });
  if (!next) return null;
  return {
    next,
    closePopover: opts.kind === 'permMode' || opts.kind === 'custom',
    refreshCatalog:
      opts.kind === 'vendor' && !catalogStore.hasLiveModels(next.vendor) && !catalogStore.loading,
  };
}

export function buildVendorModelSelection(opts: {
  vendorId: VendorId;
  modelId: string;
  tier: string;
  cur: cs.ComposerSelectionState;
  catalog: readonly cs.ComposerVendorCapability[];
}): cs.ComposerSelectionState {
  const targetVendor = opts.catalog.find((v) => v.id === opts.vendorId);
  const nextPerm =
    opts.vendorId === opts.cur.vendor
      ? opts.cur.permMode
      : (targetVendor?.defaultPermMode ?? targetVendor?.permModes?.[0]?.id ?? 'default');
  const nextSvc: cs.CodexServiceTier = opts.vendorId === 'codex' ? opts.cur.serviceTier : '';
  return {
    vendor: opts.vendorId,
    model: opts.modelId,
    tier: opts.tier,
    permMode: nextPerm,
    serviceTier: nextSvc,
    customModel: false,
  };
}

export async function dispatchComposerPayload(opts: {
  convId: number;
  botId?: number;
  bot: BotItem | null;
  submitText: string;
  clearDraft: boolean;
  deliveryMode?: MessageDeliveryMode;
  replyTo?: DraftReplyTo | null;
  quotes?: readonly DraftReplyTo[];
  propReplyToMsgId?: number | null;
  currentVendor: cs.ComposerVendorCapability;
  effectiveModelId: string;
  activeTierValue: string;
  permMode: string;
  onSend?: cs.ComposerBarProps['onSend'];
  onSent?: () => void;
  onPrimaryUnreachable?: (flag: boolean) => void;
}): Promise<string | null> {
  const activeQuotes =
    opts.quotes && opts.quotes.length > 0
      ? opts.quotes
      : opts.replyTo
        ? [opts.replyTo]
        : [];
  const primaryPositiveQuote = activeQuotes.find((q) => q.msgId > 0);
  const effectiveReplyToMsgId = primaryPositiveQuote
    ? primaryPositiveQuote.msgId
    : opts.propReplyToMsgId && opts.propReplyToMsgId > 0
      ? opts.propReplyToMsgId
      : undefined;
  const needsInlineQuotePrefix =
    activeQuotes.length >= 2 ||
    activeQuotes.some(
      (q) => (q.msgId < 0 || q.isPartial === true) && Boolean(q.sender || q.snippet),
    );
  const quoteLines = needsInlineQuotePrefix
    ? activeQuotes
        .filter((q) => q.sender || q.snippet)
        .map((q) => `> ${q.sender || 'Bot'}: ${(q.snippet || '').replace(/\s+/g, ' ').trim()}`)
    : [];
  const effectiveSubmitText =
    quoteLines.length > 0
      ? `${quoteLines.join('\n')}\n\n${opts.submitText.trim()}`
      : opts.submitText;

  try {
    if (opts.onSend) {
      const sendPayload = {
        convId: opts.convId,
        text: effectiveSubmitText.trim(),
        vendor: opts.currentVendor.id,
        model: opts.effectiveModelId,
        tier: opts.activeTierValue || opts.currentVendor.defaultTier,
        approvalMode: opts.permMode || opts.currentVendor.defaultPermMode || 'default',
        ...(effectiveReplyToMsgId ? { replyToMsgId: effectiveReplyToMsgId } : {}),
        ...(opts.deliveryMode ? { deliveryMode: opts.deliveryMode } : {}),
      } as ca.ComposerSendPayload;
      const ok = await opts.onSend(sendPayload);
      if (ok !== false) {
        if (opts.clearDraft) draftsStore.clear(opts.convId);
        opts.onSent?.();
      }
    } else {
      const projId = routerStore.projId || opts.bot?.projId || workspaceStore.projects[0]?.id || 1;
      await act.sendConvMessage({
        projId,
        convId: opts.convId,
        botId: opts.botId,
        replyToMsgId: effectiveReplyToMsgId,
        text: effectiveSubmitText,
        vendor: opts.currentVendor.id,
        model: opts.effectiveModelId,
        tier: opts.activeTierValue || opts.currentVendor.defaultTier,
        ...(opts.deliveryMode ? { deliveryMode: opts.deliveryMode } : {}),
      });
      opts.onSent?.();
    }
    opts.onPrimaryUnreachable?.(false);
    return null;
  } catch (err) {
    const primaryUnreachable = isPrimaryUnreachableError(err, {
      followerAttached: controlPrimaryRedirector.isFollowerAttached,
    });
    opts.onPrimaryUnreachable?.(primaryUnreachable);
    if (primaryUnreachable) {
      void controlPrimaryRedirector.triggerUrgentRedirect('composer_send_err');
    }
    return formatRpcError(err, t('发送失败'));
  }
}
