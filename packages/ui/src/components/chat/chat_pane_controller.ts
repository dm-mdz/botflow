import { copyTextToClipboard } from '../../lib/clipboard';
import { clientDiagRing, extractDiagErr } from '../../lib/client_diag_ring';
import { isControlOnlyHost } from '../../app/host_platform_adapter';
import {
  formatRpcError,
  isDmPermRpcError,
  triggerChatHandoffRpc,
} from '../../bindings/actions/chat_rpc_actions';
import { chatStore, type ChatMessage, type ConversationItem } from '../../bindings/chat.svelte';
import { controlPrimaryRedirector } from '../../bindings/control_primary_redirector.svelte';
import { routerStore } from '../../bindings/router.svelte';
import { workspaceStore, type BotItem } from '../../bindings/workspace.svelte';
import { openOrCreateBotConv } from '../../app/app_actions';
import * as bp from './bot_perspective';
import * as ca from './chat_actions';
import type { ChatTimelineMsg } from './chat_timeline_merge';
import type { CodexServiceTier } from './composer_selection';

export interface BotVendorSelectionInput {
  vendor: BotItem['vendor'];
  model: string;
  tier: string;
  permMode: string;
  serviceTier?: CodexServiceTier;
}

export async function syncBotVendorSelection(bot: BotItem | null, sel: BotVendorSelectionInput, tr: (k: string) => string): Promise<{ ok: boolean; error: string | null }> {
  try {
    await ca.syncBotModelSelection(bot, sel);
    return { ok: true, error: null };
  } catch (err) {
    return { ok: false, error: formatRpcError(err, tr('更新模型配置失败，已恢复原配置')) };
  }
}

export function navigateToChatConv(cid: number, onSelectConv?: (cid: number) => void): void {
  if (onSelectConv) { onSelectConv(cid); return; }
  routerStore.convId = cid;
  routerStore.navigate('chat');
  void ca.loadConvHistory(cid, { ttlMs: ca.DEFAULT_HISTORY_REUSE_TTL_MS });
}

export const isHandoffTimelineMsg = (msg: ChatTimelineMsg): boolean =>
  msg.msgKind === 'session_handoff' || (msg.senderRole === 'system' && msg.cardMeta?.kind === 'handoff');

export const isTurnTraceTimelineMsg = (msg: ChatTimelineMsg): boolean =>
  msg.msgKind === 'turn_trace' || msg.isTurnTrace === true;

export function findPendingReviewIndex(items: readonly ChatTimelineMsg[]): number {
  for (let i = items.length - 1; i >= 0; i -= 1) {
    const m = items[i]!;
    if (isHandoffTimelineMsg(m) || isTurnTraceTimelineMsg(m)) continue;
    if (m.senderRole === 'user') return -1;
    if (
      m.senderRole === 'assistant' &&
      !m.streaming &&
      !m.aborted &&
      !m.cancelled &&
      !m.errorMessage &&
      m.status !== 'FAILED'
    ) {
      return i;
    }
    return -1;
  }
  return -1;
}

export function attachChatSearchShortcuts(opts: {
  getSearchOpen: () => boolean;
  onOpenSearch: () => void;
  onCloseSearch: () => void;
}): () => void {
  const offFocus = routerStore.registerSearchFocus(() => {
    if (routerStore.activePane === 'chat') opts.onOpenSearch();
  });
  const onKeyDown = (ev: KeyboardEvent): void => {
    if (routerStore.activePane !== 'chat') return;
    if ((ev.metaKey || ev.ctrlKey) && !ev.altKey && ev.key.toLowerCase() === 'f') {
      if (!ev.defaultPrevented) {
        ev.preventDefault();
        opts.onOpenSearch();
      }
    } else if (ev.key === 'Escape' && opts.getSearchOpen() && !ev.defaultPrevented) {
      ev.preventDefault();
      opts.onCloseSearch();
    }
  };
  if (typeof window !== 'undefined') window.addEventListener('keydown', onKeyDown);
  return () => {
    offFocus();
    if (typeof window !== 'undefined') window.removeEventListener('keydown', onKeyDown);
  };
}

export function resolveJumpSearchMessageIndex(
  hit: ChatMessage,
  getMessages: () => readonly ChatTimelineMsg[],
): number {
  const match = (m: ChatTimelineMsg): boolean =>
    (hit.id > 0 && m.id === hit.id) || (hit.convSeq > 0 && m.convSeq === hit.convSeq);
  let idx = getMessages().findIndex(match);
  if (idx < 0 && hit.convId > 0) {
    chatStore.upsertMessage(hit);
    idx = getMessages().findIndex(match);
  }
  return idx;
}

