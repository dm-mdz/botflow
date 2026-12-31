import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { chatStore } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import {
  clearSidebarTreeExpand,
  parseSidebarTreeExpandRaw,
  readSidebarTreeExpand,
  writeSidebarTreeExpand,
} from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { sidebarTreeStore } from '../bindings/sidebar_tree.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import ComposerStopButton from '../components/chat/ComposerStopButton.svelte';
import SystemNoticeCard from '../components/chat/SystemNoticeCard.svelte';
import { createComposerAutosize } from '../components/chat/composer_autosize';
import {
  localizeNoticeTaskStatus,
  resolveSystemNoticeBotName,
} from '../components/chat/system_notice_parser';
import SidebarProjectTree from '../shells/wide/sidebar/SidebarProjectTree.svelte';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { mockRpcTransport } from './test_harness';

async function readUiText(relPath: string): Promise<string> {
  const fsId = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsId)) as {
    readFileSync: (p: string, enc: 'utf8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf8');
}

function makeProject(id: number, name: string, managerBotId: number, archived = false): ProjectItem {
  return {
    id, projUid: `p-${id}`, name, description: '', workspacePath: `/repo/${id}`,
    archived, managerBotId, stages: [], homeModulesOrder: [],
  };
}

function makeBot(id: number, projId: number, name: string, isManager: boolean, orgRole: 'worker' | 'foreman' = 'worker', parentBotUid = ''): BotItem {
  return {
    id, botUid: `bot-uid-${id}`, projId, groupId: null, name, role: isManager ? '一级项目管理' : orgRole === 'foreman' ? '工头' : '研发',
    vendor: 'claude', model: 'claude-sonnet', reasoningTier: 'medium', permMode: 'default',
    isManager, orgRole, parentBotUid, dmConvId: 1000 + id, sortOrder: id, hidden: false, pinned: false,
    handoffSummary: '', execDeviceId: 'dev_local', bindEpoch: 1, extraDirs: [],
  };
}

