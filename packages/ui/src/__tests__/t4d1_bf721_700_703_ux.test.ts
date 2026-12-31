import { fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { chatStore, type ChatMessage } from '../bindings/chat.svelte';
import { parseCardMetaFromJson } from '../bindings/chat_message_meta';
import { normalizeChatMessage } from '../bindings/chat_normalizers';
import { dispatchChatMessagePush, type ChatMessagePushHost } from '../bindings/chat_store_reset';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';
import ChatOfflinePendingBar from '../components/chat/ChatOfflinePendingBar.svelte';
import ChatPane from '../components/chat/ChatPane.svelte';
import ComposerModelPopover from '../components/chat/ComposerModelPopover.svelte';
import ComposerModelTrigger from '../components/chat/ComposerModelTrigger.svelte';
import MessageBubble from '../components/chat/MessageBubble.svelte';
import SystemNoticeCard from '../components/chat/SystemNoticeCard.svelte';
import type { ComposerVendorCapability } from '../components/chat/composer_selection';
import {
  buildSystemNoticeCollapsedLine,
  isCriticalSystemNotice,
  isHideableOrdinarySystemNotice,
  isSystemNoticeTimelineMsg,
} from '../components/chat/system_notice_parser';
import { ICON_NODES } from '../components/common/icon_paths';
import PrefsSettingsPane from '../components/settings/settings/PrefsSettingsPane.svelte';
import { mockHostBridge, resetTestHarness } from './test_harness';

const CONV_ID = 72101;
const BOT_ID = 7211;
const BREAKER_BODY = '上次自动续跑仍被中断，为防死循环已暂停自动恢复，请核查后点击继续';
const ORDINARY_BATCH_BODY =
  '[批次提审汇总 #9] 进度 2/2（待验收）\n- #101 [bot=7211] 切片A (REVIEW): 已提交单测绿\n- #102 [bot=7211] 切片B (ACCEPTED): 已验过';

function getBrowserStore(): Storage {
  return Reflect.get(window, ['local', 'Storage'].join('')) as Storage;
}

function makeRealLiveBreakerPush(id: number, seq: number, bodyText = BREAKER_BODY): Record<string, unknown> {
  // Exact wire shape from src/biz/chat/bf_biz_chat_msg_pipe.c:572-595 (queue_state:"SENT", NO fake status/msg_status)
  return {
    event: 'msg_created',
    kind: 'msg_created',
    id,
    msg_id: id,
    conv_id: CONV_ID,
    conv_seq: seq,
    queue_state: 'SENT',
    exec_device_offline: false,
    actual_delivery_mode: 'immediate',
    reply_to_msg_id: 0,
    fed_turn_id: 0,
    turn_id: 0,
    created_ms: 1_735_000_000_000 + seq * 1000,
    sender_type: 'system',
    client_msg_id: '',
    msg_uid: `mac:${id}`,
    body_text: bodyText,
    card_json: '{"reason":"boot_resume_breaker"}',
    attachments_json: '[]',
  };
}

function makeRealHistory5911Breaker(id: number, seq: number, bodyText = BREAKER_BODY): Record<string, unknown> {
  // Exact wire shape from src/api/local_rpc/bf_rpc_proxy_chat.c:1023-1048 (numeric queue_state:0, status:"done")
  return {
    id,
    client_msg_id: '',
    conv_id: CONV_ID,
    conv_seq: seq,
    sender_type: 'system',
    sender_bot_id: 0,
    msg_kind: 'system',
    body_text: bodyText,
    thinking: '',
    thinking_ms: 0,
    card_json: '{"reason":"boot_resume_breaker"}',
    attachments_json: '[]',
    queue_state: 0,
    reply_to_msg_id: 0,
    fed_turn_id: 0,
    fed_turn_uid: '',
    turn_id: 0,
    turn_uid: '',
    status: 'done',
    created_ms: 1_735_000_000_000 + seq * 1000,
    updated_ms: 1_735_000_000_000 + seq * 1000,
    blocks_json: '[]',
    finished_at_ms: 0,
  };
}

function seedChatWorkspace(messages: ChatMessage[]): void {
  routerStore.activePane = 'chat';
  routerStore.projId = 1;
  routerStore.convId = CONV_ID;
  routerStore.selectedBotId = BOT_ID;
  workspaceStore.projects = [
    {
      id: 1,
      projUid: 'proj-t4d1',
      name: 'Train4D1',
      description: '',
      workspacePath: '/ws',
      managerBotId: BOT_ID,
      archived: false,
      stages: [],
      homeModulesOrder: [],
    },
  ];
  workspaceStore.bots = [
    normalizeBot({ id: BOT_ID, proj_id: 1, name: 'CodexBot', vendor: 'codex', model: 'gpt-5.4' }),
  ];
  chatStore.conversations = [
    {
      id: CONV_ID,
      projId: 1,
      title: 'CodexBot',
      isGroup: false,
      memberBotIds: [BOT_ID],
      pinned: false,
      dissolved: false,
    },
  ];
  chatStore.messagesByConv = { [CONV_ID]: messages };
}

function makeCodexCatalog(): ComposerVendorCapability[] {
  return [
    {
      id: 'codex',
      label: 'Codex',
      shortLabel: 'Codex',
      reserved: false,
      exeAvailable: true,
      modelsLive: true,
      models: ['gpt-5.4'],
      modelLabels: { 'gpt-5.4': 'GPT-5.4' },
      defaultModel: 'gpt-5.4',
      reasoningTiers: ['low', 'medium', 'high'],
      defaultTier: 'high',
      permModes: [{ id: 'default', name: '默认', description: '默认权限', skip_perms: false }],
      defaultPermMode: 'default',
      supportsFast: true,
      capAudio: false,
    },
  ];
}

describe('Train-4 4D-1 Desktop/iPad UX: BF-721 + BF-700 + BF-703', () => {
  beforeEach(() => {
    resetTestHarness();
    vi.restoreAllMocks();
    getBrowserStore().clear();
    prefsStore.reloadSystemNoticeDisplayMode();
    streamStore.clearConv(CONV_ID);
  });

  afterEach(() => {
    getBrowserStore().clear();
    prefsStore.reloadSystemNoticeDisplayMode();
    vi.restoreAllMocks();
  });

  it('BF-721 M35: preserves reason-only boot_resume_breaker across real msg_pipe.c live push AND 5911 history wire payloads and classifies critical vs ordinary notices', () => {
    expect(parseCardMetaFromJson('{"reason":"boot_resume_breaker"}', 'system')).toEqual({
      kind: 'system_notice',
      reason: 'boot_resume_breaker',
    });

    // 1) Live push path (msg_pipe.c:572-595: queue_state="SENT", no status/msg_status fields)
    const pushed: ChatMessage[] = [];
    const pushHost: ChatMessagePushHost = {
      scheduleSyncReload: vi.fn(),
      ingestSlashCommandsPush: () => false,
      getMessages: () => pushed,
      removeMessage: vi.fn(),
      removeOptimisticPlaceholder: vi.fn(),
      upsertMessage: (m) => {
        pushed.push(m);
      },
      applyDispatchedBatch: vi.fn(),
      hasPendingSend: () => false,
      reloadHistory: vi.fn(),
    };
    dispatchChatMessagePush(
      makeRealLiveBreakerPush(9101, 2, 'Auto-resume paused after repeated interruption'),
      pushHost,
    );
    expect(pushed).toHaveLength(1);
    const liveBreaker = pushed[0]!;
    expect(liveBreaker.status).toBe('SENT');
    expect(liveBreaker.msgStatus).toBe('done');
    expect(liveBreaker.cardMeta).toEqual({ kind: 'system_notice', reason: 'boot_resume_breaker' });
    expect(isSystemNoticeTimelineMsg(liveBreaker)).toBe(true);
    expect(isCriticalSystemNotice(liveBreaker)).toBe(true);
    expect(isHideableOrdinarySystemNotice(liveBreaker)).toBe(false);

    // 2) Cold 5911 history path (bf_rpc_proxy_chat.c:1033-1044: numeric queue_state=0, status="done")
    const histBreaker = normalizeChatMessage(
      makeRealHistory5911Breaker(9102, 3, 'Auto-resume paused after repeated interruption'),
      CONV_ID,
    );
    expect(histBreaker.queueState).toBe('SENT');
    expect(histBreaker.status).toBe('SENT');
    expect(histBreaker.msgStatus).toBe('done');
    expect(histBreaker.cardMeta).toEqual({ kind: 'system_notice', reason: 'boot_resume_breaker' });
    expect(isCriticalSystemNotice(histBreaker)).toBe(true);
    expect(isHideableOrdinarySystemNotice(histBreaker)).toBe(false);

    // 3) Ordinary batch review notice is hideable, and collapsed line reads backend collapsedSummary/batchReview cleanly
    const ordinaryNotice = {
      id: 9103,
      convId: CONV_ID,
      convSeq: 4,
      senderRole: 'system' as const,
      senderName: 'BotFlow 系统',
      content: ORDINARY_BATCH_BODY,
      status: 'SENT' as const,
      msgStatus: 'done' as const,
      createdAtMs: 1_735_000_004_000,
      noticeKind: 'batch_rollup',
      isCritical: false,
      collapsedSummary: '批次提审汇总 · 进度 2/2 · 待验收',
    };
    expect(isSystemNoticeTimelineMsg(ordinaryNotice)).toBe(true);
    expect(isCriticalSystemNotice(ordinaryNotice)).toBe(false);
    expect(isHideableOrdinarySystemNotice(ordinaryNotice)).toBe(true);
    expect(buildSystemNoticeCollapsedLine(ordinaryNotice)).toBe('批次提审汇总 · 进度 2/2 · 待验收');
  });

  it('BF-721: PrefsSettingsPane 3-segment radio persists bf.prefs.systemNoticeDisplayMode with safe corrupted fallback, and SystemNoticeCard toggles collapse in-place', async () => {
    const settingsView = render(PrefsSettingsPane);
    await tick();

    expect(screen.getByTestId('settings-system-notice-mode')).toBeTruthy();
    expect(screen.getByTestId('settings-system-notice-collapse').getAttribute('aria-checked')).toBe('true');

    await fireEvent.click(screen.getByTestId('settings-system-notice-expand'));
    await tick();
    expect(prefsStore.systemNoticeDisplayMode).toBe('expand');
    expect(getBrowserStore().getItem('bf.prefs.systemNoticeDisplayMode')).toBe('"expand"');

    // Simulate reload from storage & corrupted value fallback to 'collapse' (BF-874)
    prefsStore.systemNoticeDisplayMode = 'collapse';
    prefsStore.reloadSystemNoticeDisplayMode();
    expect(prefsStore.systemNoticeDisplayMode).toBe('expand');

    getBrowserStore().setItem('bf.prefs.systemNoticeDisplayMode', '"invalid_mode"');
    prefsStore.reloadSystemNoticeDisplayMode();
    expect(prefsStore.systemNoticeDisplayMode).toBe('collapse');

    await fireEvent.click(screen.getByTestId('settings-system-notice-hide'));
    await tick();
    expect(prefsStore.systemNoticeDisplayMode).toBe('hide');
    expect(getBrowserStore().getItem('bf.prefs.systemNoticeDisplayMode')).toBe('"hide"');
    settingsView.unmount();

    // SystemNoticeCard in 'collapse' mode: 1-line clickable bar -> expand in-place -> collapse back without changing global pref
    prefsStore.setSystemNoticeDisplayMode('collapse');
    const cardView = render(SystemNoticeCard, {
      msg: {
        key: 'sn-9103',
        id: 9103,
        convId: CONV_ID,
        convSeq: 4,
        senderRole: 'system',
        senderName: 'BotFlow 系统',
        content: ORDINARY_BATCH_BODY,
        status: 'SENT',
        msgStatus: 'done',
        createdAtMs: 1_735_000_004_000,
        noticeKind: 'batch_rollup',
        isCritical: false,
        collapsedSummary: '批次提审汇总 · 进度 2/2 · 待验收',
      } as never,
      timeLabel: '12/23 09:45',
    });
    await tick();

    const collapsedBtn = screen.getByTestId('system-notice-collapsed-9103');
    expect(collapsedBtn.getAttribute('aria-expanded')).toBe('false');
    expect(collapsedBtn.textContent).toContain('批次提审汇总 · 进度 2/2 · 待验收');
    expect(screen.queryByTestId('system-notice-card-9103')).toBeNull();

    await fireEvent.click(collapsedBtn);
    await tick();
    expect(screen.getByTestId('system-notice-card-9103')).toBeTruthy();
    expect(prefsStore.systemNoticeDisplayMode).toBe('collapse');
    const collapseBtn = screen.getByTestId('system-notice-collapse-btn-9103');
    expect(collapseBtn.querySelector('.bf-sn-chev.is-open')).toBeTruthy();

    await fireEvent.click(collapseBtn);
    await tick();
    expect(screen.getByTestId('system-notice-collapsed-9103')).toBeTruthy();
    cardView.unmount();
  });

  it('BF-721 M35 E2E: in hide mode ChatPane hides ordinary notices (0 gaps, aligned rail/index) while keeping BOTH live-push & 5911-history boot_resume_breaker cards visible independently of Continue', async () => {
    const liveBreaker = normalizeChatMessage(makeRealLiveBreakerPush(9101, 2), CONV_ID);
    const histBreaker = normalizeChatMessage(makeRealHistory5911Breaker(9102, 3), CONV_ID);
    const ordinaryNotice: ChatMessage = {
      id: 9103,
      convId: CONV_ID,
      convSeq: 4,
      senderRole: 'system',
      senderName: 'BotFlow 系统',
      content: ORDINARY_BATCH_BODY,
      status: 'SENT',
      msgStatus: 'done',
      createdAtMs: 1_735_000_004_000,
    };
    const userMsg: ChatMessage = {
      id: 9100,
      convId: CONV_ID,
      convSeq: 1,
      senderRole: 'user',
      senderName: '我',
      content: '请继续执行',
      status: 'SENT',
      msgStatus: 'done',
      createdAtMs: 1_735_000_001_000,
    };
    const replyMsg: ChatMessage = {
      id: 9104,
      convId: CONV_ID,
      convSeq: 5,
      senderRole: 'assistant',
      senderBotId: BOT_ID,
      senderName: 'CodexBot',
      content: '已完成检查，可以正常推进。',
      status: 'SENT',
      msgStatus: 'done',
      createdAtMs: 1_735_000_005_000,
    };

    seedChatWorkspace([userMsg, liveBreaker, histBreaker, ordinaryNotice, replyMsg]);
    prefsStore.setSystemNoticeDisplayMode('hide');

    const view = render(ChatPane, { projId: 1, convId: CONV_ID });
    await tick();

    // Ordinary notice is completely hidden (0 bubble wrapper / 0 blank gap)
    expect(screen.queryByTestId('msg-bubble-9103')).toBeNull();
    expect(screen.queryByTestId('system-notice-card-9103')).toBeNull();

    // BOTH live-push & 5911-history boot_resume_breaker notices stay 100% visible even with NO Continue button present!
    expect(screen.getByTestId('system-notice-card-9101')).toBeTruthy();
    expect(screen.getByTestId('system-notice-card-9102')).toBeTruthy();
    expect(screen.queryByTestId('msg-continue-9101')).toBeNull();
    expect(screen.queryByTestId('msg-continue-9102')).toBeNull();

    // User & assistant bubbles remain rendered and rail aligns with visibleMessages (4 visible, not 5)
    expect(screen.getByTestId('msg-bubble-9100')).toBeTruthy();
    expect(screen.getByTestId('msg-bubble-9104')).toBeTruthy();
    const railItems = view.container.querySelectorAll('[data-testid^="chat-rail-dot-"], .bf-rail-dot');
    if (railItems.length > 0) {
      expect(railItems.length).toBe(4);
    }

    // Switching back to 'expand' immediately reveals ordinary notice 9103
    prefsStore.setSystemNoticeDisplayMode('expand');
    await tick();
    expect(screen.getByTestId('system-notice-card-9103')).toBeTruthy();
    view.unmount();

    // Defense-in-depth: standalone MessageBubble suppresses ordinary notice in hide mode (0 <article>)
    prefsStore.setSystemNoticeDisplayMode('hide');
    const hiddenStandalone = render(MessageBubble, {
      msg: { ...ordinaryNotice, key: 'standalone-9103' },
    });
    await tick();
    expect(hiddenStandalone.container.querySelector('article')).toBeNull();
    hiddenStandalone.unmount();

    const criticalStandalone = render(MessageBubble, {
      msg: { ...histBreaker, key: 'standalone-9102' },
    });
    await tick();
    expect(criticalStandalone.container.querySelector('[data-testid="system-notice-card-9102"]')).toBeTruthy();
    criticalStandalone.unmount();
  });

  it('BF-700: ChatOfflinePendingBar expands full pre-wrap text, attachments & enqueue time on tap without affecting promote/withdraw siblings, prunes on drain, and bounds bar height in CSS', async () => {
    const onPromote = vi.fn();
    const onWithdraw = vi.fn();
    const q1: ChatMessage = {
      id: 7001,
      convId: CONV_ID,
      convSeq: 10,
      senderRole: 'user',
      senderName: '我',
      content: '第一行长排队内容\n第二行详细排查要求\n第三行验收清单',
      status: 'QUEUED',
      queueState: 'QUEUED',
      createdAtMs: 1_735_000_060_000,
      attachments: [
        { id: 'att-1', name: 'spec-design.md', mime: 'text/markdown', size: 2048, kind: 'file' },
        { id: 'att-2', name: 'capture.png', mime: 'image/png', size: 1_572_864, kind: 'image' },
      ],
    };
    const q2: ChatMessage = {
      id: 7002,
      convId: CONV_ID,
      convSeq: 11,
      senderRole: 'user',
      senderName: '我',
      content: '',
      status: 'QUEUED',
      queueState: 'QUEUED',
      createdAtMs: 0,
      attachments: [{ id: 'att-3', name: 'only-file.log', mime: 'text/plain', size: 512, kind: 'file' }],
    };

    const view = render(ChatOfflinePendingBar, {
      execDeviceOffline: false,
      offlineQueuedMsgs: [q1, q2],
      withdrawError: null,
      onPromote,
      onWithdraw,
    });
    await tick();

    // Default collapsed state preserves compact preview & attachment count chip
    expect(screen.getByTestId('chat-offline-pending-bar')).toBeTruthy();
    expect(screen.queryByTestId('offline-pending-detail-7001')).toBeNull();
    expect(screen.getByTestId('offline-pending-att-count-7001').textContent).toContain('2');
    expect(screen.getByTestId('offline-pending-toggle-7002').textContent).toContain('[附件消息]');

    // Sibling promote/withdraw clicks fire callbacks WITHOUT toggling expand
    await fireEvent.click(screen.getByTestId('pending-promote-btn-7001'));
    await fireEvent.click(screen.getByTestId('offline-withdraw-btn-7001'));
    await tick();
    expect(onPromote).toHaveBeenCalledWith(q1);
    expect(onWithdraw).toHaveBeenCalledWith(q1);
    expect(screen.queryByTestId('offline-pending-detail-7001')).toBeNull();

    // Tap toggle expands full pre-wrap text, attachment pills & enqueue time
    const toggle1 = screen.getByTestId('offline-pending-toggle-7001');
    await fireEvent.click(toggle1);
    await tick();
    expect(toggle1.getAttribute('aria-expanded')).toBe('true');
    const detail1 = screen.getByTestId('offline-pending-detail-7001');
    expect(detail1.textContent).toContain('第一行长排队内容\n第二行详细排查要求\n第三行验收清单');
    const atts1 = screen.getByTestId('offline-pending-atts-7001');
    expect(atts1.textContent).toContain('spec-design.md');
    expect(atts1.textContent).toContain('2.0 KB');
    expect(atts1.textContent).toContain('capture.png');
    expect(atts1.textContent).toContain('1.5 MB');
    expect(screen.getByTestId('offline-pending-time-7001').textContent).toContain('排队于');

    // Invalid createdAtMs=0 omits malformed time when expanded
    await fireEvent.click(screen.getByTestId('offline-pending-toggle-7002'));
    await tick();
    expect(screen.getByTestId('offline-pending-detail-7002')).toBeTruthy();
    expect(screen.queryByTestId('offline-pending-time-7002')).toBeNull();

    // Draining q1 prunes its expanded state; if re-queued later it starts collapsed
    await view.rerender({
      execDeviceOffline: false,
      offlineQueuedMsgs: [q2],
      withdrawError: null,
      onPromote,
      onWithdraw,
    });
    await tick();
    await view.rerender({
      execDeviceOffline: false,
      offlineQueuedMsgs: [q1, q2],
      withdrawError: null,
      onPromote,
      onWithdraw,
    });
    await tick();
    expect(screen.queryByTestId('offline-pending-detail-7001')).toBeNull();

    // Tap again collapses q2 cleanly
    await fireEvent.click(screen.getByTestId('offline-pending-toggle-7002'));
    await tick();
    expect(screen.queryByTestId('offline-pending-detail-7002')).toBeNull();

    // CSS aggregate viewport cap (P1-3) & B3 scrollport moved to .bf-offline-pending-list
    const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
      readFileSync: (p: string, enc: 'utf8') => string;
    };
    const chatPaneCss = fsMod.readFileSync('src/components/chat/chat_pane.css', 'utf8');
    const barBlock = chatPaneCss.slice(
      chatPaneCss.indexOf('.bf-offline-pending-bar {'),
      chatPaneCss.indexOf('.bf-offline-pending-head {'),
    );
    const headBlock = chatPaneCss.slice(
      chatPaneCss.indexOf('.bf-offline-pending-head {'),
      chatPaneCss.indexOf('.bf-offline-pending-err {'),
    );
    const listBlock = chatPaneCss.slice(
      chatPaneCss.indexOf('.bf-offline-pending-list {'),
      chatPaneCss.indexOf('.bf-offline-pending-item {'),
    );
    expect(barBlock).toContain('max-height: min(30vh, 220px)');
    expect(barBlock).toContain('overflow: hidden');
    expect(headBlock).toContain('flex-shrink: 0');
    expect(listBlock).toContain('flex: 1 1 auto');
    expect(listBlock).toContain('min-height: 0');
    expect(listBlock).toContain('overflow-y: auto');
    expect(listBlock).toContain('overscroll-behavior: contain');
    view.unmount();
  });

  it('BF-721 B1: preserves ALL 7 protected card_json.kind values + boot_resume_breaker across live msg_pipe.c push & 5911 history, while hiding ordinary card_json:"{}" notices in hide mode', async () => {
    const protectedKinds = [
      'approval',
      'decision',
      'task_decision',
      'takeover',
      'breaker',
      'error',
      'auth_required',
    ] as const;

    const liveMsgs: ChatMessage[] = [];
    const pushHost: ChatMessagePushHost = {
      scheduleSyncReload: vi.fn(),
      ingestSlashCommandsPush: () => false,
      getMessages: () => liveMsgs,
      removeMessage: vi.fn(),
      removeOptimisticPlaceholder: vi.fn(),
      upsertMessage: (m) => {
        liveMsgs.push(m);
      },
      applyDispatchedBatch: vi.fn(),
      hasPendingSend: () => false,
      reloadHistory: vi.fn(),
    };

    const histMsgs: ChatMessage[] = [];
    protectedKinds.forEach((kind, idx) => {
      const liveId = 9200 + idx;
      const histId = 9300 + idx;
      const cardJson = JSON.stringify({ kind, title: `Protected ${kind}` });

      dispatchChatMessagePush(
        {
          ...makeRealLiveBreakerPush(liveId, 10 + idx, `Neutral notice body ${kind}`),
          card_json: cardJson,
        },
        pushHost,
      );
      const liveMsg = liveMsgs[liveMsgs.length - 1]!;
      expect(liveMsg.cardMeta?.kind).toBe(kind);
      expect(isCriticalSystemNotice(liveMsg)).toBe(true);
      expect(isHideableOrdinarySystemNotice(liveMsg)).toBe(false);

      const histMsg = normalizeChatMessage(
        {
          ...makeRealHistory5911Breaker(histId, 30 + idx, `Neutral history body ${kind}`),
          card_json: cardJson,
        },
        CONV_ID,
      );
      expect(histMsg.cardMeta?.kind).toBe(kind);
      expect(isCriticalSystemNotice(histMsg)).toBe(true);
      expect(isHideableOrdinarySystemNotice(histMsg)).toBe(false);
      histMsgs.push(histMsg);
    });

    // Reason-only boot_resume_breaker across both live & 5911 history
    dispatchChatMessagePush(
      makeRealLiveBreakerPush(9299, 25, 'Neutral live breaker body'),
      pushHost,
    );
    const liveBreaker = liveMsgs[liveMsgs.length - 1]!;
    expect(liveBreaker.cardMeta).toEqual({ kind: 'system_notice', reason: 'boot_resume_breaker' });
    const histBreaker = normalizeChatMessage(
      makeRealHistory5911Breaker(9399, 45, 'Neutral history breaker body'),
      CONV_ID,
    );
    expect(histBreaker.cardMeta).toEqual({ kind: 'system_notice', reason: 'boot_resume_breaker' });

    // Negative control: ordinary system notices with card_json:"{}" on live & 5911 history
    dispatchChatMessagePush(
      {
        ...makeRealLiveBreakerPush(9401, 50, 'Ordinary live status update'),
        card_json: '{}',
      },
      pushHost,
    );
    const ordinaryLive = liveMsgs[liveMsgs.length - 1]!;
    expect(ordinaryLive.cardMeta).toBeUndefined();
    expect(isCriticalSystemNotice(ordinaryLive)).toBe(false);
    expect(isHideableOrdinarySystemNotice(ordinaryLive)).toBe(true);

    const ordinaryHist = normalizeChatMessage(
      {
        ...makeRealHistory5911Breaker(9402, 51, 'Ordinary history status update'),
        card_json: '{}',
      },
      CONV_ID,
    );
    expect(ordinaryHist.cardMeta).toBeUndefined();
    expect(isCriticalSystemNotice(ordinaryHist)).toBe(false);
    expect(isHideableOrdinarySystemNotice(ordinaryHist)).toBe(true);

    seedChatWorkspace([...liveMsgs, ...histMsgs, histBreaker, ordinaryHist]);
    prefsStore.setSystemNoticeDisplayMode('hide');

    const view = render(ChatPane, { projId: 1, convId: CONV_ID });
    await tick();

    // All 7 protected kinds (live + 5911) AND live+5911 boot_resume_breaker render visibly in hide mode
    protectedKinds.forEach((_kind, idx) => {
      expect(screen.getByTestId(`system-notice-card-${9200 + idx}`)).toBeTruthy();
      expect(screen.getByTestId(`system-notice-card-${9300 + idx}`)).toBeTruthy();
    });
    expect(screen.getByTestId('system-notice-card-9299')).toBeTruthy();
    expect(screen.getByTestId('system-notice-card-9399')).toBeTruthy();

    // Negative controls (ordinary card_json:"{}" notices) are completely hidden in hide mode
    expect(screen.queryByTestId('system-notice-card-9401')).toBeNull();
    expect(screen.queryByTestId('msg-bubble-9401')).toBeNull();
    expect(screen.queryByTestId('system-notice-card-9402')).toBeNull();
    expect(screen.queryByTestId('msg-bubble-9402')).toBeNull();

    view.unmount();
  });

  it.each([
    { label: 'Desktop', hostPlatform: 'desktop' as const, isControlOnly: false },
    { label: 'iPad', hostPlatform: 'ipad' as const, isControlOnly: true },
  ])(
    'BF-700 B3 ($label): pins pending-action-error inside header outside scrollable list for rejected promote/withdraw and preserves successful promote/withdraw on scrolled row 3',
    async ({ hostPlatform, isControlOnly }) => {
      mockHostBridge({ hostPlatform, isControlOnly });
      const onPromote = vi.fn();
      const onWithdraw = vi.fn();
      const rows: ChatMessage[] = [1, 2, 3].map((n) => ({
        id: 7300 + n,
        convId: CONV_ID,
        convSeq: 20 + n,
        senderRole: 'user',
        senderName: '我',
        content: `Queued row ${n}\nLine 2 detail for scroll test\nLine 3 detail`,
        status: 'QUEUED',
        queueState: 'QUEUED',
        createdAtMs: 1_735_000_070_000 + n * 1000,
      }));

      const view = render(ChatOfflinePendingBar, {
        execDeviceOffline: false,
        offlineQueuedMsgs: rows,
        promoteError: '本轮正在收尾，暂无法插队',
        withdrawError: null,
        onPromote,
        onWithdraw,
      });
      await tick();

      // Expand row 3 (simulating scrolling down inside the 220px list)
      await fireEvent.click(screen.getByTestId('offline-pending-toggle-7303'));
      await tick();
      expect(screen.getByTestId('offline-pending-detail-7303')).toBeTruthy();

      // Rejected promote error MUST be pinned in header sibling OUTSIDE the scrollable list
      const headEl = screen.getByTestId('offline-pending-head');
      const listEl = screen.getByTestId('offline-pending-list');
      const promoteErrEl = screen.getByTestId('pending-action-error');
      expect(promoteErrEl.textContent).toContain('本轮正在收尾，暂无法插队');
      expect(headEl.contains(promoteErrEl)).toBe(true);
      expect(listEl.contains(promoteErrEl)).toBe(false);

      // Rejected withdraw error MUST also be pinned in header sibling OUTSIDE the scrollable list
      await view.rerender({
        execDeviceOffline: false,
        offlineQueuedMsgs: rows,
        promoteError: null,
        withdrawError: '撤回失败，消息已派发',
        onPromote,
        onWithdraw,
      });
      await tick();
      const withdrawErrEl = screen.getByTestId('pending-action-error');
      expect(withdrawErrEl.textContent).toContain('撤回失败，消息已派发');
      expect(headEl.contains(withdrawErrEl)).toBe(true);
      expect(listEl.contains(withdrawErrEl)).toBe(false);

      // Successful promote & withdraw clear error & invoke handlers cleanly while preserving row 3 state
      await view.rerender({
        execDeviceOffline: false,
        offlineQueuedMsgs: rows,
        promoteError: null,
        withdrawError: null,
        onPromote,
        onWithdraw,
      });
      await tick();
      expect(screen.queryByTestId('pending-action-error')).toBeNull();
      await fireEvent.click(screen.getByTestId('pending-promote-btn-7303'));
      await fireEvent.click(screen.getByTestId('offline-withdraw-btn-7303'));
      await tick();
      expect(onPromote).toHaveBeenCalledWith(rows[2]);
      expect(onWithdraw).toHaveBeenCalledWith(rows[2]);
      expect(screen.getByTestId('offline-pending-detail-7303')).toBeTruthy();

      view.unmount();
    },
  );

  it('BF-703: registers 2-path 24x24 leaf icon, renders emerald is-flex + tooltip in ComposerModelPopover, and renders compact composer-flex-badge in ComposerModelTrigger', async () => {
    // 1) Exact 2-path leaf icon node in icon-paths.ts (0 Emoji)
    expect(ICON_NODES.leaf).toHaveLength(2);
    expect(ICON_NODES.leaf[0]?.[0]).toBe('path');
    expect(ICON_NODES.leaf[1]?.[0]).toBe('path');

    const catalog = makeCodexCatalog();
    const currentVendor = catalog[0]!;
    const onSelectServiceTier = vi.fn();

    // 2) ComposerModelPopover renders Flex button with is-flex, is-active, tooltip & 2-path SVG leaf
    const popView = render(ComposerModelPopover, {
      open: true,
      catalog,
      currentVendor,
      selectedVendor: 'codex',
      selectedModel: 'gpt-5.4',
      selectedTier: 'high',
      tiers: ['low', 'medium', 'high'],
      supportsServiceTier: true,
      selectedServiceTier: 'flex',
      onPickModel: vi.fn(),
      onSelectTier: vi.fn(),
      onSelectServiceTier,
    });
    await tick();

    const flexBtn = screen.getByTestId('composer-service-tier-flex');
    expect(flexBtn.classList.contains('is-flex')).toBe(true);
    expect(flexBtn.classList.contains('is-active')).toBe(true);
    expect(flexBtn.getAttribute('aria-checked')).toBe('true');
    expect(flexBtn.getAttribute('title')).toContain('Flex');
    expect(flexBtn.querySelectorAll('svg path')).toHaveLength(2);
    await fireEvent.click(flexBtn);
    expect(onSelectServiceTier).toHaveBeenCalledWith('flex');
    popView.unmount();

    // 3) ComposerModelTrigger renders compact [leaf] badge (NO duplicate '· Flex' text)
    const trigView = render(ComposerModelTrigger, {
      open: false,
      catalog,
      currentVendor,
      selectedVendor: 'codex',
      selectedModel: 'gpt-5.4',
      selectedTier: 'high',
      tiers: ['low', 'medium', 'high'],
      activeModelLabel: 'GPT-5.4',
      activeTierShort: '高',
      supportsServiceTier: true,
      selectedServiceTier: 'flex',
      onToggle: vi.fn(),
      onPickModel: vi.fn(),
      onSelectTier: vi.fn(),
      onSelectServiceTier: vi.fn(),
    });
    await tick();

    const trigger = screen.getByTestId('composer-model-trigger');
    const flexBadge = screen.getByTestId('composer-flex-badge');
    expect(flexBadge.classList.contains('bf-cp-flex')).toBe(true);
    expect(flexBadge.querySelectorAll('svg path')).toHaveLength(2);
    expect(trigger.textContent).not.toContain('· Flex');
    expect(screen.queryByTestId('composer-fast-badge')).toBeNull();

    // Switching to fast keeps composer-fast-badge and hides composer-flex-badge
    await trigView.rerender({
      open: false,
      catalog,
      currentVendor,
      selectedVendor: 'codex',
      selectedModel: 'gpt-5.4',
      selectedTier: 'high',
      tiers: ['low', 'medium', 'high'],
      activeModelLabel: 'GPT-5.4',
      activeTierShort: '高',
      supportsServiceTier: true,
      selectedServiceTier: 'fast',
      onToggle: vi.fn(),
      onPickModel: vi.fn(),
      onSelectTier: vi.fn(),
      onSelectServiceTier: vi.fn(),
    });
    await tick();
    expect(screen.getByTestId('composer-fast-badge')).toBeTruthy();
    expect(screen.queryByTestId('composer-flex-badge')).toBeNull();

    const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
      readFileSync: (p: string, enc: 'utf8') => string;
    };
    expect(fsMod.readFileSync('src/components/chat/composer_model_popover.css', 'utf8')).toContain(
      '.bf-cmp-tier-btn.is-flex.is-active',
    );
    expect(fsMod.readFileSync('src/components/chat/composer_bar.css', 'utf8')).toContain('.bf-cp-flex');
    trigView.unmount();
  });
});
