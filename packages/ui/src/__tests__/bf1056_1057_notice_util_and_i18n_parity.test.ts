import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { prefsStore } from '../bindings/prefs.svelte';
import { tasksStore, type TaskBoardUtilization } from '../bindings/tasks.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import type { ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import SystemNoticeCard from '../components/chat/SystemNoticeCard.svelte';
import { t } from '../lib/i18n/index.svelte';
import CompactMasterStage from '../shells/compact/CompactMasterStage.svelte';
import HomeTaskUtilizationBadge from '../shells/wide/home/HomeTaskUtilizationBadge.svelte';
import { resetTestHarness } from './test_harness';

const UI_SRC = path.resolve(process.cwd(), 'src');
const CJK_RE = /[\u4e00-\u9fff]/;

function makeNoticeMsg(id: number, content: string, extra?: Partial<ChatTimelineMsg>): ChatTimelineMsg {
  return {
    key: `msg-${id}`,
    id,
    convId: 101,
    convSeq: id,
    senderRole: 'system',
    senderName: 'BotFlow 系统',
    content,
    status: 'SENT',
    createdAtMs: Date.now(),
    msgStatus: 'done',
    ...extra,
  };
}

const UTIL_P1: TaskBoardUtilization = {
  effective_busy: 3, effective_total: 5, effective_pct: 60,
  total_busy: 3, total_bots: 7, total_pct: 43,
  excluded_roles: ['qa'], excluded_bot_ids: [102], updated_at_ms: 1735000010000,
};

const UTIL_P2: TaskBoardUtilization = {
  effective_busy: 1, effective_total: 4, effective_pct: 25,
  total_busy: 1, total_bots: 4, total_pct: 25,
  excluded_roles: [], excluded_bot_ids: [], updated_at_ms: 1735000011000,
};