export async function resolveJumpQuoteMessageIndex(
  msgId: number,
  convId: number,
  unloaded: boolean | undefined,
  getMessages: () => readonly ChatTimelineMsg[],
): Promise<number> {
  let idx = getMessages().findIndex((m) => m.id === msgId);
  if (idx < 0 && (unloaded || convId > 0)) {
    await chatStore.loadOlderHistory(convId, 100).catch(() => undefined);
    idx = getMessages().findIndex((m) => m.id === msgId);
  }
  return idx;
}

export async function triggerBotHandoffRpc(botId: number, convId: number, tr: (k: string) => string): Promise<string> {
  try {
    const res = await triggerChatHandoffRpc({ botId, convId, reason: 'manual_ui', deferAfterTurn: true });
    return res?.deferred ? tr('已预约本轮结束后无感换新会话') : tr('已切入全新 0 压缩会话');
  } catch (err) {
    return formatRpcError(err, tr('换新会话失败'));
  }
}

export function toggleHandoffSummaryAction(bot: BotItem | null, enabled: boolean): string {
  if (bot) void workspaceStore.updateBot(bot.id, { handoffSummaryEnabled: enabled }).catch(() => undefined);
  return enabled ? '已开启交接摘要自动记录。' : '已关闭交接摘要自动记录。';
}

export const DEFAULT_SELF_HEAL_DELAYS_MS: readonly number[] = [3_000, 8_000, 15_000];

/** Bounded chained-setTimeout self-heal scheduler (0 setInterval, BF-684 FE-2). */
export function scheduleBoundedSelfHealResume(opts: {
  delaysMs?: readonly number[];
  isStillNeeded: () => boolean;
  runAttempt: () => void;
}): () => void {
  const delays = opts.delaysMs ?? DEFAULT_SELF_HEAL_DELAYS_MS;
  let disposed = false;
  let idx = 0;
  let timer: ReturnType<typeof setTimeout> | null = null;
  const scheduleNext = (): void => {
    if (disposed || idx >= delays.length) return;
    const delay = delays[idx]!;
    idx += 1;
    timer = setTimeout(() => {
      timer = null;
      if (disposed || !opts.isStillNeeded()) return;
      opts.runAttempt();
      if (!disposed && opts.isStillNeeded()) scheduleNext();
    }, delay);
  };
  scheduleNext();
  return () => {
    disposed = true;
    if (timer !== null) {
      clearTimeout(timer);
      timer = null;
    }
  };
}

export interface ChatPaneHandlerContext {
  getProjId: () => number;
  getEffectiveConvId: () => number;
  getComposerTargetConv: () => ConversationItem | null;
  getPrimaryBot: () => BotItem | null;
  getPerspective: () => bp.ChatPerspective;
  getActivePerspectiveBot: () => BotItem | null;
  isSendBlocked: () => boolean;
  getCombinedMessages: () => readonly ChatTimelineMsg[];
  getMsgListRef: () => { scrollToIndex: (i: number) => void; scrollToBottom: (s?: boolean) => void } | undefined;
  onSendMessageProp: () => bp.ChatPaneProps['onSendMessage'];
  onSelectConvProp: () => bp.ChatPaneProps['onSelectConv'];
  setSendState: (err: string | null, unreachable: boolean) => void;
  setActiveMsgIndex: (idx: number) => void;
  setActionNotice: (msg: string | null) => void;
  enterSession: (cid: number, retiredWorker: BotItem | null) => void;
  onHighlightMessage: (msgId: number) => boolean;
  tr: (k: string) => string;
}

export const isDmPermSendError = (err: unknown): boolean => isDmPermRpcError(err);

async function switchToHumanBotConv(projId: number, bot: BotItem, excludeConvId: number): Promise<number> {
  const humanCid = await openOrCreateBotConv(projId, bot, { excludeConvId });
  if (humanCid > 0 && humanCid !== excludeConvId) {
    routerStore.convId = humanCid;
    if (bot.id > 0) routerStore.selectedBotId = bot.id;
    void chatStore.loadHistory(humanCid).catch(() => undefined);
    return humanCid;
  }
  return 0;
}

export async function resolveDirectHumanBotConvId(projId: number, targetBot: BotItem): Promise<number> {
  const existing = chatStore.resolveDirectConvId(targetBot.id, projId, targetBot.dmConvId, targetBot.name);
  if (existing > 0 && chatStore.getConversation(existing)?.kind !== 'dm_bot') return existing;
  return openOrCreateBotConv(projId, targetBot);
}

export async function resolveHumanSendConvId(opts: {
  projId: number; convId: number; conv?: ConversationItem | null; bot?: BotItem | null;
}): Promise<{ convId: number; switched: boolean }> {
  if (opts.conv?.kind !== 'dm_bot' || !opts.bot) return { convId: opts.convId, switched: false };
  const humanCid = await switchToHumanBotConv(opts.projId, opts.bot, opts.convId);
  return humanCid > 0 ? { convId: humanCid, switched: true } : { convId: opts.convId, switched: false };
}

