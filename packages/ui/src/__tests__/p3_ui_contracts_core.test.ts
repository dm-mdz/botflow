import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { rpcClient, type RpcTransportRequest } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { accountStore } from '../bindings/account.svelte';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { normalizeChatMessage } from '../bindings/chat_normalizers';
import { clusterStore, normalizeClusterNode } from '../bindings/cluster.svelte';
import { connStore } from '../bindings/conn.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { filesStore } from '../bindings/files.svelte';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { pluginsStore } from '../bindings/plugins.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { tasksStore, toBackendTaskStatus } from '../bindings/tasks.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import ChatPane from '../components/chat/ChatPane.svelte';
import ComposerAttachmentsBar from '../components/chat/ComposerAttachmentsBar.svelte';
import MessageBubble from '../components/chat/MessageBubble.svelte';
import TurnProcessPanel from '../components/chat/TurnProcessPanel.svelte';
import {
  addComposerItemsToDraft, clearStreamingUploadFile, draftAttachmentFromComposerItem,
  handleLongTextPaste, LARGE_FILE_PATH_REF_BYTES, uploadPendingDraftAttachments,
} from '../components/chat/attachment_uploader';
import { buildConvTimeline } from '../components/chat/chat_timeline_merge';
import { buildComposerAttachments, MAX_ATTACHMENTS_PER_MSG } from '../components/chat/composer_attachments';
import LocalMediaGallery from '../components/common/LocalMediaGallery.svelte';
import { routeLocalFileClick, toCoreImageOriginalUrl, toCoreImageThumbUrl } from '../components/common/local_media';
import AccountQrCard from '../components/modals/AccountQrCard.svelte';
import PluginManageCard from '../components/settings/plugins/PluginManageCard.svelte';
import HarnessInstallCard from '../components/settings/settings/HarnessInstallCard.svelte';
import StorageImportPane from '../components/settings/settings/StorageImportPane.svelte';
import { extractImportBasename } from '../components/settings/settings/storage_import_helpers';
import { parseQuotaResponse } from '../lib/quota_pool_mapper';
import { normalizeBudgets, normalizeUsageTurns } from '../components/settings/usage/usage_wire';
import BotLibraryTab from '../components/workbench/workbench/BotLibraryTab.svelte';
import BrowserTab from '../components/workbench/workbench/BrowserTab.svelte';
import MediaPreviewTab from '../components/workbench/workbench/MediaPreviewTab.svelte';
import TakeoverSurface from '../components/workbench/workbench/TakeoverSurface.svelte';
import WorkbenchPane from '../components/workbench/workbench/WorkbenchPane.svelte';
import { importLibraryFile } from '../components/workbench/workbench/bot_library_model';
import { loadGitDiffHunks } from '../components/workbench/workbench/diff_loader';
import { mockHostBridge, mockRpcTransport } from './test_harness';

function decodeParams(req: RpcTransportRequest): Record<string, unknown> {
  return (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> }).params ?? {};
}
const okResp = (result: unknown) => ({ ok: true, result });

function makeBot(overrides: Partial<BotItem> = {}): BotItem {
  return {
    id: 501, projId: 1, groupId: null, roleId: null, name: 'TestBot', role: '开发',
    vendor: 'agy', model: 'gemini-4-neon', reasoningTier: 'medium', permMode: 'default',
    serviceTier: '', isManager: false, sortOrder: 0, hidden: false, pinned: false,
    handoffSummary: '', execDeviceId: 'dev-local', bindEpoch: 1, extraDirs: [], ...overrides,
  };
}
function makeProj(overrides: Partial<ProjectItem> = {}): ProjectItem {
  return {
    id: 1, projUid: 'p1', name: 'P1', description: '', workspacePath: '/tmp/p1',
    archived: false, extDirector: false, managerBotId: null, stages: [], homeModulesOrder: [], ...overrides,
  };
}