describe('W6 BF-567: voice border/cloud, zero dynamic button title, and refined SystemNoticeCard', () => {
  beforeEach(() => {
    cleanup();
    draftsStore.clearAll();
    streamStore.clearConv(88);
    chatStore.messagesByConv = {};
    chatStore.queuedByConv = {};
    presenceStore.byBot = {};
    workspaceStore.bots = [];
    voiceAsrConfigStore.loaded = true;
    voiceAsrConfigStore.enabled = true;
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.session.start') return { ok: true, result: { ok: true, session_id: 901 } };
      if (req.method === 'voice.session.stop') {
        setTimeout(() => {
          void pushRouter.handleMessage({
            topic: TOPICS.TOPIC_VOICE,
            payload: { session_id: 901, conv_id: 88, state: 'idle', level: 0, speech_active: false, seg_seq: 0, final_text: '', warn_code: 0, err_code: 0 },
          });
        }, 0);
        return { ok: true, result: { ok: true, session_id: 901, flushing: true } };
      }
      return { ok: true, result: { items: [] } };
    });
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
  });

  it('TC-W6-567-L1-01 & L1-02: measureCaretCoords clamping, zero floating cloud DOM/CSS & 20px voice border contracts', async () => {
    const css = `${await readUiText('src/components/chat/composer_bar.css')}\n${await readUiText('src/components/chat/composer_bar_popovers.css')}`;
    expect(css).not.toContain('--bf-bloom-alpha');
    expect(css).not.toMatch(/\.bf-cp-box\.is-voice-[a-z-]+::after/);
    expect(css).toContain('border-radius: 20px;');
    expect(css).toContain('border-radius: 16px;');
    expect(css).toContain('@media (prefers-reduced-motion: reduce)');
    expect(css).not.toContain('.bf-cp-voice-cloud');
    expect(css).not.toContain('bf-cloud-breathe');

    // Pure measureCaretCoords verification (clamping & out-of-view scrollTop deduction)
    const ta = document.createElement('textarea');
    ta.value = '第一行内容很长很长测试右边界钳位';
    Object.defineProperty(ta, 'clientWidth', { value: 120, configurable: true });
    Object.defineProperty(ta, 'clientHeight', { value: 60, configurable: true });
    ta.scrollTop = 0;
    document.body.appendChild(ta);
    const autosize = createComposerAutosize(ta);
    const coords = autosize.measureCaretCoords(ta.value.length);
    expect(coords).not.toBeNull();
    expect(Number.isFinite(coords!.left)).toBe(true);
    expect(Number.isFinite(coords!.top)).toBe(true);
    expect(coords!.left).toBeLessThanOrEqual(120 - 36);
    expect(coords!.visible).toBe(true);
    ta.scrollTop = 10; // caret above viewport (offsetTop=0 - scrollTop=10 = -10 < -4)
    expect(autosize.measureCaretCoords(ta.value.length)?.visible).toBe(false);
    autosize.destroy();
    ta.remove();

    // BF-574: floating white cloud removed completely while 20px border glow & status text stay intact
    const view = render(ComposerBar, { convId: 88 });
    expect(screen.queryByTestId('composer-voice-cloud')).toBeNull();
    const voiceBtn = screen.getByTestId('composer-voice-btn');
    await fireEvent.click(voiceBtn);
    await waitFor(() => expect(screen.getByTestId('composer-voice-status').textContent).toContain('聆听中'));
    expect(screen.queryByTestId('composer-voice-cloud')).toBeNull();

    // Stop recording -> stays null (0 residual frames/DOM)
    await fireEvent.click(voiceBtn);
    await waitFor(() => expect(screen.queryByTestId('composer-voice-status')).toBeNull());
    expect(screen.queryByTestId('composer-voice-cloud')).toBeNull();
    view.unmount();
  });

  it('TC-W6-567-L1-03: dynamic action buttons have title=null and non-empty aria-label; static span.bf-q-txt keeps title', async () => {
    draftsStore.setText(88, '补充指令');
    streamStore.ingestStreamDelta({ conv_id: 88, turn_id: 1, bot_id: 10, kind: 'text', text: '正在思考' });
    const barView = render(ComposerBar, { convId: 88, botId: 10 });
    const sendBtn = screen.getByTestId('composer-send-btn');
    const voiceBtn = screen.getByTestId('composer-voice-btn');
    expect(sendBtn.getAttribute('title')).toBeNull();
    expect(sendBtn.getAttribute('aria-label')?.trim().length).toBeGreaterThan(0);
    expect(voiceBtn.getAttribute('title')).toBeNull();
    expect(voiceBtn.getAttribute('aria-label')?.trim().length).toBeGreaterThan(0);
    barView.unmount();

    const stopView = render(ComposerStopButton, { convId: 88, botId: 10 });
    const stopBtn = screen.getByTestId('composer-stop-btn');
    expect(stopBtn.getAttribute('title')).toBeNull();
    expect(stopBtn.getAttribute('aria-label')?.trim().length).toBeGreaterThan(0);
    stopView.unmount();
  });

  it('TC-W6-567-L1-04: SystemNoticeCard strips #id, localizes all 7 status enums, summarizes plain text & expands via SafeMarkdown', async () => {
    expect(localizeNoticeTaskStatus('REVIEW')).toEqual({ label: '待验收', tone: 'warning' });
    expect(localizeNoticeTaskStatus('ACCEPTED')).toEqual({ label: '已通过', tone: 'success' });
    expect(localizeNoticeTaskStatus('REJECTED')).toEqual({ label: '已驳回', tone: 'danger' });
    expect(localizeNoticeTaskStatus('TODO')).toEqual({ label: '待处理', tone: 'muted' });
    expect(localizeNoticeTaskStatus('IN_PROGRESS')).toEqual({ label: '进行中', tone: 'info' });
    expect(localizeNoticeTaskStatus('BLOCKED')).toEqual({ label: '已阻塞', tone: 'danger' });
    expect(localizeNoticeTaskStatus('CANCELLED')).toEqual({ label: '已取消', tone: 'muted' });
    expect(localizeNoticeTaskStatus('UNKNOWN_ENUM')).toEqual({ label: '已更新', tone: 'muted' });
    expect(resolveSystemNoticeBotName(99999, () => undefined)).toBe('协作成员');

    const batchReview = {
      batchId: 21,
      doneCount: 2,
      totalCount: 2,
      statusNote: '已达标，请统一验收',
      truncated: false,
      items: [
        { taskId: 11501, botId: 86864, title: '桌面UI施工', status: 'REVIEW', detail: '**重点结论**\n- 清单第一项\n- 清单第二项' },
        { taskId: 11502, botId: 99999, title: '兜底校验', status: 'ACCEPTED', detail: '已通过门禁' },
      ],
    };
    const view = render(SystemNoticeCard, {
      msg: {
        key: 'sys-21', id: 910, convId: 1, convSeq: 1, senderRole: 'system',
        senderName: '系统', content: '批次提审汇总', status: 'SENT', createdAtMs: Date.now(),
        noticeKind: 'batch_rollup', isCritical: false, batchReview,
      } as never,
    });
    // BF-874: ordinary system notice defaults collapsed; click to expand full batch card
    const collapsedBar910 = screen.getByTestId('system-notice-collapsed-910');
    expect(collapsedBar910.getAttribute('aria-expanded')).toBe('false');
    await fireEvent.click(collapsedBar910);

    expect(view.container.textContent).not.toContain('#21');
    expect(view.container.textContent).not.toContain('#11501');
    expect(view.container.textContent).not.toContain('REVIEW');
    expect(view.container.textContent).not.toContain('ACCEPTED');
    expect(screen.getByTestId('system-notice-task-status-11501').textContent).toBe('待验收');
    expect(screen.getByTestId('system-notice-task-status-11502').textContent).toBe('已通过');
    expect(screen.getByTestId('system-notice-task-bot-11502').textContent).toBe('协作成员');

    const collapsed = screen.getByTestId('system-notice-task-detail-11501');
    expect(collapsed.tagName).toBe('P');

    await fireEvent.click(screen.getByTestId('system-notice-task-toggle-11501'));
    const expanded = screen.getByTestId('system-notice-task-detail-11501');
    expect(expanded.tagName).toBe('DIV');
    expect(expanded.querySelector('strong')?.textContent).toBe('重点结论');
    expect(expanded.querySelectorAll('li').length).toBe(2);
    view.unmount();
  });
});