export async function recoverDmPermSendError(opts: {
  projId: number; convId: number; bot?: BotItem | null; err: unknown; tr: (k: string) => string;
}): Promise<string> {
  if (isDmPermSendError(opts.err) && opts.bot) {
    const humanCid = await switchToHumanBotConv(opts.projId, opts.bot, opts.convId);
    if (humanCid > 0) return opts.tr('当前会话为机器人内部通道，已自动为您切回与该 Bot 的直连对话');
  }
  return formatRpcError(opts.err, opts.tr('发送失败'));
}

export function createChatPaneHandlers(ctx: ChatPaneHandlerContext) {
  function recoverDmBotPermIfNeeded(
    targetConv: ConversationItem | null,
    errOrMsg: unknown,
  ): boolean {
    if (ctx.getPerspective() !== 'dialog' || targetConv?.kind !== 'dm_bot') return false;
    if (!isDmPermSendError(errOrMsg)) return false;
    const bot = ctx.getPrimaryBot();
    if (!bot) return false;
    ctx.setActionNotice(ctx.tr('当前会话为机器人内部通道，已自动为您切回与该 Bot 的直连对话'));
    void openOrCreateBotConv(ctx.getProjId(), bot, { excludeConvId: targetConv.id }).then((cid) => {
      if (cid > 0) navigateToChatConv(cid, ctx.onSelectConvProp());
    });
    return true;
  }

  async function handleComposerSend(payload: bp.ChatPaneSendPayload): Promise<boolean> {
    if (ctx.isSendBlocked()) return false;
    ctx.setSendState(null, false);
    controlPrimaryRedirector.clearNotice();
    ctx.getMsgListRef()?.scrollToBottom(false);
    const targetConv = ctx.getComposerTargetConv();
    let res: { ok: boolean; error: string | null; primaryUnreachable?: boolean };
    try {
      res = await bp.dispatchChatComposerSend({
        projId: ctx.getProjId(),
        conv: targetConv,
        primaryBot: ctx.getPrimaryBot(),
        perspective: ctx.getPerspective(),
        anchorBot: ctx.getActivePerspectiveBot(),
        payload,
        onSendMessage: ctx.onSendMessageProp(),
      });
    } catch (err) {
      recoverDmBotPermIfNeeded(targetConv, err);
      ctx.setSendState(formatRpcError(err, ctx.tr('发送失败')), false);
      return false;
    }
    if (!res.ok) recoverDmBotPermIfNeeded(targetConv, res.error);
    ctx.setSendState(res.error, Boolean(res.primaryUnreachable));
    if (res.ok) ctx.getMsgListRef()?.scrollToBottom(false);
    return res.ok;
  }

  function handleSelectSession(cid: number): void {
    if (ctx.getActivePerspectiveBot()) ctx.enterSession(cid, null);
    else navigateToChatConv(cid, ctx.onSelectConvProp());
  }

  function handleSelectRetiredWorker(worker: BotItem): void {
    ctx.enterSession(worker.dmConvId ?? 0, worker);
    if (worker.dmConvId) void ca.loadConvHistory(worker.dmConvId, { force: true });
  }

  function openDirectBot(bot: BotItem): void {
    routerStore.selectedBotId = bot.id;
    void openOrCreateBotConv(ctx.getProjId(), bot).then((cid) =>
      navigateToChatConv(cid, ctx.onSelectConvProp()),
    );
  }

  function handleDirectBot(bot: BotItem): void {
    const anchor = ctx.getActivePerspectiveBot();
    if (anchor && anchor.id !== bot.id) {
      void bp.openOrCreatePeerBotConv(ctx.getProjId(), anchor, bot).then(handleSelectSession);
      return;
    }
    openDirectBot(bot);
  }

  function handleJumpSearchMessage(hit: ChatMessage): void {
    const idx = resolveJumpSearchMessageIndex(hit, ctx.getCombinedMessages);
    if (idx >= 0) {
      ctx.setActiveMsgIndex(idx);
      ctx.getMsgListRef()?.scrollToIndex(idx);
    }
  }

  async function handleJumpQuoteMessage(msgId: number, unloaded?: boolean): Promise<void> {
    const idx = await resolveJumpQuoteMessageIndex(msgId, ctx.getEffectiveConvId(), unloaded, ctx.getCombinedMessages);
    if (idx >= 0) {
      ctx.setActiveMsgIndex(idx);
      ctx.getMsgListRef()?.scrollToIndex(idx);
    }
    ctx.onHighlightMessage(msgId);
  }

  async function handleTriggerHandoff(): Promise<void> {
    const bot = ctx.getPrimaryBot();
    const cid = ctx.getEffectiveConvId();
    if (!bot || cid <= 0) return;
    ctx.setActionNotice(await triggerBotHandoffRpc(bot.id, cid, ctx.tr));
  }

  async function handleVendorSelectionChange(sel: BotVendorSelectionInput): Promise<boolean> {
    const res = await syncBotVendorSelection(ctx.getPrimaryBot(), sel, ctx.tr);
    ctx.setSendState(res.error, false);
    return res.ok;
  }

  return {
    handleComposerSend, handleSelectSession, handleSelectRetiredWorker,
    openDirectBot, handleDirectBot, handleJumpSearchMessage,
    handleJumpQuoteMessage, handleTriggerHandoff, handleVendorSelectionChange,
  };
}

