// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { purgeAccountStores } from '../bindings/account_switch_purge';
import { prefsStore } from '../bindings/prefs.svelte';
import type { StreamTimelineBlock } from '../bindings/stream_blocks';
import MessageTimelineBlocks from '../components/chat/MessageTimelineBlocks.svelte';
import * as SystemNoticeCardMod from '../components/chat/SystemNoticeCard.svelte';
import * as TurnProcessPanelMod from '../components/chat/TurnProcessPanel.svelte';
import PrefsSettingsPane from '../components/settings/settings/PrefsSettingsPane.svelte';
import { resetTestHarness } from './test_harness';

const SystemNoticeCard = SystemNoticeCardMod.default;
const TurnProcessPanel = TurnProcessPanelMod.default;
const clearSystemNoticeManualOverrides = (
  SystemNoticeCardMod as unknown as { clearSystemNoticeManualOverrides: () => void }
).clearSystemNoticeManualOverrides;
const clearTurnProcessManualOverrides = (
  TurnProcessPanelMod as unknown as { clearTurnProcessManualOverrides: () => void }
).clearTurnProcessManualOverrides;

function makeNoticeMsg(id: number, key = `sn-bf1153-${id}`) {
  return {
    key,
    id,
    convId: 1153,
    convSeq: id,
    senderRole: 'system' as const,
    senderName: 'BotFlow 系统',
    content: '[批次提审汇总 #99] 进度 2/2（待验收）\n- #501 [bot=10] 切片A (REVIEW): 已提交',
    status: 'SENT' as const,
    msgStatus: 'done' as const,
    createdAtMs: 1_735_500_000_000 + id,
  };
}