describe('W7-E: P1 BF-1056 SystemNoticeCard Toggle + P1 BF-1057 Per-Project Load % + Full ZH/EN i18n Parity', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    prefsStore.setLang('zh-CN');
    prefsStore.setSystemNoticeDisplayMode('collapse');
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('BF-1056: ordinary (default-collapsed & default-expanded) AND isCritical batch notices all toggle expand <-> collapse cleanly', async () => {
    // 1) Ordinary notice under default collapse mode: starts collapsed -> expands -> collapses back
    const ordinary = makeNoticeMsg(5601, '普通系统同步通知正文');
    const v1 = render(SystemNoticeCard, { props: { msg: ordinary } });
    expect(screen.getByTestId('system-notice-collapsed-5601')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('system-notice-collapsed-5601'));
    await tick();
    expect(screen.getByTestId('system-notice-card-5601')).toBeTruthy();
    expect(screen.getByTestId('system-notice-collapse-btn-5601')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('system-notice-collapse-btn-5601'));
    await tick();
    expect(screen.getByTestId('system-notice-collapsed-5601')).toBeTruthy();
    v1.unmount();

    // 2) Ordinary notice under default expand mode: ALWAYS shows 收起 button & toggles cleanly
    const v2 = render(SystemNoticeCard, { props: { msg: ordinary, displayMode: 'expand' } });
    expect(screen.getByTestId('system-notice-card-5601')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('system-notice-collapse-btn-5601'));
    await tick();
    expect(screen.getByTestId('system-notice-collapsed-5601')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('system-notice-collapsed-5601'));
    await tick();
    expect(screen.getByTestId('system-notice-card-5601')).toBeTruthy();
    v2.unmount();

    // 3) Critical batch review notice (isCritical=true): starts expanded, has 收起 button, toggles collapsed <-> expanded
    const batch = makeNoticeMsg(
      5602,
      '批次提审汇总（2/2 已提交验收）',
      {
        isCritical: true,
        batchReview: {
          batchId: 77,
          doneCount: 2,
          totalCount: 2,
          statusNote: '已提交验收',
          truncated: false,
          items: [
            { taskId: 101, botId: 10, title: '完成接口联调', status: 'REVIEW', detail: 'L1 PASS' },
            { taskId: 102, botId: 11, title: '完成回归测试', status: 'REVIEW', detail: 'L1 PASS' },
          ],
        },
      },
    );
    const v3 = render(SystemNoticeCard, { props: { msg: batch } });
    expect(screen.getByTestId('system-notice-card-5602')).toBeTruthy();
    const collapseBtn = screen.getByTestId('system-notice-collapse-btn-5602');
    expect(collapseBtn.textContent).toContain('收起');
    await fireEvent.click(collapseBtn);
    await tick();
    expect(screen.getByTestId('system-notice-collapsed-5602')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('system-notice-collapsed-5602'));
    await tick();
    expect(screen.getByTestId('system-notice-card-5602')).toBeTruthy();
    v3.unmount();

    // Verify no $derived.by plain-variable mutation anti-pattern remains
    const src = fs.readFileSync(path.join(UI_SRC, 'components/chat/SystemNoticeCard.svelte'), 'utf8');
    expect(src).toContain("overrideState = $state<'expanded' | 'collapsed' | null>(null)");
    expect(src).not.toContain('collapseEpochSeq');
  });

  it('BF-1057: CompactMasterStage removes top-bar global utilization, renders concise per-project Load % badges opening each project whitelist without entering project; HomeTaskUtilizationBadge matches', async () => {
    workspaceStore.projects = [
      { id: 1, projUid: 'p1', name: 'Alpha', workspacePath: '/p1', archived: false, managerBotId: 101 } as never,
      { id: 2, projUid: 'p2', name: 'Beta', workspacePath: '/p2', archived: false, managerBotId: 201 } as never,
    ];
    workspaceStore.bots = [
      { id: 101, projId: 1, name: 'AlphaLead', role: 'director', vendor: 'agy', model: 'gemini', dmConvId: 901 } as never,
      { id: 102, projId: 1, name: 'AlphaQA', role: 'qa', vendor: 'codex', model: 'gpt-5', dmConvId: 902 } as never,
      { id: 201, projId: 2, name: 'BetaWorker', role: 'worker', vendor: 'agy', model: 'gemini', dmConvId: 903 } as never,
    ];
    tasksStore.utilizationByProj = { 1: UTIL_P1, 2: UTIL_P2 };
    const onSelectProject = vi.fn();
    const onOpenChat = vi.fn();

    const compact = render(CompactMasterStage, {
      props: { activeProjId: 1, onSelectProject, onOpenChat, onOpenBotSpace: vi.fn() },
    });
    await tick();

    // Top summary bar MUST NOT contain global utilization button or verbose 有效/总 string
    const summaryText = screen.getByTestId('phone-master-summary').textContent ?? '';
    expect(screen.queryByTestId('phone-master-utilization')).toBeNull();
    expect(summaryText).not.toContain('有效');
    expect(summaryText).not.toContain('总');

    // Per-project concise badges render in ZH (BF-1126 fraction running/total)
    const badge1 = screen.getByTestId('phone-proj-utilization-1');
    const badge2 = screen.getByTestId('phone-proj-utilization-2');
    expect(badge1.textContent?.trim()).toBe('负载 3/5');
    expect(badge2.textContent?.trim()).toBe('负载 1/4');

    // EN mode switches concisely to LD busy/total
    prefsStore.setLang('en-US');
    await tick();
    expect(badge1.textContent?.trim()).toBe('LD 3/5');
    expect(badge2.textContent?.trim()).toBe('LD 1/4');
    expect(screen.getByTestId('phone-master-summary').textContent ?? '').not.toMatch(CJK_RE);

    // Tapping project 2 badge opens project 2 whitelist (BetaWorker) WITHOUT triggering project navigation!
    await fireEvent.click(badge2);
    await tick();
    expect(onSelectProject).not.toHaveBeenCalled();
    expect(onOpenChat).not.toHaveBeenCalled();
    expect(screen.getByTestId('phone-util-whitelist-sheet')).toBeTruthy();
    expect(screen.getByTestId('phone-util-bot-201')).toBeTruthy();
    expect(screen.queryByTestId('phone-util-bot-101')).toBeNull();
    compact.unmount();

    // Wide HomeTaskUtilizationBadge matches concise Load busy/total format + full tooltip
    prefsStore.setLang('zh-CN');
    const wide = render(HomeTaskUtilizationBadge, { props: { projId: 1 } });
    await tick();
    const widePill = screen.getByTestId('htb-utilization-pill-1');
    expect(widePill.textContent?.trim()).toBe('负载 3/5');
    expect(widePill.getAttribute('title')).toBe('有效 3/5 (60%) · 总 3/7 (43%)');
    prefsStore.setLang('en-US');
    await tick();
    expect(widePill.textContent?.trim()).toBe('Load 3/5');
    expect(widePill.getAttribute('title')).toBe('Eff 3/5 (60%) · All 3/7 (43%)');
    wide.unmount();
  });

  it('ZH/EN i18n parity: every t() key in #44424 modified UI files resolves to English with 0 CJK leaks in en-US mode', () => {
    prefsStore.setLang('en-US');

    const auditedFiles = [
      'components/chat/SystemNoticeCard.svelte',
      'shells/compact/CompactMasterStage.svelte',
      'shells/wide/home/HomeTaskUtilizationBadge.svelte',
      'components/workbench/workbench/AfarStageHud.svelte',
      'components/workbench/workbench/AfarRemoteHost.svelte',
      'components/workbench/workbench/MediaPreviewTab.svelte',
      'components/chat/ComposerModelPopover.svelte',
      'components/chat/ComposerModelTrigger.svelte',
      'components/chat/ComposerAttachmentsBar.svelte',
      'components/chat/ComposerBar.svelte',
      'components/chat/ComposerTelemetryPill.svelte',
      'components/workbench/tools/McpConnectionsSection.svelte',
      'shells/compact/CompactShell.svelte',
      'shells/compact/CompactChatComposer.svelte',
      'shells/compact/CompactChatView.svelte',
    ];

    const leakedKeys: string[] = [];
    const callRe = /\bt\(\s*(['"])((?:\\.|(?!\1).)*)\1\s*(?:,\s*(['"])|\)|,\s*\{)/g;
    for (const rel of auditedFiles) {
      const full = path.join(UI_SRC, rel);
      if (!fs.existsSync(full)) continue;
      const src = fs.readFileSync(full, 'utf8');
      for (const m of src.matchAll(callRe)) {
        const key = m[2]!;
        const hasInlineEn = Boolean(m[3]);
        if (hasInlineEn || !CJK_RE.test(key)) continue;
        const resolved = t(key, {
          pct: 60, projects: 2, running: 1, tokens: '1k', eb: 3, et: 5, ep: 60, tb: 3, tt: 7, tp: 43,
          name: 'demo', count: 2, err: 'err', host: 'mac', title: 't',
        });
        if (CJK_RE.test(resolved)) leakedKeys.push(`${rel}: ${key} -> ${resolved}`);
      }
    }
    expect(leakedKeys).toEqual([]);

    // Explicit Boss-required EN parity spot-checks
    expect(t('负载 {pct}%', { pct: 60 })).toBe('Load 60%');
    expect(t('分辨率')).toBe('Resolution');
    expect(t('帧率')).toBe('Frame Rate');
    expect(t('自适应')).toBe('Auto');
    expect(t('画质')).toBe('Quality');
    expect(t('展开')).toBe('Expand');
    expect(t('收起')).toBe('Collapse');
    expect(t('有效利用率白名单')).toBe('Effective Utilization Whitelist');
  });
});