function escapeHtml(raw: string): string {
  return raw.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;').replace(/"/g, '&quot;').replace(/'/g, '&#39;');
}

export function formatTranscriptMarkdown(title: string, msgs: readonly ChatTimelineMsg[], botName = 'Bot'): string {
  const safeTitle = title.trim() || 'BotFlow';
  const body = msgs
    .filter((m) => !isTurnTraceTimelineMsg(m))
    .map((m) => `## ${m.senderRole === 'user' ? '我' : m.senderName || botName}\n\n${m.content}`)
    .join('\n\n');
  return body ? `# ${safeTitle}\n\n${body}\n` : `# ${safeTitle}\n`;
}

export function formatTranscriptHtml(title: string, msgs: readonly ChatTimelineMsg[], botName = 'Bot'): string {
  const safeTitle = escapeHtml(title.trim() || 'BotFlow');
  const items = msgs
    .filter((m) => !isTurnTraceTimelineMsg(m))
    .map((m) => `<article><h2>${escapeHtml(m.senderRole === 'user' ? '我' : m.senderName || botName)}</h2><pre>${escapeHtml(m.content)}</pre></article>`)
    .join('\n');
  return `<!DOCTYPE html><html lang="zh-CN"><head><meta charset="utf-8"><title>${safeTitle}</title><style>body{font-family:system-ui,sans-serif;max-width:860px;margin:24px auto;padding:0 16px;color:#111}article{margin:16px 0;padding:12px 14px;border:1px solid #e5e7eb;border-radius:8px}h2{margin:0 0 8px;font-size:14px}pre{margin:0;white-space:pre-wrap;word-break:break-word;font:inherit}</style></head><body><h1>${safeTitle}</h1>\n${items}\n</body></html>`;
}

export async function exportTranscriptArtifact(opts: {
  filename: string; content: string; mimeType: string; format: 'Markdown' | 'HTML';
  tr: (k: string, vars?: Record<string, string | number>) => string;
}): Promise<string> {
  if (isControlOnlyHost()) {
    let lastErr: unknown;
    const nav = typeof navigator !== 'undefined' ? navigator : undefined;
    if (nav && typeof nav.share === 'function') {
      try {
        let shared = false;
        if (typeof File === 'function' && typeof nav.canShare === 'function') {
          const file = new File([opts.content], opts.filename, { type: opts.mimeType });
          if (nav.canShare({ files: [file] })) { await nav.share({ title: opts.filename, files: [file] }); shared = true; }
        }
        if (!shared) await nav.share({ title: opts.filename, text: opts.content });
        return opts.tr('已通过系统分享导出 {format}', { format: opts.format });
      } catch (err) {
        if ((err as { name?: string } | null)?.name === 'AbortError') return opts.tr('已取消导出');
        lastErr = err;
      }
    }
    if (await copyTextToClipboard(opts.content)) {
      return opts.tr(opts.format === 'Markdown' ? '已复制 Markdown 内容，可直接粘贴保存' : '已复制 HTML 内容，可直接粘贴保存');
    }
    const { err_name } = extractDiagErr(lastErr, 'CLIPBOARD_FAIL');
    clientDiagRing.record('CLI_IPC', 4, 'EXPORT_FAIL', { mode: 'ipad', err_name }, { coalesceKey: 'chat_export' });
    return opts.tr('导出失败，请重试或改用复制对话内容');
  }
  try {
    const url = URL.createObjectURL(new Blob([`\uFEFF${opts.content}`], { type: opts.mimeType }));
    const a = document.createElement('a');
    a.href = url; a.download = opts.filename;
    document.body.appendChild(a);
    try { a.click(); } finally { document.body.removeChild(a); URL.revokeObjectURL(url); }
    return opts.tr('已导出 {filename}', { filename: opts.filename });
  } catch (err) {
    const { err_name } = extractDiagErr(err, 'BLOB_EXPORT_FAIL');
    clientDiagRing.record('CLI_IPC', 4, 'EXPORT_FAIL', { mode: 'desktop', err_name }, { coalesceKey: 'chat_export' });
    return opts.tr('导出失败，请重试或改用复制对话内容');
  }
}