describe('P3 Core Wire, Stream, Media, Import, CUA & Workbench Contracts', () => {
  beforeEach(() => {
    connStore.status = 'connected';
    mediaPreviewStore.closeLightbox();
  });
  afterEach(() => {
    vi.useRealTimers();
    vi.restoreAllMocks();
    mockHostBridge(null);
    mockRpcTransport(null);
    if (typeof window !== 'undefined' && window.bfHost) delete window.bfHost;
  });

  it('stream lifecycle locks startedAtMs, freezes TurnProcessPanel on done, resets push seqs & renders cancelled/error bubbles', async () => {
    vi.useFakeTimers();
    vi.setSystemTime(new Date('2026-12-06T12:00:00Z'));
    streamStore.ingestStreamDelta({ conv_id: 7001, turn_id: 88, bot_id: 501, kind: 'phase', phase: 'connecting' });
    const st0 = streamStore.get(7001)!;
    expect(st0.active).toBe(true);
    const lockedStart = st0.startedAtMs!;
    expect(buildConvTimeline(chatStore.getMessages(7001), st0)[0]?.phase).toBe('connecting');

    vi.advanceTimersByTime(3000);
    streamStore.ingestStreamDelta({ conv_id: 7001, turn_id: 88, bot_id: 501, kind: 'tool_step', id: 't1', name: 'read_file', status: 'done', summary: '读取' });
    streamStore.ingestStreamDelta({ conv_id: 7001, turn_id: 88, bot_id: 501, kind: 'delta', delta: '已完成' });
    expect(streamStore.get(7001)?.startedAtMs).toBe(lockedStart);

    prefsStore.foldThinking = true;
    const panel = render(TurnProcessPanel, { status: 'streaming', reasoning: '检查…', startedAt: lockedStart, hasContent: false });
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('false');
    vi.advanceTimersByTime(2000);
    await tick();
    expect(screen.getByTestId('turn-process-toggle').textContent).toContain('5s');
    streamStore.ingestStreamDelta({ conv_id: 7001, turn_id: 88, bot_id: 501, kind: 'done', elapsed_ms: 5000 });
    await panel.rerender({ status: 'done', reasoning: '检查…', startedAt: lockedStart, elapsedMs: 5000, hasContent: true });
    const frozenText = screen.getByTestId('turn-process-toggle').textContent;
    vi.advanceTimersByTime(10_000);
    expect(screen.getByTestId('turn-process-toggle').textContent).toBe(frozenText);
    panel.unmount();

    const received: number[] = [];
    const unsub = pushRouter.onTopic(TOPICS.TOPIC_TURN_STREAM, (p) => { received.push(Number(p.seq_marker ?? 0)); });
    await pushRouter.handleMessage({ topic: TOPICS.TOPIC_TURN_STREAM, seq: 10, payload: { seq_marker: 10 } });
    await pushRouter.handleMessage({ topic: TOPICS.TOPIC_TURN_STREAM, seq: 1, payload: { seq_marker: 1 } });
    expect(received).toEqual([10]);
    pushRouter.resetSeqs();
    await pushRouter.handleMessage({ topic: TOPICS.TOPIC_TURN_STREAM, seq: 1, payload: { seq_marker: 1 } });
    expect(received).toEqual([10, 1]);
    unsub();

    let cancelParams: Record<string, unknown> | null = null;
    mockRpcTransport(async (req) => {
      if (req.method === 'agent.turn.cancel') cancelParams = decodeParams(req);
      return okResp({ ok: true });
    });
    streamStore.ingestStreamDelta({ conv_id: 7003, turn_id: 91, bot_id: 501, kind: 'delta', delta: '半截' });
    await chatStore.stopActiveTurn(7003, 501);
    expect(cancelParams).toMatchObject({ conv_id: 7003, bot_id: 501, turn_id: 91 });
    streamStore.ingestStreamDelta({ conv_id: 7003, turn_id: 91, bot_id: 501, kind: 'cancelled', elapsed_ms: 2100 });
    const rCancel = render(MessageBubble, { msg: buildConvTimeline(chatStore.getMessages(7003), streamStore.get(7003))[0]!, fallbackBotId: 501 });
    expect(screen.getByTestId('msg-cancelled-tag').textContent).toContain('已取消');
    rCancel.unmount();

    streamStore.ingestStreamDelta({ conv_id: 7004, turn_id: 92, bot_id: 501, kind: 'error', error_code: 'AUTH_REQUIRED', message: '尚未登录' });
    const errMsg = buildConvTimeline(chatStore.getMessages(7004), streamStore.get(7004))[0]!;
    const openAcct = vi.fn();
    const rErr = render(MessageBubble, { msg: errMsg, fallbackBotId: 501, onOpenAccountSettings: openAcct });
    expect(screen.getByTestId(`msg-error-card-${errMsg.id}`)).toBeTruthy();
    await fireEvent.click(screen.getByTestId(`msg-error-login-btn-${errMsg.id}`));
    expect(openAcct).toHaveBeenCalledTimes(1);
    rErr.unmount();
  });
  it('enforces 16MiB/20MiB path_ref, 10-file/long-text paste, /file/upload streaming, batch downgrade & bubble attachment render', async () => {
    expect(LARGE_FILE_PATH_REF_BYTES).toBe(20 * 1024 * 1024);
    const origCreateUrl = URL.createObjectURL;
    const origRevokeUrl = URL.revokeObjectURL;
    const createUrlSpy = vi.fn(() => 'blob:mock-url');
    URL.createObjectURL = createUrlSpy;
    URL.revokeObjectURL = vi.fn();
    try {
      mockHostBridge({
        apiBaseUrl: 'http://127.0.0.1:41690', authToken: 'tok-up-99',
        getPathForFile: (f: File) => (f.name === 'clip.mp4' ? '/tmp/clip.mp4' : f.name === 'huge.png' ? '/tmp/huge.png' : ''),
      });
      const bigImg = new File(['x'], 'huge.png', { type: 'image/png' });
      Object.defineProperty(bigImg, 'size', { value: 25 * 1024 * 1024 });
      const builtBig = buildComposerAttachments([bigImg]);
      expect(builtBig[0]?.deliveryMode).toBe('path_ref');
      expect(createUrlSpy).not.toHaveBeenCalled();
      const draftBig = await draftAttachmentFromComposerItem(builtBig[0]!);
      expect(draftBig.localPath).toBe('/tmp/huge.png');
      expect(draftBig.dataBase64).toBeUndefined();

      const hugePathless = new File(['x'], 'huge.bin', { type: 'application/octet-stream' });
      Object.defineProperty(hugePathless, 'size', { value: 17 * 1024 * 1024 });
      await expect(draftAttachmentFromComposerItem(buildComposerAttachments([hugePathless])[0]!)).rejects.toThrow(/请从文件选择器或 Finder 拖入/);

      const streamFile = new File(['stream-bytes'], 'archive.zip', { type: 'application/zip' });
      Object.defineProperty(streamFile, 'size', { value: 24 * 1024 * 1024 });
      const draftStream = await draftAttachmentFromComposerItem(buildComposerAttachments([streamFile])[0]!);
      const uploadCalls: Array<{ url: string; headers: Record<string, string>; body: unknown }> = [];
      vi.spyOn(globalThis, 'fetch').mockImplementation(async (input, init) => {
        const url = typeof input === 'string' ? input : input instanceof URL ? input.toString() : input.url;
        uploadCalls.push({ url, headers: (init?.headers ?? {}) as Record<string, string>, body: init?.body });
        return new Response(JSON.stringify({ attachment_id: 'up-77', path: '/data/archive.zip', delivery_mode: 'path_ref', name: 'archive.zip', mime_type: 'application/zip', size_bytes: 24 * 1024 * 1024 }), { status: 200 });
      });
      const savedStream = await uploadPendingDraftAttachments({ projId: 3, convId: 9, attachments: [draftStream] });
      expect(uploadCalls[0]?.url).toBe('http://127.0.0.1:41690/file/upload');
      expect(uploadCalls[0]?.headers['X-BotFlow-Token']).toBe('tok-up-99');
      expect(uploadCalls[0]?.body).toBe(streamFile);
      expect(savedStream[0]).toMatchObject({ attachment_id: 'up-77', delivery_mode: 'path_ref' });
      clearStreamingUploadFile(draftStream.id);

      const saveModes: string[] = [];
      let saveParams: Record<string, unknown> | null = null;
      mockRpcTransport(async (req) => {
        const p = decodeParams(req);
        if (req.method === 'tool.attachment.save') {
          saveParams = p;
          saveModes.push(String(p.delivery_mode ?? ''));
          return okResp({ attachment_id: 'att-99', path: '/tmp/paste.png', sha256: 'abc', name: 'paste.png', mime_type: 'image/png', size_bytes: 128 });
        }
        return okResp({ msg_id: 801, conv_seq: 1, status: 'SENT' });
      });
      const batch = await uploadPendingDraftAttachments({
        projId: 1, convId: 2,
        attachments: [
          { id: 'i1', name: 'a.png', mime: 'image/png', sizeBytes: 10 * 1024 * 1024, dataBase64: 'AAA', deliveryMode: 'inline' },
          { id: 'i2', name: 'b.png', mime: 'image/png', sizeBytes: 10 * 1024 * 1024, dataBase64: 'BBB', deliveryMode: 'inline' },
        ],
      });
      expect(saveModes).toEqual(['inline', 'path_ref']);
      expect(batch.map((b) => b.delivery_mode)).toEqual(['inline', 'path_ref']);
      expect('work_dir' in saveParams!).toBe(false);

      expect(handleLongTextPaste(7011, 'a'.repeat(110 * 1024)).hint).toContain('文本较长');
      expect(handleLongTextPaste(7011, 'b'.repeat(260 * 1024)).preventDefault).toBe(true);
      expect(draftsStore.get(7011).attachments[0]?.name).toMatch(/\.txt$/);
      const many = Array.from({ length: 12 }, (_, i) => ({ id: `f-${i}`, name: `d${i}.pdf`, path: `/tmp/d${i}.pdf`, mime: 'application/pdf', size: 1024, kind: 'file' as const }));
      expect(await addComposerItemsToDraft(7012, many)).toContain(String(MAX_ATTACHMENTS_PER_MSG));
      expect(draftsStore.get(7012).attachments).toHaveLength(MAX_ATTACHMENTS_PER_MSG);

      const sent = await chatStore.sendMessage(7010, '看报告', {
        attachments: [{ attachment_id: 'pdf-1', path: '/tmp/report.pdf', name: 'report.pdf', mime_type: 'application/pdf', size_bytes: 4096 }],
      });
      expect(normalizeChatMessage({ id: 802, conv_id: 7010, conv_seq: 2, sender_type: 'human', body_text: '', attachments_json: JSON.stringify([{ attachment_id: 'x1', path: '/tmp/b.xlsx', name: 'b.xlsx', mime_type: 'application/octet-stream', size_bytes: 2048 }]) }).attachments?.[0]?.name).toBe('b.xlsx');
      const rBubble = render(MessageBubble, { msg: { ...sent, key: '801' } });
      expect(screen.getByTestId('msg-attachments-801').textContent).toContain('report.pdf');
      rBubble.unmount();
    } finally {
      URL.createObjectURL = origCreateUrl;
      URL.revokeObjectURL = origRevokeUrl;
    }
  });

  it('validates quota/budget/provider/harness wire contracts, task/todo/vault/grant, git diff & filesStore preview/cleanup', async () => {
    expect(parseQuotaResponse('codex', { vendor: 'codex', valid: true, remaining_ratio: 0.72, plan: 'Plus', data_source: 'exact', buckets: [{ group: '5h', window: '5h', remaining_ratio: 0.72 }] })?.plan).toBe('Plus');
    expect(parseQuotaResponse('claude', { vendor: 'claude', valid: false, remaining_ratio: 0, data_source: 'unavailable', buckets: [] })?.dataSource).toBe('unavailable');
    expect(normalizeUsageTurns({ turns: [{ turn_id: 7, proj_id: 1, bot_id: 2, vendor: 'claude', model: 'sonnet', input_tokens: 100, output_tokens: 50, cost_usd: 0.012 }] })[0]?.input_tokens).toBe(100);
    expect(normalizeBudgets({ budgets: [{ scope_type: 'global', scope_id: 0, warn_usd: 5, block_usd: 20, warn_tokens: 100000, enabled: true }] })[0]?.scope_type).toBe('daily_global');
    expect([toBackendTaskStatus('OPEN'), toBackendTaskStatus('IN_PROGRESS'), toBackendTaskStatus('DONE'), toBackendTaskStatus('REVIEW'), toBackendTaskStatus('BLOCKED')]).toEqual(['TODO', 'DOING', 'ACCEPTED', 'REVIEW', 'BLOCKED']);

    const sent: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const params = decodeParams(req);
      sent.push({ method: req.method, params });
      if (req.method === 'acct.provider.list') return okResp({ providers: [{ id: 11, vendor: 'claude', name: 'My Claude Key', is_active: true, secret_ref: 'vault:p11' }] });
      if (req.method === 'tool.diag.harness') return okResp({ harnesses: [{ vendor: 'codex', exe_name: 'codex-acp', path: String(params.custom_path || '/usr/bin/codex'), custom_path: String(params.custom_path || ''), version: '0.9.1', status: 'ok' }] });
      if (req.method === 'acct.env.check') return okResp({ conflicts: [] });
      if (req.method === 'task.list') return okResp({ items: [{ id: 10, proj_id: 1, bot_id: 2, title: 'Fix', desc: 'D', stage: 'dev', status: 'DOING' }] });
      if (req.method === 'task.decision.list') return okResp({ items: [{ id: 20, proj_id: 1, title: 'DB', options_json: '["SQLite","PG"]', status: 'OPEN' }] });
      if (req.method === 'task.schedule.list') return okResp({ items: [{ id: 30, proj_id: 1, bot_id: 2, cron_expr: 'every:60s', prompt: 'Ping', next_run_ms: 1760000001000, enabled: true }] });
      if (req.method === 'sec.todo.list') return okResp({ items: [{ todo_id: 'td_abc', proj_id: 1, conv_id: 9, bot_id: 2, kind: 'approval', title: 'Run', status: 'pending', created_ms: 1760000000000 }] });
      if (req.method === 'tool.git.status') return okResp({ files: [{ path: 'src/app.ts', xy: ' M' }] });
      if (req.method === 'tool.git.diff') return okResp({ diff: '' });
      if (req.method === 'tool.file.attach.list') return okResp({ items: [{ id: 77, proj_id: 3, bot_id: 5, file_path: '/tmp/work/shot.png', mime_type: 'image/png', size_bytes: 2048, sha256: 'abc', created_ms: 1760000000000 }] });
      if (req.method === 'tool.attachment.policy_get') return okResp({ days: 14 });
      if (req.method === 'tool.file.preview_token') return okResp({ url: '/file/tok_xyz' });
      if (req.method === 'tool.attachment.cleanup') return okResp({ removed_count: 2 });
      return okResp({ ok: true, id: 11 });
    });

    await acctUsageStore.saveBudget({ dailyLimitUsd: 25, projectLimitUsd: 100, currentDailyUsd: 0, currentProjectUsd: 0, blockOnExceed: true, scopeType: 'daily_global', warnUsd: 10, blockUsd: 25, warnTokens: 200000, enabled: true });
    expect(sent.find((c) => c.method === 'acct.budget.set')?.params).toEqual({ scope_type: 'global', scope_id: 0, period: 'daily', warn_usd: 10, block_usd: 25, warn_tokens: 200000, enabled: true });
    await acctUsageStore.upsertProvider({ vendor: 'claude', label: 'My Claude Key', baseUrl: 'https://api.example.com/v1', apiKey: 'sk-ant-test' });
    expect(acctUsageStore.providers[0]).toMatchObject({ label: 'My Claude Key', active: true, hasSecret: true });

    const hi = render(HarnessInstallCard);
    await waitFor(() => expect(screen.getByTestId('harness-row-codex')).toBeTruthy());
    await fireEvent.click(screen.getByTestId('harness-reprobe-btn'));
    await fireEvent.click(screen.getByTestId('harness-custom-path-toggle-codex'));
    await fireEvent.input(screen.getByTestId('harness-custom-path-input-codex'), { target: { value: '/opt/bin/codex' } });
    await fireEvent.click(screen.getByTestId('harness-custom-path-save-codex'));
    await waitFor(() => expect(screen.getByTestId('harness-custom-path-val-codex').textContent).toContain('/opt/bin/codex'));
    hi.unmount();

    await tasksStore.refresh(1);
    expect(tasksStore.tasks[0]).toMatchObject({ status: 'IN_PROGRESS', stage: 'dev' });
    expect(tasksStore.decisions[0]?.options).toEqual(['SQLite', 'PG']);
    await tasksStore.updateTask(10, { status: 'IN_PROGRESS', stage: 'qa' });
    expect(sent.find((c) => c.method === 'task.update')?.params).toMatchObject({ status: 'DOING', stage: 'qa' });

    await todosStore.refresh();
    await todosStore.answer('td_abc', 'allow_once');
    await todosStore.submitSecureStore('td_sec_9', { vaultKey: 'gh_token', secretValue: 'secret_val', rememberInVault: true });
    expect(sent.find((c) => c.method === 'sec.vault.submit')?.params).toMatchObject({ ticket_id: 'td_sec_9', secret: 'secret_val', vault_key: 'gh_token' });

    expect((await loadGitDiffHunks('/tmp/repo', 3)).hunks[0]?.filePath).toBe('src/app.ts');
    await filesStore.refresh(3);
    expect(filesStore.retentionDays).toBe(14);
    expect(await filesStore.getPreviewUrl(77)).toMatch(/^http:\/\/127\.0\.0\.1:\d+\/file\/tok_xyz$/);
    expect(await filesStore.cleanupCache(3)).toBe(2);
  });

  it('validates harnesses_json, sensitive dev.cluster.enroll QR/logout, Cmd+F ChatPane search & BotLibraryTab error/preview/video', async () => {
    const node = normalizeClusterNode({ device_id: 'dev_local', name: 'Mac', online: true, role_tier: 20, harnesses_json: JSON.stringify([{ vendor: 'claude', version: '1.2.3', bin: 'claude', status: 'ok' }]) }, 'dev_local', 'dev_local');
    expect(node.botCap).toBe('harness_ready');
    expect(node.harnessCaps.claude).toMatchObject({ enabled: true, version: '1.2.3' });

    const enrollCalls: Array<{ params: Record<string, unknown>; flags: number }> = [];
    mockRpcTransport(async (req) => {
      const params = decodeParams(req);
      if (req.method === 'dev.cluster.enroll') {
        enrollCalls.push({ params, flags: req.frameFlags });
        return params.action === 'issue_qr' ? okResp({ qr_uri: 'botflow://pair?token=qr_123' }) : okResp({ ok: true, account_name: 'alice', enrolled: true });
      }
      if (req.method === 'dev.cluster.status') return okResp({ account_name: 'alice', enrolled: true, avatar_json: '{}' });
      if (req.method === 'chat.msg.search') return okResp({ items: [{ id: 501, conv_id: 88, conv_seq: 2, sender_role: 'assistant', sender_bot_id: 2, content: 'Alpha search match', created_ms: 1760000000000 }] });
      if (req.method === 'chat.msg.history') return okResp({ items: [] });
      return okResp({ ok: true });
    });

    await accountStore.enrollClusterAccount('alice', 'pass123');
    expect(enrollCalls[0]).toMatchObject({ flags: 0x04, params: { action: 'login' } });
    const qr = render(AccountQrCard, { props: { open: true } });
    await waitFor(() => expect(screen.getByTestId('account-modal-qr-svg')).toBeTruthy());
    qr.unmount();
    await accountStore.logoutAccount();
    expect(enrollCalls.some((c) => c.params.action === 'logout' && c.flags === 0x04)).toBe(true);
    workspaceStore.projects = [makeProj({ managerBotId: 2 })];
    workspaceStore.bots = [makeBot({ id: 2, name: 'Coder', isManager: true })];
    chatStore.conversations = [{ id: 88, projId: 1, title: 'Coder', isGroup: false, memberBotIds: [2], unreadCount: 0, pinned: false, dissolved: false }];
    chatStore.messagesByConv = { 88: [{ id: 501, convId: 88, convSeq: 2, senderRole: 'assistant', senderBotId: 2, senderName: 'Coder', content: 'Alpha search match', status: 'SENT', createdAtMs: 2 }] };
    routerStore.activePane = 'chat'; routerStore.projId = 1; routerStore.convId = 88;
    const cp = render(ChatPane, { props: { projId: 1, convId: 88 } });
    await fireEvent.keyDown(window, { key: 'f', metaKey: true });
    const input = await screen.findByTestId('chat-search-input');
    await fireEvent.input(input, { target: { value: 'Alpha' } });
    await fireEvent.click(screen.getByTestId('chat-search-submit'));
    await waitFor(() => expect(screen.getByTestId('chat-search-result-501')).toBeTruthy());
    await fireEvent.keyDown(input, { key: 'Escape' });
    await waitFor(() => expect(screen.queryByTestId('chat-search-bar')).toBeNull());
    cp.unmount();
    const opened: string[] = [];
    let libVideoOnly = false;
    clusterStore.status = {
      ...clusterStore.status,
      role: 'STANDALONE',
      primaryDeviceId: 'dev-local',
      localDeviceId: 'dev-local',
    };
    mockHostBridge({ apiBaseUrl: 'http://127.0.0.1:41690', wsUrl: 'ws://127.0.0.1:41690/ws', authToken: 'tok', windowChromeStyle: 'mac', openPathSafe: async (p: string) => { opened.push(p); return { ok: true }; } });
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.attachment.save') return okResp({ path: '/var/lib/botflow-data/attachments/demo.png' });
      if (req.method === 'tool.file.attach.add') return { ok: false, error: { code: -206002, name: 'BF_TOOL_E_PATH_ESCAPE', message: 'attach index failed' } };
      if (req.method === 'tool.file.attach.list') {
        return okResp({ items: libVideoOnly
          ? [{ id: 901, proj_id: 2, device_id: 'dev-local', file_path: '/tmp/media/screencast.mp4', mime_type: 'video/mp4', size_bytes: 28 * 1024 * 1024, created_ms: Date.now() }]
          : [{ id: 88, proj_id: 1, file_path: '/var/lib/botflow-data/attachments/demo.png', mime_type: 'image/png', size_bytes: 512, created_ms: Date.now() }] });
      }
      if (req.method === 'tool.file.preview_token') return okResp({ token: 'tok_img_88', url: '/file/tok_img_88' });
      return okResp({ ok: true });
    });
    await expect(importLibraryFile(1, new File([new Uint8Array([137, 80, 78, 71])], 'demo.png', { type: 'image/png' }), 2)).rejects.toThrow(/attach index failed/);
    const lib = render(BotLibraryTab, { props: { projId: 1 } });
    await waitFor(() => expect(lib.container.querySelector('img.bf-lib-media')?.getAttribute('src')).toBe('http://127.0.0.1:41690/file/tok_img_88'));
    lib.unmount();
    libVideoOnly = true;
    const libVid = render(BotLibraryTab, { props: { projId: 2 } });
    expect(await screen.findByTestId('bot-library-video-card')).toBeTruthy();
    expect(libVid.container.querySelectorAll('video')).toHaveLength(0);
    await fireEvent.click(screen.getByTestId('bot-library-video-open-btn'));
    expect(opened).toContain('/tmp/media/screencast.mp4');
    libVid.unmount();
  });

  it('validates compressed image thumb/original lightbox, zero-<video> cards, TakeoverSurface/CDP/Plugin, Workbench smart connect & 180s zero-copy import', async () => {
    expect(toCoreImageThumbUrl('http://127.0.0.1:41688/file/tok123', 640)).toBe('http://127.0.0.1:41688/file/tok123?thumb=1&max=640');
    expect(toCoreImageOriginalUrl('http://127.0.0.1:41688/file/tok123?thumb=1&max=640')).toBe('http://127.0.0.1:41688/file/tok123');
    const opened: string[] = [];
    mockHostBridge({ windowChromeStyle: 'mac', openPathSafe: async (p: string) => { opened.push(p); return { ok: true }; } });
    const bar = render(ComposerAttachmentsBar, {
      variant: 'bubble',
      items: [
        { id: 'vid-1', name: 'demo.mp4', path: '/tmp/demo.mp4', mime: 'video/mp4', size: 35 * 1024 * 1024, kind: 'video', deliveryMode: 'path_ref' },
        { id: 'img-1', name: 'shot.png', path: '/tmp/shot.png', mime: 'image/png', size: 1024, kind: 'image', previewUrl: 'http://127.0.0.1:41688/file/shot_tok' },
      ],
    });
    expect(bar.container.querySelectorAll('video')).toHaveLength(0);
    // BF-850: video bubble renders adaptive poster card (0 path_ref badge) and opens fullscreen LocalMediaGallery (kind='video')
    expect(screen.queryByTestId('att-path-ref-badge-vid-1')).toBeNull();
    expect(screen.getByTestId('msg-vid-play-overlay-vid-1')).toBeTruthy();
    expect(screen.getByTestId('msg-vid-duration-vid-1')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('msg-att-preview-vid-1'));
    expect(mediaPreviewStore.lightbox?.kind).toBe('video');
    expect(mediaPreviewStore.lightbox?.path).toBe('/tmp/demo.mp4');
    mediaPreviewStore.closeLightbox();
    await fireEvent.click(screen.getByTestId('msg-att-preview-img-1'));
    bar.unmount();

    const gal = render(LocalMediaGallery, { layout: 'desktop' });
    // T4-ISS-04 (S1229-045012): opens full-res original immediately, NEVER shows '查看压缩图', auto-hides '查看原图' on onload & falls back on onerror
    const lbImg = screen.getByTestId('lightbox-preview-img') as HTMLImageElement;
    expect(lbImg.src).toBe('http://127.0.0.1:41688/file/shot_tok');
    expect(gal.container.textContent).not.toContain('查看压缩图');
    await fireEvent.load(lbImg);
    expect(screen.queryByTestId('lightbox-original-btn')).toBeNull();
    // Simulate original load failure -> falls back to compressed thumb and exposes '查看原图' retry pill
    gal.unmount();
    const galErr = render(LocalMediaGallery, { layout: 'desktop' });
    const lbImgErr = screen.getByTestId('lightbox-preview-img') as HTMLImageElement;
    await fireEvent.error(lbImgErr);
    expect((screen.getByTestId('lightbox-preview-img') as HTMLImageElement).src).toContain('thumb=1&max=640');
    expect(screen.getByTestId('lightbox-original-btn').textContent).toContain('查看原图');
    await fireEvent.click(screen.getByTestId('lightbox-original-btn'));
    expect((screen.getByTestId('lightbox-preview-img') as HTMLImageElement).src).toBe('http://127.0.0.1:41688/file/shot_tok');
    galErr.unmount();
    const mpt = render(MediaPreviewTab, { file: { path: '/tmp/demo.mp4', name: 'demo.mp4', kind: 'video', url: 'botflow://app/__local_media?path=%2Ftmp%2Fdemo.mp4' } });
    expect(mpt.container.querySelectorAll('video')).toHaveLength(0);
    expect(screen.getByTestId('media-preview-video-card')).toBeTruthy();
    mpt.unmount();
    expect(routeLocalFileClick('/tmp/clip2.mp4')).toBe('video');

    const cuActions: string[] = [];
    let denyStream = true;
    let failCdp = false;
    mockRpcTransport(async (req) => {
      const p = decodeParams(req);
      if (req.method === 'dev.remote_control.policy') return okResp({ allow_desktop_takeover: true });
      if (req.method === 'tool.cu.action') {
        cuActions.push(String(p.action ?? ''));
        return p.action === 'stream_start' && denyStream ? okResp({ permission_denied: true, error: '未授予屏幕录制权限' }) : okResp({ ok: true });
      }
      if (req.method === 'tool.browser.cdp') {
        return failCdp
          ? { ok: false, error: { code: -206001, name: 'BF_TOOL_E_ACL_DENIED', message: '内置浏览器视图未就绪' } }
          : okResp({ result: { result: { type: 'string', value: 'BotFlow W2 CDP Target' } } });
      }
      if (req.method === 'dev.node.list') {
        return okResp({ nodes: [
          { device_id: 'dev-local', name: '本机电脑', online: true, role_tier: 20, device_form_factor: 'desktop', isLocal: true },
          { device_id: 'desk-remote-2', name: 'Lab-Linux', online: true, role_tier: 20, device_form_factor: 'desktop', is_managed: true },
          { device_id: 'headless-srv-3', name: 'GPU-Box', os: 'Linux', online: true, role_tier: 20, device_form_factor: 'desktop', headless: true },
        ] });
      }
      return okResp({ items: [], devices: [], rules: [] });
    });

    const tk = render(TakeoverSurface, { projId: 5, targetDeviceId: 'desk-9' });
    expect(screen.getByTestId('takeover-emergency-stop-btn').textContent?.trim()).toBe('结束');
    await waitFor(() => expect(screen.getByTestId('takeover-error-msg').textContent).toContain('未授予屏幕录制权限'));
    denyStream = false;
    await fireEvent.click(screen.getByTestId('takeover-connect-btn'));
    await pushRouter.handleMessage({ topic: TOPICS.TOPIC_TOOL_STATE, payload: { frame_data_url: 'data:image/png;base64,iVBORw0KGgo=', width: 1280, height: 720, frame_seq: 1 } });
    await waitFor(() => expect(screen.getByTestId('takeover-phase-badge').textContent).toContain('桌面直播中'));
    await fireEvent.click(screen.getByTestId('takeover-disconnect-btn'));
    await waitFor(() => expect(cuActions).toContain('stream_stop'));
    tk.unmount();

    const bt = render(BrowserTab, { projId: 9 });
    await fireEvent.click(screen.getByTestId('browser-cdp-inspect-btn'));
    expect((await screen.findByTestId('browser-cdp-info')).textContent).toContain('BotFlow W2 CDP Target');
    failCdp = true;
    await fireEvent.click(screen.getByTestId('browser-cdp-inspect-btn'));
    await waitFor(() => {
      expect(screen.queryByTestId('browser-cdp-info')).toBeNull();
      expect(screen.getByRole('alert').textContent).toContain('内置浏览器视图未就绪');
    });
    bt.unmount();

    pluginsStore.loaded = true;
    pluginsStore.plugins = [{ id: 'workspace-notes', name: '速记', version: '1.0.0', description: 'b', origin: 'bfplugin://workspace-notes', entryUrl: 'bfplugin://workspace-notes/index.html', enabled: true, trusted: true }];
    const pm = render(PluginManageCard);
    await fireEvent.click(screen.getByTestId('plugin-open-workspace-notes'));
    expect(routerStore.activePluginId).toBe('workspace-notes');
    expect(routerStore.activePane).toBe('plugin');
    pm.unmount();

    workspaceStore.projects = [makeProj({ managerBotId: 88 })];
    workspaceStore.bots = [makeBot({ id: 88, isManager: true })];
    clusterStore.nodes = [
      { deviceId: 'dev-local', name: '本机电脑', osLabel: 'macOS', deviceFormFactor: 'desktop', roleTier: ROLE_TIER.WORKSTATION, online: true, rttMs: 1, isLocal: true, isPrimary: true, remoteControlAllowed: true, headless: false, harnessCaps: {} },
      { deviceId: 'desk-remote-2', name: 'Lab-Linux', osLabel: 'Linux', deviceFormFactor: 'desktop', roleTier: ROLE_TIER.WORKSTATION, online: true, rttMs: 4, isLocal: false, isPrimary: false, remoteControlAllowed: true, headless: false, isManaged: true, harnessCaps: {} },
    ];
    routerStore.projId = 1; routerStore.selectedBotId = 88; routerStore.workbenchTab = 'devices';
    const wb = render(WorkbenchPane);
    expect((await screen.findByTestId('device-connect-btn-desk-remote-2')).getAttribute('data-connect-mode')).toBe('remote');
    expect((await screen.findByTestId('device-connect-btn-headless-srv-3')).getAttribute('data-connect-mode')).toBe('terminal');
    const openAfarSpy = vi.spyOn(remoteDeskStore, 'openAfarRemoteDesk').mockResolvedValue({ ok: true, sessionId: 'afar-s1' });
    await fireEvent.click(screen.getByTestId('device-connect-btn-desk-remote-2'));
    // BF-823: remote desktop opens Afar session directly (0 legacy CUA TakeoverSurface fallback)
    expect(openAfarSpy).toHaveBeenCalledWith(expect.objectContaining({ targetDeviceId: 'desk-remote-2', hostDeviceName: 'Lab-Linux' }));
    await fireEvent.click(screen.getByTestId('computer-back-btn'));
    expect(screen.getByTestId('computer-launchpad')).toBeTruthy();
    wb.unmount();

    // TC-BF610-L1-09: native openFileDialog src_path zero-copy import with 180s timeout + <input> fallback
    expect(extractImportBasename('/tmp/backups/mac-22mb.json')).toBe('mac-22mb.json');
    expect(extractImportBasename('backups\\win-22mb.json')).toBe('win-22mb.json');
    expect(extractImportBasename('   ')).toBe('backup.json');
    const openFileDialog = vi.fn(async () => ['/tmp/backups/mac-22mb.json']);
    mockHostBridge({ openFileDialog });
    const capturedReqs: RpcTransportRequest[] = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.import') {
        capturedReqs.push(req);
        return okResp({ imported: { projects: 5, bots: 12, convs: 40, msgs: 8500 }, skipped_duplicates: 1, backup_path: '/tmp/pre-bf610.db' });
      }
      return okResp({});
    });
    const callSpy = vi.spyOn(rpcClient, 'call');
    const sip = render(StorageImportPane);
    await fireEvent.click(screen.getByTestId('storage-import-backup-btn'));
    const report = await screen.findByTestId('import-report');
    expect(report.textContent).toContain('消息 8500');
    expect(capturedReqs[0]?.timeoutMs).toBe(180_000);
    expect(decodeParams(capturedReqs[0]!)).toMatchObject({ src_path: '/tmp/backups/mac-22mb.json' });
    expect('payload_json' in decodeParams(capturedReqs[0]!)).toBe(false);

    openFileDialog.mockRejectedValueOnce(new Error('文件对话框打开失败'));
    await fireEvent.click(screen.getByTestId('storage-import-backup-btn'));
    await waitFor(() => expect(screen.getByTestId('storage-backup-card').querySelector('[role="status"]')?.textContent).toContain('文件对话框打开失败'));

    mockHostBridge(null);
    callSpy.mockClear();
    const fileInput = screen.getByTestId('import-file-input') as HTMLInputElement;
    const f = new File([JSON.stringify({ version: 3, projects: [{ proj_uid: 'p1', name: 'Inline' }] })], 'small.json', { type: 'application/json' });
    Object.defineProperty(f, 'text', { configurable: true, value: async () => JSON.stringify({ version: 3, projects: [{ proj_uid: 'p1', name: 'Inline' }] }) });
    await fireEvent.change(fileInput, { target: { files: [f] } });
    await waitFor(() => expect(callSpy.mock.calls.find(([m]) => m === 'chat.import')?.[2]).toEqual({ timeoutMs: 180_000 }));
    sip.unmount();
  });
});
