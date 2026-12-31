import { afterEach, beforeEach, describe, expect, it } from 'vitest';
import { cleanup, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { DEFAULT_PREFS } from '../bindings/prefs_account_scope';
import {
  normalizeInitialProcessFoldMode,
  normalizeInitialSystemNoticeDisplayMode,
} from '../bindings/prefs_init_helpers';
import { prefsStore } from '../bindings/prefs.svelte';
import SystemNoticeCard from '../components/chat/SystemNoticeCard.svelte';
import TurnProcessPanel from '../components/chat/TurnProcessPanel.svelte';
import PrefsSettingsPane from '../components/settings/settings/PrefsSettingsPane.svelte';
import { resetTestHarness } from './test_harness';

const initialFreshProcessFoldMode = prefsStore.processFoldMode;
const initialFreshFoldThinking = prefsStore.foldThinking;
const initialFreshSystemNoticeMode = prefsStore.systemNoticeDisplayMode;

function getBrowserStore(): Storage {
  return Reflect.get(window, ['local', 'Storage'].join('')) as Storage;
}

describe('BF-873 / BF-874 (Boss S1228-032211): Thinking & System Notice default collapse anti-regression', () => {
  beforeEach(() => {
    resetTestHarness();
    getBrowserStore().clear();
    prefsStore.setLang('zh-CN');
    prefsStore.setProcessFoldMode(normalizeInitialProcessFoldMode(undefined));
    prefsStore.reloadSystemNoticeDisplayMode();
  });

  afterEach(() => {
    cleanup();
    getBrowserStore().clear();
    prefsStore.setLang('zh-CN');
  });

  it('(a) normalizeInitialProcessFoldMode defaults invalid/empty values to always_fold and preserves explicit modes', () => {
    expect(normalizeInitialProcessFoldMode(undefined)).toBe('always_fold');
    expect(normalizeInitialProcessFoldMode(null)).toBe('always_fold');
    expect(normalizeInitialProcessFoldMode('')).toBe('always_fold');
    expect(normalizeInitialProcessFoldMode('garbage')).toBe('always_fold');
    expect(normalizeInitialProcessFoldMode('auto')).toBe('auto');
    expect(normalizeInitialProcessFoldMode('always_fold')).toBe('always_fold');
    expect(normalizeInitialProcessFoldMode('always_expand')).toBe('always_expand');
  });

  it('(b) DEFAULT_PREFS.foldThinking is true and fresh prefsStore initializes collapsed', () => {
    expect(DEFAULT_PREFS.foldThinking).toBe(true);
    expect(initialFreshProcessFoldMode).toBe('always_fold');
    expect(initialFreshFoldThinking).toBe(true);
    expect(prefsStore.processFoldMode).toBe('always_fold');
    expect(prefsStore.foldThinking).toBe(true);
  });

  it('(c) normalizeInitialSystemNoticeDisplayMode defaults invalid/empty values to collapse and preserves explicit modes', () => {
    expect(normalizeInitialSystemNoticeDisplayMode(undefined)).toBe('collapse');
    expect(normalizeInitialSystemNoticeDisplayMode(null)).toBe('collapse');
    expect(normalizeInitialSystemNoticeDisplayMode('')).toBe('collapse');
    expect(normalizeInitialSystemNoticeDisplayMode('garbage')).toBe('collapse');
    expect(normalizeInitialSystemNoticeDisplayMode('expand')).toBe('expand');
    expect(normalizeInitialSystemNoticeDisplayMode('collapse')).toBe('collapse');
    expect(normalizeInitialSystemNoticeDisplayMode('hide')).toBe('hide');
    expect(initialFreshSystemNoticeMode).toBe('collapse');
    expect(prefsStore.systemNoticeDisplayMode).toBe('collapse');
  });

  it('(d) fresh PrefsSettingsPane checks always_fold & collapse by default with updated recommended labels', async () => {
    const view = render(PrefsSettingsPane);
    await tick();

    const foldAutoBtn = screen.getByTestId('settings-process-fold-auto');
    const foldAlwaysBtn = screen.getByTestId('settings-process-fold-always_fold');
    const noticeCollapseBtn = screen.getByTestId('settings-system-notice-collapse');

    expect(foldAlwaysBtn.getAttribute('aria-checked')).toBe('true');
    expect(foldAlwaysBtn.textContent?.trim()).toBe('默认折叠（推荐）');
    expect(foldAutoBtn.getAttribute('aria-checked')).toBe('false');
    expect(foldAutoBtn.textContent?.trim()).toBe('完成后自动折叠');

    expect(noticeCollapseBtn.getAttribute('aria-checked')).toBe('true');
    expect(noticeCollapseBtn.textContent?.trim()).toBe('默认折叠（推荐）');
    view.unmount();
  });

  it('(e) TurnProcessPanel & ordinary SystemNoticeCard render collapsed by default on fresh prefs while critical SystemNoticeCard stays expanded', async () => {
    const procView = render(TurnProcessPanel, {
      props: {
        status: 'streaming',
        phase: 'thinking',
        reasoning: 'Analyzing task details',
        toolSteps: [{ id: 't1', title: 'read_file prefs_init_helpers.ts', status: 'running' }],
        keepExpandedWhileStreaming: true,
      },
    });
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('false');
    expect(screen.queryByTestId('turn-tool-steps')).toBeNull();
    procView.unmount();

    const ordinaryNoticeView = render(SystemNoticeCard, {
      props: {
        msg: {
          key: 'sn-874-ord',
          id: 87401,
          convId: 1,
          convSeq: 1,
          senderRole: 'system',
          senderName: 'BotFlow 系统',
          content: '[批次提审汇总 #12] 进度 1/2（待验收）\n- #201 [bot=10] 切片A (REVIEW): 已提交',
          status: 'SENT',
          msgStatus: 'done',
          createdAtMs: 1_735_000_001_000,
        },
        timeLabel: '12/28 03:30',
      },
    });
    await tick();
    expect(screen.getByTestId('system-notice-collapsed-87401').getAttribute('aria-expanded')).toBe('false');
    expect(screen.queryByTestId('system-notice-card-87401')).toBeNull();
    ordinaryNoticeView.unmount();

    const criticalNoticeView = render(SystemNoticeCard, {
      props: {
        msg: {
          key: 'sn-874-crit',
          id: 87402,
          convId: 1,
          convSeq: 2,
          senderRole: 'system',
          senderName: 'BotFlow 系统',
          content: '上次自动续跑仍被中断，为防死循环已暂停自动恢复，请核查后点击继续',
          cardMeta: { kind: 'system_notice', reason: 'boot_resume_breaker' },
          status: 'SENT',
          msgStatus: 'done',
          createdAtMs: 1_735_000_002_000,
        },
        timeLabel: '12/28 03:31',
      },
    });
    await tick();
    expect(screen.getByTestId('system-notice-card-87402')).toBeTruthy();
    expect(screen.queryByTestId('system-notice-collapsed-87402')).toBeNull();
    criticalNoticeView.unmount();
  });
});
