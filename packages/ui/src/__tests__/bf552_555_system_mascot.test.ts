import { fireEvent, render, screen } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import MessageBubble from '../components/chat/MessageBubble.svelte';
import SystemNoticeCard from '../components/chat/SystemNoticeCard.svelte';
import {
  readBatchReviewNotice,
  resolveSystemNoticeBotName,
} from '../components/chat/system_notice_parser';
import TurnTraceRow from '../components/chat/TurnTraceRow.svelte';
import HandoffDivider from '../components/chat/HandoffDivider.svelte';
import {
  getSystemMascotAvatarJson,
  getSystemMascotLook,
  parseMajorMinor,
  resolveSystemMascotAccessory,
  SYSTEM_MASCOT_COLOR,
  SYSTEM_MASCOT_EYES,
  SYSTEM_MASCOT_SHAPE,
} from '../components/common/system_mascot';
import { workspaceStore } from '../bindings/workspace.svelte';

describe('BF-555: Official orange cloud system mascot + major.minor outfit + SystemNoticeCard', () => {
  afterEach(() => {
    workspaceStore.bots = [];
  });

  it('TC-W4-555-L1-01: deterministic major.minor outfit ignores patch churn and handles malformed versions', () => {
    const v300 = getSystemMascotLook('3.0.0');
    const v307 = getSystemMascotLook('3.0.7');
    const v310 = getSystemMascotLook('3.1.0');
    const v319rc = getSystemMascotLook('3.1.9-rc1');
    const v320 = getSystemMascotLook('3.2.0');
    const v401 = getSystemMascotLook('4.0.1');
    const empty = getSystemMascotLook('');
    const invalid = getSystemMascotLook('not-a-semver');

    for (const look of [v300, v307, v310, v319rc, v320, v401, empty, invalid]) {
      expect(look.shape).toBe(SYSTEM_MASCOT_SHAPE);
      expect(look.color).toBe(SYSTEM_MASCOT_COLOR);
      expect(look.color).toBe('#FF8A3D');
      expect(look.eyes).toBe(SYSTEM_MASCOT_EYES);
      expect(look.eyewear).toBeNull();
      expect(look.accessories).toHaveLength(1);
    }

    // Same major.minor with different patches must match identically
    expect(v300.accessories).toEqual(v307.accessories);
    expect(v310.accessories).toEqual(v319rc.accessories);
    expect(getSystemMascotAvatarJson('3.0.0')).toBe(getSystemMascotAvatarJson('3.0.7'));

    // Formula verification: (major * 31 + minor) % 8
    expect(resolveSystemMascotAccessory('3.0.0')).toBe('hoodie'); // 93 % 8 = 5
    expect(resolveSystemMascotAccessory('3.1.0')).toBe('vest'); // 94 % 8 = 6
    expect(resolveSystemMascotAccessory('3.2.0')).toBe('beret_small'); // 95 % 8 = 7
    expect(resolveSystemMascotAccessory('4.0.1')).toBe('beanie'); // 124 % 8 = 4
    expect(v300.accessories[0]).not.toBe(v310.accessories[0]);
    expect(v310.accessories[0]).not.toBe(v320.accessories[0]);

    // Fallback on invalid strings
    expect(parseMajorMinor('')).toEqual({ major: 3, minor: 0 });
    expect(parseMajorMinor('invalid')).toEqual({ major: 3, minor: 0 });
    expect(empty.accessories).toEqual(v300.accessories);
    expect(invalid.accessories).toEqual(v300.accessories);
  });

  it('TC-W4-555-L1-02: renders SystemNoticeCard mascot ONLY for ordinary system messages, never for turn_trace, handoff, or normal assistant', async () => {
    // 1) Ordinary system message -> SystemNoticeCard + orange cloud mascot + 系统通知 badge
    const sysView = render(MessageBubble, {
      msg: {
        key: 'sys-1',
        id: 701,
        convId: 1,
        convSeq: 1,
        senderRole: 'system',
        senderName: '系统',
        content: '配置已热更新，无需重启。',
        status: 'SENT',
        createdAtMs: Date.now(),
      },
    });
    // BF-874: ordinary system notice defaults to collapsed bar; clicking expands full SystemNoticeCard
    const collapsedBar701 = screen.getByTestId('system-notice-collapsed-701');
    expect(collapsedBar701.getAttribute('aria-expanded')).toBe('false');
    expect(screen.getByTestId('system-mascot-avatar-701')).toBeTruthy();
    expect(screen.getByTestId('system-notice-badge-701').textContent).toContain('系统通知');
    await fireEvent.click(collapsedBar701);

    expect(screen.getByTestId('system-notice-card-701')).toBeTruthy();
    expect(screen.getByTestId('system-mascot-avatar-701')).toBeTruthy();
    expect(screen.getByTestId('system-notice-badge-701').textContent).toContain('系统通知');
    expect(screen.getByTestId('system-notice-body-701').textContent).toContain('配置已热更新');
    expect(screen.queryByTestId('msg-quick-regen-701')).toBeNull();
    sysView.unmount();

    // 2) turn_trace -> compact TurnTraceRow, never mascot
    const traceView = render(TurnTraceRow, {
      msg: {
        key: 'trace-1',
        id: 702,
        convId: 1,
        convSeq: 2,
        msgKind: 'turn_trace',
        isTurnTrace: true,
        senderRole: 'assistant',
        senderName: 'Bot',
        content: '',
        traceStepCount: 2,
        traceThinkingMs: 1200,
        status: 'SENT',
        createdAtMs: Date.now(),
      },
    });
    expect(screen.queryByTestId('system-mascot-avatar-702')).toBeNull();
    expect(screen.queryByTestId('system-notice-card-702')).toBeNull();
    traceView.unmount();

    // 3) session_handoff -> HandoffDivider, never mascot
    const handoffView = render(HandoffDivider, {
      msg: {
        key: 'hf-1',
        id: 703,
        convId: 1,
        convSeq: 3,
        msgKind: 'session_handoff',
        senderRole: 'system',
        senderName: '系统',
        content: '交接摘要',
        cardMeta: { kind: 'handoff', reason: 'auto', summary: '交接摘要' },
        status: 'SENT',
        createdAtMs: Date.now(),
      },
    });
    expect(screen.queryByTestId('system-mascot-avatar-703')).toBeNull();
    expect(screen.queryByTestId('system-notice-card-703')).toBeNull();
    handoffView.unmount();

    // 4) Ordinary assistant -> normal MessageBubble, never SystemNoticeCard
    const botView = render(MessageBubble, {
      msg: {
        key: 'bot-1',
        id: 704,
        convId: 1,
        convSeq: 4,
        senderRole: 'assistant',
        senderBotId: 10,
        senderName: '架构师',
        content: '方案已完成。',
        status: 'SENT',
        createdAtMs: Date.now(),
      },
    });
    expect(screen.queryByTestId('system-notice-card-704')).toBeNull();
    expect(screen.queryByTestId('system-mascot-avatar-704')).toBeNull();
    expect(screen.getByTestId('msg-bubble-704').textContent).toContain('方案已完成');
    botView.unmount();
  });

  it('SystemNoticeCard parses [批次提审汇总 #N], translates [bot=id] via workspaceStore with fallback, and toggles 2-line detail folding', async () => {
    workspaceStore.bots = [
      {
        id: 86866,
        projId: 1,
        groupId: null,
        name: '冷盲质检官',
        role: 'qa',
        vendor: 'claude',
        model: 'claude-sonnet-4-6',
        reasoningTier: 'high',
        permMode: 'default',
        isManager: false,
        sortOrder: 0,
        hidden: false,
        pinned: false,
        handoffSummary: '',
        execDeviceId: 'dev_local',
        bindEpoch: 1,
        extraDirs: [],
      },
    ];

    const batchReview = {
      batchId: 19,
      doneCount: 2,
      totalCount: 2,
      statusNote: '已达标，请统一验收或驳回',
      truncated: false,
      items: [
        { taskId: 11468, botId: 86866, title: 'W4 S0 终核审计', status: 'REVIEW', detail: '4 P0 + 4 P1 + 3 P2 全部清零，第2行补充细节与第3行验证回执' },
        { taskId: 11469, botId: 99999, title: '未知岗位回执', status: 'REVIEW', detail: '兜底名称验证' },
      ],
    };

    const parsed = readBatchReviewNotice({ batchReview });
    expect(parsed).not.toBeNull();
    expect(parsed?.batchId).toBe(19);
    expect(parsed?.doneCount).toBe(2);
    expect(parsed?.totalCount).toBe(2);
    expect(parsed?.items).toHaveLength(2);
    expect(resolveSystemNoticeBotName(86866, (id) => workspaceStore.getBot(id)?.name)).toBe('冷盲质检官');
    expect(resolveSystemNoticeBotName(99999, (id) => workspaceStore.getBot(id)?.name)).toBe('协作成员');

    const view = render(SystemNoticeCard, {
      msg: {
        key: 'sys-batch-19',
        id: 810,
        convId: 1,
        convSeq: 10,
        senderRole: 'system',
        senderName: '系统',
        content: '批次提审汇总',
        status: 'SENT',
        createdAtMs: Date.now(),
        batchReview,
      } as never,
      timeLabel: '12/15 21:30',
      mascotVersion: '3.1.2',
    });

    // BF-874: ordinary batch notice starts collapsed; click to inspect batch pill & task folding
    const collapsedBar810 = screen.getByTestId('system-notice-collapsed-810');
    expect(collapsedBar810.getAttribute('aria-expanded')).toBe('false');
    await fireEvent.click(collapsedBar810);

    const pillText = screen.getByTestId('system-notice-batch-pill-810').textContent ?? '';
    expect(pillText).toContain('批次提审汇总');
    expect(pillText).not.toContain('#19');
    expect(pillText).toContain('2/2');
    expect(pillText).toContain('待验收');
    expect(screen.getByTestId('system-notice-task-11468').textContent).not.toContain('#11468');
    expect(screen.getByTestId('system-notice-task-status-11468').textContent).toBe('待验收');
    expect(screen.getByTestId('system-notice-task-bot-11468').textContent).toBe('冷盲质检官');
    expect(screen.getByTestId('system-notice-task-bot-11469').textContent).toBe('协作成员');

    const toggle = screen.getByTestId('system-notice-task-toggle-11468');
    expect(screen.getByTestId('system-notice-task-detail-11468').classList.contains('is-expanded')).toBe(false);
    expect(toggle.getAttribute('aria-expanded')).toBe('false');

    await fireEvent.click(toggle);
    expect(screen.getByTestId('system-notice-task-detail-11468').classList.contains('is-expanded')).toBe(true);
    expect(toggle.getAttribute('aria-expanded')).toBe('true');

    await fireEvent.click(toggle);
    expect(screen.getByTestId('system-notice-task-detail-11468').classList.contains('is-expanded')).toBe(false);
    expect(toggle.getAttribute('aria-expanded')).toBe('false');
    view.unmount();
  });
});
