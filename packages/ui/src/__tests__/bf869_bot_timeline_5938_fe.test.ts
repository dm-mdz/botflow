import fs from 'node:fs';
import path from 'node:path';
import { cleanup, render, screen } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { prefsStore } from '../bindings/prefs.svelte';
import {
  fetchBotTimelinePage,
  resolveBotPerspectiveBadge,
} from '../components/chat/bot_perspective';
import { canContinueAssistantMsg } from '../components/chat/message_bubble_model';
import {
  buildSystemNoticeCollapsedLine,
  isCriticalSystemNotice,
  isHideableOrdinarySystemNotice,
  readBatchReviewNotice,
} from '../components/chat/system_notice_parser';
import { normalizeThoughtText } from '../components/chat/thought_format';
import {
  buildStyleBBlocks,
  classifyToolStep,
  normalizeRawToolSteps,
} from '../components/chat/turn_process_model';
import TurnProcessPanel from '../components/chat/TurnProcessPanel.svelte';
import SystemNoticeCard from '../components/chat/SystemNoticeCard.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

describe('BF-869 S7-1C-B1: 5938 Bot Timeline Keyset + Backend step_kind / notice_kind / can_continue', () => {
  beforeEach(() => {
    resetTestHarness();
    vi.restoreAllMocks();
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('T1: deletes 3 legacy client files, enforces slimmed LOC caps & drops thinking_dedupe from thought_format', () => {
    const chatDir = path.resolve(__dirname, '../components/chat');
    for (const dead of [
      'turn_step_classifier.ts',
      'bot_perspective_hydrate_queue.ts',
      'bot_perspective_timeline.ts',
    ]) {
      expect(fs.existsSync(path.join(chatDir, dead)), `${dead} should be deleted`).toBe(false);
    }
    const lineCount = (f: string) =>
      fs.readFileSync(path.join(chatDir, f), 'utf8').trimEnd().split(/\r?\n/).length;
    expect(lineCount('bot_perspective.ts')).toBeLessThanOrEqual(260);
    expect(lineCount('bot_perspective_hydrator.ts')).toBeLessThanOrEqual(55);
    expect(lineCount('system_notice_parser.ts')).toBeLessThanOrEqual(45);
    expect(lineCount('turn_process_model.ts')).toBeLessThanOrEqual(120);

    const thoughtSrc = fs.readFileSync(path.join(chatDir, 'thought_format.ts'), 'utf8');
    expect(thoughtSrc).not.toContain('thinking_dedupe');
    expect(normalizeThoughtText('**StepA****StepB**')).toBe('**StepA**\n**StepB**');
  });

  it('T2: fetchBotTimelinePage calls 5938 chat.bot_timeline.list with keyset cursor & parses conv_meta badges', async () => {
    const seenParams: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.bot_timeline.list') {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> };
        seenParams.push(parsed.params ?? {});
        return {
          ok: true,
          result: {
            bot_id: 88,
            proj_id: 5,
            has_more: true,
            next_cursor: { before_ts_ms: 1_700_000_010_000, before_msg_id: 501 },
            conv_meta: {
              '901': { title: 'DaoMaster', kind: 'dm_bot', is_group: false, cross_project: true, peer_proj_name: 'Dao' },
              '902': { title: 'CoreGroup', kind: 'group', is_group: true },
            },
            items: [
              {
                msg_id: 502,
                conv_id: 901,
                conv_kind: 'dm_bot',
                conv_title: 'DaoMaster',
                conv_seq: 12,
                sender_type: 'bot',
                sender_bot_id: 99,
                body_text: 'Cross-project ping',
                created_ms: 1_700_000_020_000,
              },
              {
                msg_id: 501,
                conv_id: 902,
                conv_kind: 'group',
                conv_title: 'CoreGroup',
                conv_seq: 4,
                sender_type: 'bot',
                sender_bot_id: 88,
                body_text: 'Group reply',
                created_ms: 1_700_000_010_000,
              },
            ],
          },
        };
      }
      return { ok: true, result: {} };
    });

    const page = await fetchBotTimelinePage({
      projId: 5,
      botId: 88,
      convKinds: ['dm_human', 'dm_bot', 'group'],
      cursor: { before_ts_ms: 1_700_000_099_000, before_msg_id: 999 },
      limit: 30,
    });
    expect(seenParams[0]).toEqual({
      proj_id: 5,
      bot_id: 88,
      conv_kinds: ['dm_human', 'dm_bot', 'group'],
      before_ts_ms: 1_700_000_099_000,
      before_msg_id: 999,
      limit: 30,
    });
    expect(page.hasMore).toBe(true);
    expect(page.nextCursor).toEqual({ before_ts_ms: 1_700_000_010_000, before_msg_id: 501 });
    expect(page.items).toHaveLength(2);
    expect(resolveBotPerspectiveBadge({ srcConv: null, anchorBot: null, alignRight: false, convMeta: page.convMeta[901] }))
      .toEqual({ label: '来自 DaoMaster', crossProjectName: 'Dao' });
    expect(resolveBotPerspectiveBadge({ srcConv: null, anchorBot: null, alignRight: true, convMeta: page.convMeta[902] }))
      .toEqual({ label: '回复 给 CoreGroup' });
  });

  it('T3: consumes backend step_kind/mcp_server/image_path/group_summary & keeps always_fold default (S1227-004817)', () => {
    const steps = normalizeRawToolSteps([
      { id: 's1', name: 'x', status: 'done', step_kind: 'tool_write', group_summary: '已更新 2 处文件' },
      { id: 's2', name: 'y', status: 'running', step_kind: 'tool_exec' },
      { id: 's3', name: 'z', status: 'done', step_kind: 'tool_agent' },
      { id: 's4', name: 'm', status: 'done', mcp_server: 'dao' },
      { id: 's5', name: 'img', status: 'done', image_path: '/tmp/out.png' },
    ]);
    expect(classifyToolStep(steps[0]!).category).toBe('edit_file');
    expect(classifyToolStep(steps[1]!).category).toBe('command');
    expect(classifyToolStep(steps[2]!).category).toBe('subagent');
    expect(classifyToolStep(steps[3]!).category).toBe('mcp');
    expect(classifyToolStep(steps[4]!).category).toBe('image');

    const blocks = buildStyleBBlocks(undefined, '', [steps[0]!]);
    expect(blocks[0]?.kind === 'group' && blocks[0].summary).toBe('已更新 2 处文件');

    prefsStore.setProcessFoldMode('always_fold');
    const panel = render(TurnProcessPanel, { status: 'streaming', reasoning: 'Analyzing...', toolSteps: [steps[1]!] });
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('false');
    expect(screen.queryByTestId('turn-tool-steps')).toBeNull();
    panel.unmount();
  });

  it('T4: consumes backend notice_kind/is_critical/collapsed_summary/batch_review & enforces can_continue + BF-639-D 3 guards', () => {
    expect(isCriticalSystemNotice({ senderRole: 'system', noticeKind: 'system_warn' })).toBe(true);
    expect(isCriticalSystemNotice({ senderRole: 'system', noticeKind: 'decision' })).toBe(true);
    expect(isCriticalSystemNotice({ senderRole: 'system', noticeKind: 'batch_rollup' })).toBe(false);
    expect(isCriticalSystemNotice({ senderRole: 'system', isCritical: true, noticeKind: 'other' })).toBe(true);
    expect(isHideableOrdinarySystemNotice({ senderRole: 'system', noticeKind: 'task_dispatch' })).toBe(true);

    const batchReview = {
      batchId: 7, doneCount: 3, totalCount: 3, statusNote: '待验收', truncated: false,
      items: [{ taskId: 701, botId: 10, title: 'S7', status: 'REVIEW', detail: 'done' }],
    };
    expect(readBatchReviewNotice({ batch_review: batchReview })).toEqual(batchReview);
    expect(buildSystemNoticeCollapsedLine({ collapsed_summary: 'Backend concise line' })).toBe('Backend concise line');

    const card = render(SystemNoticeCard, {
      msg: {
        key: 'sn-5938', id: 5938, convId: 1, convSeq: 1, senderRole: 'system',
        content: 'raw', status: 'SENT', createdAtMs: Date.now(),
        notice_kind: 'batch_rollup', is_critical: false, collapsed_summary: 'Backend summary 3/3', batch_review: batchReview,
      } as never,
    });
    expect(screen.getByTestId('system-notice-collapsed-5938').textContent).toContain('Backend summary 3/3');
    card.unmount();

    const base = { key: 'm1', id: 1, convId: 1, convSeq: 1, senderRole: 'assistant' as const, senderName: 'B', content: '', status: 'SENT' as const, createdAtMs: 1, aborted: true };
    expect(canContinueAssistantMsg({ msg: { ...base, can_continue: false } as never, isUser: false, isLatestAssistant: true, isBotBusy: false })).toBe(false);
    expect(canContinueAssistantMsg({ msg: { ...base, abortReason: 'user_stop', can_continue: true } as never, isUser: false, isLatestAssistant: true, isBotBusy: false })).toBe(false);
    expect(canContinueAssistantMsg({ msg: { ...base, abortReason: 'timeout', can_continue: true } as never, isUser: false, isLatestAssistant: true, isBotBusy: false })).toBe(true);
    expect(canContinueAssistantMsg({ msg: { ...base, abortReason: 'timeout', can_continue: true } as never, isUser: false, isLatestAssistant: true, isBotBusy: true })).toBe(false);
    expect(canContinueAssistantMsg({ msg: { ...base, abortReason: 'timeout', can_continue: true } as never, isUser: false, isLatestAssistant: false, isBotBusy: false })).toBe(false);
  });
});