describe('P1 BF-1153 (#1485): SystemNotice & TurnProcessPanel manual expand persistence + default-collapsed wording', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    clearSystemNoticeManualOverrides();
    clearTurnProcessManualOverrides();
    prefsStore.setLang('zh-CN');
    prefsStore.setProcessFoldMode('always_fold');
    prefsStore.setSystemNoticeDisplayMode('collapse');
  });

  afterEach(() => {
    cleanup();
    clearSystemNoticeManualOverrides();
    clearTurnProcessManualOverrides();
    prefsStore.setLang('zh-CN');
    vi.restoreAllMocks();
  });

  it('SystemNoticeCard expands on click under default-collapsed mode, stops propagation, survives full unmount+remount (virtual list recycle), collapses back, and purges on account switch', async () => {
    const msg = makeNoticeMsg(115301);
    const view1 = render(SystemNoticeCard, {
      props: { msg, timeLabel: '18:10' },
    });
    await tick();

    // Starts collapsed under default 'collapse' mode
    const collapsedBtn = screen.getByTestId('system-notice-collapsed-115301');
    expect(collapsedBtn.getAttribute('aria-expanded')).toBe('false');
    expect(screen.queryByTestId('system-notice-card-115301')).toBeNull();

    // Manual tap expands and calls stopPropagation()
    const expandEv = new MouseEvent('click', { bubbles: true, cancelable: true });
    const expandStopSpy = vi.spyOn(expandEv, 'stopPropagation');
    collapsedBtn.dispatchEvent(expandEv);
    await tick();
    expect(expandStopSpy).toHaveBeenCalledTimes(1);
    expect(screen.getByTestId('system-notice-card-115301')).toBeTruthy();
    expect(screen.queryByTestId('system-notice-collapsed-115301')).toBeNull();

    // Simulate VirtualMessageList row unmount + remount
    view1.unmount();
    const view2 = render(SystemNoticeCard, {
      props: { msg: { ...msg }, timeLabel: '18:10' },
    });
    await tick();

    // Manual expanded state MUST survive remount!
    expect(screen.getByTestId('system-notice-card-115301')).toBeTruthy();
    expect(screen.queryByTestId('system-notice-collapsed-115301')).toBeNull();

    // Manual collapse button collapses back & calls stopPropagation()
    const collapseEv = new MouseEvent('click', { bubbles: true, cancelable: true });
    const collapseStopSpy = vi.spyOn(collapseEv, 'stopPropagation');
    screen.getByTestId('system-notice-collapse-btn-115301').dispatchEvent(collapseEv);
    await tick();
    expect(collapseStopSpy).toHaveBeenCalledTimes(1);
    expect(screen.getByTestId('system-notice-collapsed-115301')).toBeTruthy();

    // Re-expand then trigger account switch purge -> must reset cleanly to default collapsed
    await fireEvent.click(screen.getByTestId('system-notice-collapsed-115301'));
    await tick();
    expect(screen.getByTestId('system-notice-card-115301')).toBeTruthy();

    purgeAccountStores({ nextAccountId: 'acct-bf1153-b' });
    await tick();
    view2.unmount();

    const view3 = render(SystemNoticeCard, {
      props: { msg, timeLabel: '18:10' },
    });
    await tick();
    expect(screen.getByTestId('system-notice-collapsed-115301')).toBeTruthy();
    expect(screen.queryByTestId('system-notice-card-115301')).toBeNull();
    view3.unmount();
  });

  it('TurnProcessPanel manual expand under always_fold stops propagation, survives full unmount+remount via msgKey, and clears on purgeAccountStores', async () => {
    const baseProps = {
      msgKey: 'msg-bf1153-proc-1',
      status: 'done' as const,
      reasoning: 'Verified root cause of VirtualMessageList recycle wiping local toggle state.',
      toolSteps: [{ id: 's1', title: 'read_file SystemNoticeCard.svelte', status: 'completed' as const }],
      convId: 1153,
      botId: 42,
      startedAt: 1_735_500_000_000,
      updatedAt: 1_735_500_004_000,
      elapsedMs: 4000,
    };

    const view1 = render(TurnProcessPanel, { props: baseProps });
    await tick();

    const toggle1 = screen.getByTestId('turn-process-toggle');
    expect(toggle1.getAttribute('aria-expanded')).toBe('false');
    expect(screen.queryByTestId('turn-tool-steps')).toBeNull();

    const toggleEv = new MouseEvent('click', { bubbles: true, cancelable: true });
    const toggleStopSpy = vi.spyOn(toggleEv, 'stopPropagation');
    toggle1.dispatchEvent(toggleEv);
    await tick();
    expect(toggleStopSpy).toHaveBeenCalledTimes(1);
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('true');
    expect(screen.getByTestId('turn-tool-steps')).toBeTruthy();

    // Simulate row unmount + remount
    view1.unmount();
    const view2 = render(TurnProcessPanel, { props: { ...baseProps } });
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('true');
    expect(screen.getByTestId('turn-tool-steps')).toBeTruthy();

    // Account switch purge resets process override cleanly
    purgeAccountStores({ nextAccountId: 'acct-bf1153-c' });
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('false');
    expect(screen.queryByTestId('turn-tool-steps')).toBeNull();
    view2.unmount();
  });

  it('PrefsSettingsPane renders clear default-only labels & helper copy in ZH and EN while preserving all pref IDs and testids', async () => {
    const view = render(PrefsSettingsPane);
    await tick();

    // ZH labels & helper copy
    expect(screen.getByTestId('settings-process-fold-always_fold').textContent?.trim()).toBe('默认折叠（推荐）');
    expect(screen.getByTestId('settings-process-fold-always_expand').textContent?.trim()).toBe('默认展开');
    expect(screen.getByTestId('settings-process-fold-auto').textContent?.trim()).toBe('完成后自动折叠');
    expect(screen.getByTestId('settings-system-notice-collapse').textContent?.trim()).toBe('默认折叠（推荐）');
    expect(screen.getByTestId('settings-system-notice-expand').textContent?.trim()).toBe('默认展开');
    expect(screen.getByTestId('settings-system-notice-hide').textContent?.trim()).toBe('隐藏');

    const zhText = view.container.textContent ?? '';
    expect(zhText).toContain('控制思考与工具卡片的默认折叠方式，折叠后随时可点击手动展开');
    expect(zhText).toContain('仅影响普通通知，报错与审批始终显示；默认折叠后仍可随时手动点击展开');

    // EN labels & helper copy
    prefsStore.setLang('en-US');
    await tick();
    expect(screen.getByTestId('settings-process-fold-always_fold').textContent?.trim()).toBe('Default collapsed (Recommended)');
    expect(screen.getByTestId('settings-process-fold-always_expand').textContent?.trim()).toBe('Default expanded');
    expect(screen.getByTestId('settings-system-notice-collapse').textContent?.trim()).toBe('Default collapsed (Recommended)');
    expect(screen.getByTestId('settings-system-notice-expand').textContent?.trim()).toBe('Default expanded');

    const enText = view.container.textContent ?? '';
    expect(enText).toContain('collapsed items can always be expanded manually');
    expect(enText).toContain('collapsed notices can always be expanded manually');
    view.unmount();

    // Touch ergonomics & tap-target CSS guards
    const noticeSrc = fs.readFileSync(
      path.resolve(__dirname, '../components/chat/SystemNoticeCard.svelte'),
      'utf-8',
    );
    const procCss = fs.readFileSync(
      path.resolve(__dirname, '../components/chat/turn_process_panel.css'),
      'utf-8',
    );
    expect(noticeSrc).toMatch(/\.bf-sn-collapsed\s*\{[^}]*min-height:\s*32px/);
    expect(noticeSrc).toMatch(/\.bf-sn-collapsed\s*\{[^}]*touch-action:\s*manipulation/);
    expect(procCss).toMatch(/\.bf-proc-head\s*\{[^}]*min-height:\s*32px/);
    expect(procCss).toMatch(/\.bf-proc-head\s*\{[^}]*touch-action:\s*manipulation/);
  });

  it('QA R2 P1-3 (a): MessageTimelineBlocks isolates per-segment msgKey across 2 non-tail process segments (0 fallback persistKey collision)', async () => {
    const blocks: StreamTimelineBlock[] = [
      { seq: 1, kind: 'thinking', text: 'First segment reasoning', ms: 1200 },
      { seq: 2, kind: 'tool', tool_id: 't1', name: 'read_file', status: 'done', summary: 'read a.ts' },
      { seq: 3, kind: 'text', text: 'Intermediate reply paragraph.' },
      { seq: 4, kind: 'thinking', text: 'Second segment reasoning', ms: 1500 },
      { seq: 5, kind: 'tool', tool_id: 't2', name: 'read_file', status: 'done', summary: 'read b.ts' },
      { seq: 6, kind: 'text', text: 'Final reply paragraph.' },
    ];
    const props = {
      blocks,
      msgKey: 'm-tl-1',
      status: 'done' as const,
      streaming: false,
      projId: 7,
      convId: 1153,
      botId: 42,
      updatedAt: 1_735_500_005_000,
    };

    const view1 = render(MessageTimelineBlocks, { props });
    await tick();

    const toggles1 = screen.getAllByTestId('turn-process-toggle');
    expect(toggles1).toHaveLength(2);
    expect(toggles1[0]!.getAttribute('aria-expanded')).toBe('false');
    expect(toggles1[1]!.getAttribute('aria-expanded')).toBe('false');

    // Expand segment 1 ONLY -> segment 2 MUST stay collapsed
    await fireEvent.click(toggles1[0]!);
    await tick();
    expect(toggles1[0]!.getAttribute('aria-expanded')).toBe('true');
    expect(toggles1[1]!.getAttribute('aria-expanded')).toBe('false');
    expect(screen.getAllByTestId('turn-tool-steps')).toHaveLength(1);

    // Unmount + remount preserves segment 1 expanded and segment 2 collapsed independently
    view1.unmount();
    const view2 = render(MessageTimelineBlocks, { props: { ...props } });
    await tick();
    const toggles2 = screen.getAllByTestId('turn-process-toggle');
    expect(toggles2[0]!.getAttribute('aria-expanded')).toBe('true');
    expect(toggles2[1]!.getAttribute('aria-expanded')).toBe('false');
    expect(screen.getAllByTestId('turn-tool-steps')).toHaveLength(1);
    view2.unmount();
  });

  it('QA R2 P1-3 (b): MessageTimelineBlocks preserves manual expand on proc-0 when trailing text flips isTailProc true -> false and streaming true -> false', async () => {
    const initialBlocks: StreamTimelineBlock[] = [
      { seq: 1, kind: 'thinking', text: 'Investigating streaming turn', ms: 900 },
      { seq: 2, kind: 'tool', tool_id: 't-tail', name: 'run_cmd', status: 'running', summary: 'vitest run' },
    ];
    const view = render(MessageTimelineBlocks, {
      props: {
        blocks: initialBlocks,
        msgKey: 'm-tl-tail-1',
        status: 'streaming',
        streaming: true,
        phase: 'tool_calling',
        startedAt: 1_735_500_000_000,
        updatedAt: 1_735_500_001_000,
        projId: 7,
        convId: 1153,
        botId: 42,
      },
    });
    await tick();

    const toggleBefore = screen.getByTestId('turn-process-toggle');
    expect(toggleBefore.getAttribute('aria-expanded')).toBe('false');
    await fireEvent.click(toggleBefore);
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('true');
    expect(screen.getByTestId('turn-tool-steps')).toBeTruthy();

    // Append trailing text block so proc-0 flips from tail (isTailProc=true, startedAt set) -> non-tail (isTailProc=false, startedAt undefined)
    await view.rerender({
      blocks: [
        { seq: 1, kind: 'thinking', text: 'Investigating streaming turn', ms: 900 },
        { seq: 2, kind: 'tool', tool_id: 't-tail', name: 'run_cmd', status: 'done', summary: 'vitest run' },
        { seq: 3, kind: 'text', text: 'All checks passed cleanly.' },
      ],
      msgKey: 'm-tl-tail-1',
      status: 'done',
      streaming: false,
      phase: '',
      startedAt: 1_735_500_000_000,
      updatedAt: 1_735_500_003_000,
      projId: 7,
      convId: 1153,
      botId: 42,
    });
    await tick();

    // Segment proc-0 MUST remain expanded via stable `${msgKey}:proc-0` key
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('true');
    expect(screen.getByTestId('turn-tool-steps')).toBeTruthy();
    view.unmount();
  });
});