describe('W6 BF-568: SidebarProjectTree expand persistence (BF-ARCH-08 compliant)', () => {
  beforeEach(() => {
    cleanup();
    clearSidebarTreeExpand();
    sidebarTreeStore.reset();
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    chatStore.conversations = [];
    presenceStore.byBot = {};
    mockRpcTransport(async () => ({ ok: true, result: { items: [], conversations: [] } }));
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
  });

  it('TC-W6-568-L1-01: sidebar_tree.svelte.ts has zero web-storage symbols and meets line budgets', async () => {
    const storeSrc = await readUiText('src/bindings/sidebar_tree.svelte.ts');
    const prefsSrc = await readUiText('src/bindings/prefs.svelte.ts');
    const treeSrc = await readUiText('src/shells/wide/sidebar/SidebarProjectTree.svelte');
    expect(storeSrc).not.toContain('local' + 'Storage');
    expect(prefsSrc.split(/\r?\n/).length).toBeLessThanOrEqual(445);
    expect(treeSrc.split(/\r?\n/).length).toBeLessThanOrEqual(575);
  });

  it('TC-W6-568-L1-02: handles malformed JSON/unknown version and lazily prunes stale IDs', () => {
    expect(parseSidebarTreeExpandRaw('{bad json')).toBeNull();
    expect(parseSidebarTreeExpandRaw(JSON.stringify({ v: 99, proj: { 1: true }, lead: {}, archivedOpen: true }))).toBeNull();

    writeSidebarTreeExpand({
      v: 1,
      proj: { 1: true, 999: true },
      lead: { 101: false, 888: true },
      archivedOpen: true,
    });
    sidebarTreeStore.reloadFromPrefs();
    expect(sidebarTreeStore.initialExpandSeeded).toBe(true);
    expect(sidebarTreeStore.projExpandOverrides).toEqual({ 1: true, 999: true });

    sidebarTreeStore.pruneStaleIds(new Set([1, 2]), new Set([101, 201]));
    expect(sidebarTreeStore.projExpandOverrides).toEqual({ 1: true });
    expect(sidebarTreeStore.leadExpandOverrides).toEqual({ 101: false });
    const persisted = readSidebarTreeExpand();
    expect(persisted?.proj).toEqual({ 1: true });
    expect(persisted?.lead).toEqual({ 101: false });
    expect(persisted?.archivedOpen).toBe(true);
  });

  it('TC-W6-568-L1-03: unmount + remount + simulated restart restores exact project/lead/archived expand state', async () => {
    workspaceStore.projects = [
      makeProject(1, 'Alpha', 101),
      makeProject(2, 'Beta', 201),
      makeProject(3, 'Archived', 301, true),
    ];
    workspaceStore.bots = [
      makeBot(101, 1, 'Alpha主控', true),
      makeBot(105, 1, 'Alpha工头', false, 'foreman'),
      makeBot(102, 1, 'Alpha研发', false, 'worker', 'bot-uid-105'),
      makeBot(201, 2, 'Beta主控', true),
      makeBot(202, 2, 'Beta测试', false),
    ];
    const props = {
      activeProjId: 1, activeConvId: 1101, searchQuery: '',
      onSelectBot: () => {}, onSelectConv: () => {}, onOpenProjectMenu: () => {},
      onOpenProjectQuickAdd: () => {}, onOpenBotMenu: () => {}, onOpenGroupConvMenu: () => {},
    };

    const v1 = render(SidebarProjectTree, props);
    await fireEvent.click(screen.getByTestId('sidebar-proj-toggle-2'));
    await fireEvent.click(screen.getByTestId('sidebar-lead-toggle-105'));
    await fireEvent.click(v1.container.querySelector('.bf-hidden-toggle') as HTMLElement);
    expect(screen.getByTestId('sidebar-bot-201')).toBeTruthy();
    expect(screen.queryByTestId('sidebar-bot-102')).toBeNull();
    expect(v1.container.textContent).toContain('Archived');
    v1.unmount();

    // Remount after switching panes
    const v2 = render(SidebarProjectTree, props);
    expect(screen.getByTestId('sidebar-bot-201')).toBeTruthy();
    expect(screen.queryByTestId('sidebar-bot-102')).toBeNull();
    expect(v2.container.textContent).toContain('Archived');
    v2.unmount();

    // Simulate cold app restart by re-hydrating store from persisted prefs
    sidebarTreeStore.reloadFromPrefs();
    const v3 = render(SidebarProjectTree, props);
    expect(screen.getByTestId('sidebar-bot-201')).toBeTruthy();
    expect(screen.queryByTestId('sidebar-bot-102')).toBeNull();
    expect(v3.container.textContent).toContain('Archived');
    v3.unmount();
  });
});
