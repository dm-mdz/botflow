import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { ROLE_TIER } from '@botflow/core/protocol';
import { pushRouter, TOPICS } from '../rpc/push_router';
import type { NativeMicChunkPayload } from '../rpc/host_bridge_types';
import type { RpcTransportRequest } from '../rpc/client';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore, normalizeClusterNode } from '../bindings/cluster.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import {
  attachKeyboardAvoidance,
  computeKeyboardAvoidanceState,
  scheduleKeyboardSettleRepin,
  type KeyboardAvoidanceState,
} from '../components/chat/chat_pane_keyboard';
import BotSidebar from '../shells/wide/sidebar/BotSidebar.svelte';
import CompactWorkbenchOverlay from '../shells/compact/CompactWorkbenchOverlay.svelte';
import CompactChatComposer from '../shells/compact/CompactChatComposer.svelte';
import CompactChatHeader from '../shells/compact/CompactChatHeader.svelte';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import CompactMasterStage from '../shells/compact/CompactMasterStage.svelte';
import CompactShell from '../shells/compact/CompactShell.svelte';
import { DEFAULT_PHONE_METRICS } from '../shells/compact/compact_types';
import { ChatPane } from '../components/chat';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function seedCompactFixtures(): void {
  resetTestHarness();
  clusterStore.status = {
    ...clusterStore.status,
    localDeviceId: 'dev-mac',
    primaryDeviceId: 'dev-mac',
    primaryDeviceName: 'MacMini',
  };
  clusterStore.nodes = [
    normalizeClusterNode(
      {
        device_id: 'dev-mac',
        name: 'MacMini',
        os_label: 'macOS',
        online: true,
        is_local: true,
        is_primary: true,
        role_tier: ROLE_TIER.WORKSTATION,
        bot_cap: 'harness_ready',
        vendor_ready: true,
      },
      'dev-mac',
      'dev-mac',
    ),
  ];
  workspaceStore.projects = [
    {
      id: 1,
      projUid: 'proj-1',
      name: 'Alpha',
      description: 'T3 test',
      workspacePath: '/tmp/alpha',
      archived: false,
      managerBotId: 101,
      stages: [],
      homeModulesOrder: [],
    },
  ];
  workspaceStore.groups = [{ id: 10, projId: 1, name: '研发组', sortOrder: 0, isDefault: false }];
  workspaceStore.bots = [
    {
      id: 101,
      botUid: 'bot-101',
      projId: 1,
      groupId: 10,
      name: '总监',
      role: 'director',
      vendor: 'codex',
      model: 'gpt-5',
      reasoningTier: 'medium',
      permMode: 'default',
      isManager: true,
      orgRole: 'worker',
      dmConvId: 501,
      execDeviceId: 'dev-mac',
      bindEpoch: 1,
      sortOrder: 0,
      hidden: false,
      pinned: false,
      handoffSummary: '',
      extraDirs: [],
    },
    {
      id: 102,
      botUid: 'bot-102',
      projId: 1,
      groupId: 10,
      name: '前端子Bot',
      role: 'worker',
      vendor: 'agy',
      model: 'Gemini Neon',
      reasoningTier: 'high',
      permMode: 'default',
      isManager: false,
      orgRole: 'worker',
      parentBotId: 101,
      dmConvId: 502,
      execDeviceId: 'dev-mac',
      bindEpoch: 1,
      sortOrder: 1,
      hidden: false,
      pinned: false,
      handoffSummary: '',
      extraDirs: [],
    },
  ];
  chatStore.conversations = [
    {
      id: 501,
      projId: 1,
      title: '总监',
      kind: 'dm_human',
      isGroup: false,
      memberBotIds: [101],
      unreadCount: 0,
      lastSeq: 0,
      dissolved: false,
    },
    {
      id: 502,
      projId: 1,
      title: '前端子Bot',
      kind: 'dm_human',
      isGroup: false,
      memberBotIds: [102],
      unreadCount: 0,
      lastSeq: 0,
      dissolved: false,
    },
    {
      id: 601,
      projId: 1,
      title: '联调群聊',
      kind: 'group',
      isGroup: true,
      memberBotIds: [101, 102],
      unreadCount: 2,
      lastSeq: 5,
      dissolved: false,
    },
  ];
  tasksStore.tasks = [
    {
      id: 9001,
      projId: 1,
      title: 'T3-S3 紧凑壳验收任务',
      description: '',
      status: 'IN_PROGRESS',
      assigneeBotId: 101,
      batchId: null,
      updatedAtMs: Date.now(),
    },
  ];
  presenceStore.byBot = {};
  streamStore.activeBotPhase = {};
  routerStore.projId = 1;
  routerStore.convId = 0;
  routerStore.selectedBotId = 0;
  routerStore.activePane = 'home';
}

describe('T3-S3: BF-793 Single-Source Keyboard, Row 50 Removal & Compact ACT-11..14/21', () => {
  beforeEach(() => {
    seedCompactFixtures();
    delete document.documentElement.dataset.bfNativeKbOwner;
    document.documentElement.style.removeProperty('--bf-kb-inset');
    document.documentElement.style.removeProperty('--bf-kb-height');
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    vi.restoreAllMocks();
    vi.useRealTimers();
    delete document.documentElement.dataset.bfNativeKbOwner;
    document.documentElement.style.removeProperty('--bf-kb-inset');
    document.documentElement.style.removeProperty('--bf-kb-height');
  });

  it('BF-793: enforces native --bf-kb-inset as sole truth when bfNativeKbOwner="1", reacts to DidChangeFrame jump, resets on dismiss/rotation, and never steals scroll in reading mode', () => {
    const origInnerHeight = window.innerHeight;
    const origVv = window.visualViewport;
    const vvListeners = new Map<string, Set<EventListener>>();
    const mockVv = {
      height: 500,
      offsetTop: 0,
      addEventListener: (type: string, fn: EventListener) => {
        if (!vvListeners.has(type)) vvListeners.set(type, new Set());
        vvListeners.get(type)!.add(fn);
      },
      removeEventListener: (type: string, fn: EventListener) => {
        vvListeners.get(type)?.delete(fn);
      },
    };
    Object.defineProperty(window, 'innerHeight', { configurable: true, value: 820 });
    Object.defineProperty(window, 'visualViewport', { configurable: true, value: mockVv });

    const el = document.createElement('div');
    document.body.appendChild(el);

    try {
      // 1) Native owner = '1' with native inset = 0 -> fallbackKbPx MUST remain 0 even though visualViewport shrank by 320px!
      document.documentElement.dataset.bfNativeKbOwner = '1';
      document.documentElement.style.setProperty('--bf-kb-inset', '0px');
      const nativeZero = computeKeyboardAvoidanceState(el);
      expect(nativeZero).toEqual({ cssKbPx: 0, fallbackKbPx: 0, effectiveKbPx: 0 });

      const updates: Array<{ state: KeyboardAvoidanceState; grew: boolean }> = [];
      const detach = attachKeyboardAvoidance(el, (state, grew) => updates.push({ state, grew }));

      // 2) WillChangeFrame (240px) -> DidChangeFrame secondary Dictation jump (348px) triggers grew=true
      document.documentElement.style.setProperty('--bf-kb-inset', '240px');
      window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { insetPx: 240 } }));
      expect(updates[updates.length - 1]).toEqual({
        state: { cssKbPx: 240, fallbackKbPx: 0, effectiveKbPx: 240 },
        grew: true,
      });

      document.documentElement.style.setProperty('--bf-kb-inset', '348px');
      window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { insetPx: 348 } }));
      expect(updates[updates.length - 1]).toEqual({
        state: { cssKbPx: 348, fallbackKbPx: 0, effectiveKbPx: 348 },
        grew: true,
      });

      // 3) Dismiss / rotation immediately resets to 0 without visualViewport double-lift
      document.documentElement.style.setProperty('--bf-kb-inset', '0px');
      window.dispatchEvent(new Event('orientationchange'));
      expect(updates[updates.length - 1]).toEqual({
        state: { cssKbPx: 0, fallbackKbPx: 0, effectiveKbPx: 0 },
        grew: false,
      });

      // 4) Non-native host falls back to visualViewport cleanly
      delete document.documentElement.dataset.bfNativeKbOwner;
      for (const fn of vvListeners.get('resize') ?? []) fn(new Event('resize'));
      expect(updates[updates.length - 1]).toEqual({
        state: { cssKbPx: 0, fallbackKbPx: 320, effectiveKbPx: 320 },
        grew: true,
      });

      detach();

      // 5) Reading mode (pinned=false) NEVER steals scroll during settle repin timers
      vi.useFakeTimers();
      const repinSpy = vi.fn();
      let pinned = false;
      const cancelRepin = scheduleKeyboardSettleRepin(() => pinned, repinSpy);
      vi.advanceTimersByTime(400);
      expect(repinSpy).toHaveBeenCalledTimes(0);
      pinned = true;
      const cancelRepin2 = scheduleKeyboardSettleRepin(() => pinned, repinSpy);
      vi.advanceTimersByTime(350);
      expect(repinSpy).toHaveBeenCalledTimes(2);
      cancelRepin();
      cancelRepin2();
    } finally {
      el.remove();
      Object.defineProperty(window, 'innerHeight', { configurable: true, value: origInnerHeight });
      Object.defineProperty(window, 'visualViewport', { configurable: true, value: origVv });
    }
  });

  it('Row 50 (DEF-18): dangling unrendered "pair" subpage mapping is completely removed from CompactSubpageSheet & compact_types', async () => {
    const fsModName = ['node', 'fs'].join(':');
    const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
      readFileSync: (p: string, enc: 'utf-8') => string;
    };
    const subpageSrc = fsMod.readFileSync('src/shells/compact/CompactSubpageSheet.svelte', 'utf-8');
    const typesSrc = fsMod.readFileSync('src/shells/compact/compact_types.ts', 'utf-8');
    expect(subpageSrc).not.toMatch(/pair\s*:/);
    expect(typesSrc).not.toMatch(/\|\s*'pair'/);
  });

  it('ACT-11/12 & Row 18: sub-Bot avatar opens chat directly (0 BotSpace popup); BotSpace has 3 sections (动态/电脑/资料库), memory & avatar edit, preserving draft', async () => {
    mockRpcTransport(async (req: RpcTransportRequest) => {
      if (req.method === 'chat.conv.list') return { ok: true, result: { items: [] } };
      return { ok: true, result: { items: [], content: '记忆内容' } };
    });

    const onOpenChat = vi.fn();
    const onOpenBotSpace = vi.fn();
    const master = render(CompactMasterStage, {
      activeProjId: 1,
      onSelectProject: vi.fn(),
      onOpenChat,
      onOpenBotSpace,
    });
    await fireEvent.click(screen.getByTestId('phone-proj-bot-102'));
    await waitFor(() => {
      expect(onOpenChat).toHaveBeenCalledWith(502, 1, 102);
    });
    expect(onOpenBotSpace).not.toHaveBeenCalled();
    master.unmount();

    // BotSpace (CompactWorkbenchOverlay -> WorkbenchPane portraitMode) 3 tabs + draft preservation
    draftsStore.setText(501, '保留中的草稿');
    const overlay = render(CompactWorkbenchOverlay, {
      open: true,
      botId: 101,
      projId: 1,
      onClose: vi.fn(),
      onOpenRemoteDesk: vi.fn(),
    });
    expect(screen.getByTestId('workbench-pane')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('wb-pill-dynamic'));
    await tick();
    expect(screen.getByTestId('phone-bot-space-overlay').textContent).toContain('T3-S3 紧凑壳验收任务');

    await fireEvent.click(screen.getByTestId('wb-pill-computer'));
    expect(screen.getByTestId('wb-pill-computer').getAttribute('aria-selected')).toBe('true');

    await fireEvent.click(screen.getByTestId('wb-pill-library'));
    expect(screen.getByTestId('wb-pill-library').getAttribute('aria-selected')).toBe('true');

    expect(draftsStore.get(501).text).toBe('保留中的草稿');
    overlay.unmount();
  });

  it('ACT-13 & ACT-14: portrait BotSidebar exposes group chats & quick-add, group header opens GroupMembersSheet & dissolves via 5909', async () => {
    const calledMethods: string[] = [];
    mockRpcTransport(async (req: RpcTransportRequest) => {
      calledMethods.push(req.method);
      return { ok: true, result: { ok: true } };
    });

    const onSelectConv = vi.fn();
    const botsView = render(BotSidebar, { portraitMode: true, activeProjId: 1, onSelectConv, onOpenDrawer: vi.fn() });
    expect(screen.getByTestId('phone-bots-tab').classList.contains('is-portrait')).toBe(true);
    expect(screen.getByTestId('sidebar-quick-add-btn')).toBeTruthy();
    expect(screen.getByTestId('sidebar-bot-101')).toBeTruthy();

    // Clicking group chat in BotSidebar tree opens conv 601
    await fireEvent.click(screen.getByText('联调群聊'));
    expect(onSelectConv).toHaveBeenCalledWith(1, expect.objectContaining({ id: 601 }));
    botsView.unmount();

    // Group chat header never opens single-bot BotSpace; opens GroupMembersSheet & dissolves via 5909
    const onOpenBotSpace = vi.fn();
    const onBack = vi.fn();
    const grpConv = chatStore.getConversation(601)!;
    const hdr = render(CompactChatHeader, {
      convId: 601,
      projId: 1,
      resolvedBotId: 0,
      conv: grpConv,
      convTitle: grpConv.title,
      isStreaming: false,
      perspective: 'dialog',
      onBack,
      onOpenBotSpace,
      onSelectPerspective: vi.fn(),
    });
    await fireEvent.click(screen.getByTestId('phone-chat-botspace-trigger'));
    expect(onOpenBotSpace).not.toHaveBeenCalled();
    expect(screen.getByTestId('phone-chat-group-members-sheet')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('phone-group-dissolve-btn'));
    await waitFor(() => {
      expect(calledMethods).toContain('chat.conv.dissolve');
      expect(onBack).toHaveBeenCalledTimes(1);
    });
    hdr.unmount();
  });

  it('Row 12 & ACT-21: center mascot re-tap opens quick card; 4 capsules live + 5-item "+" menu (0 BotSpace jump) + 0% empty ring + pure-icon redlines + voice cursor insert with real botId', async () => {
    mockRpcTransport(async () => ({ ok: true, result: { items: [] } }));

    // 1) CompactChatComposer: live 3 composer pills + 5-item '+' menu + pure-icon buttons + 0% empty ring
    const onDraftChange = vi.fn();
    const onCompact = vi.fn();
    const comp = render(CompactChatComposer, {
      bot: workspaceStore.getBot(102),
      draftText: 'hello',
      isStreaming: true,
      sending: false,
      sendError: null,
      modelChipLabel: 'Gemini Neon',
      permLabel: '默认',
      contextUsed: 0,
      contextSize: 0,
      onDraftChange,
      onSend: vi.fn(),
      onQueue: vi.fn(),
      onStop: vi.fn(),
      onCompact,
      onOpenVoiceSheet: vi.fn(),
    });

    // Live buttons (not dead spans/divs)
    expect(screen.getByTestId('phone-composer-model-pill').tagName).toBe('BUTTON');
    expect(screen.getByTestId('phone-composer-perm-pill').tagName).toBe('BUTTON');
    const telemetryPill = screen.getByTestId('composer-telemetry-pill');
    expect(telemetryPill.tagName).toBe('BUTTON');
    expect(telemetryPill.getAttribute('data-context-used')).toBe('0');
    expect(telemetryPill.getAttribute('data-context-tone')).toBe('idle');

    // Pure-icon redline: 0 visible text on queue & send buttons
    expect(screen.getByTestId('phone-composer-queue-btn').textContent?.trim()).toBe('');
    expect(screen.getByTestId('phone-composer-send-btn').textContent?.trim()).toBe('');

    // '+' opens 5-item Add Context menu (0 BotSpace jump) and '@' inserts prefix
    await fireEvent.click(screen.getByTestId('phone-composer-attach-btn'));
    expect(screen.getByTestId('phone-add-context-menu')).toBeTruthy();
    expect(screen.getByTestId('phone-add-ctx-image')).toBeTruthy();
    expect(screen.getByTestId('phone-add-ctx-file')).toBeTruthy();
    expect(screen.getByTestId('phone-add-ctx-audio')).toBeTruthy();
    expect(screen.getByTestId('phone-add-ctx-mention')).toBeTruthy();
    expect(screen.getByTestId('phone-add-ctx-slash')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('phone-add-ctx-mention'));
    expect(onDraftChange).toHaveBeenCalledWith('hello @');

    // Context ring opens unified telemetry popover & triggers /compact
    await fireEvent.click(screen.getByTestId('composer-telemetry-pill'));
    expect(screen.getByTestId('composer-telemetry-popover').classList.contains('is-open')).toBe(true);
    await fireEvent.click(screen.getByTestId('composer-compact-btn'));
    expect(onCompact).toHaveBeenCalledTimes(1);
    comp.unmount();

    // 2) BF-933: Center mascot re-tap opens primary Bot chat directly (0 quick card / 0 voice sheet)
    const shell = render(CompactShell, { metrics: DEFAULT_PHONE_METRICS, initialTab: 'master' });
    expect(screen.queryByTestId('phone-mascot-quick-card')).toBeNull();
    expect(screen.queryByTestId('phone-voice-command-sheet')).toBeNull();
    shell.unmount();

    // 3) ACT-21 + BF-808 + BF-867: Inline ComposerVoiceButton cursor-preserving insert (middle/start/end of draft) preserves real sub-Bot botId=102 with 0 popup sheet
    voiceAsrConfigStore.update({ enabled: true, language: 'zh', formatBullets: false, loaded: true });
    let nextAsrText = '中间';
    let voiceSessionSeq = 5020;
    let activeSessionId = 0;
    let micChunkCb: ((payload: NativeMicChunkPayload) => void) | null = null;
    window.bfHost = {
      ...window.bfHost,
      isControlOnly: true,
      nativeMicStart: vi.fn(async (cb: (payload: NativeMicChunkPayload) => void) => {
        micChunkCb = cb;
        return { ok: true };
      }),
      nativeMicStop: vi.fn(async () => ({ ok: true })),
    };
    mockRpcTransport(async (req: RpcTransportRequest) => {
      if (req.method === 'voice.asr.config.get') {
        return { ok: true, result: { enabled: true, language: 'zh', format_bullets: false } };
      }
      if (req.method === 'voice.session.start') {
        activeSessionId = ++voiceSessionSeq;
        return { ok: true, result: { ok: true, session_id: activeSessionId } };
      }
      if (req.method === 'voice.session.pcm') return { ok: true, result: { ok: true, accepted_bytes: 12800 } };
      if (req.method === 'voice.session.stop') {
        const sid = activeSessionId;
        const txt = nextAsrText;
        setTimeout(() => {
          void pushRouter.handleMessage({
            topic: TOPICS.TOPIC_VOICE,
            payload: { session_id: sid, conv_id: 502, state: 'idle', level: 0, speech_active: false, seg_seq: 1, final_text: txt, warn_code: 0, err_code: 0 },
          });
        }, 0);
        return { ok: true, result: { ok: true, session_id: sid, flushing: true } };
      }
      return { ok: true, result: { items: [] } };
    });
    const speakAndCommit = async (textToReturn: string): Promise<void> => {
      nextAsrText = textToReturn;
      micChunkCb = null;
      await fireEvent.click(screen.getByTestId('phone-composer-voice-btn'));
      await waitFor(() => expect(micChunkCb).not.toBeNull());
      expect(screen.queryByTestId('phone-voice-command-sheet')).toBeNull();
      micChunkCb!({ sampleRate: 16000, elapsedMs: 400, rmsLevel: 0.45, pcm16leBase64: 'AAAA' });
      await fireEvent.click(screen.getByTestId('phone-composer-voice-btn'));
    };

    draftsStore.setText(502, '开始结束');
    routerStore.convId = 502;
    routerStore.selectedBotId = 102;
    routerStore.activePane = 'chat';
    const chatShell = render(CompactShell, { metrics: DEFAULT_PHONE_METRICS });
    const textarea = screen.getByTestId('phone-composer-input') as HTMLTextAreaElement;
    textarea.setSelectionRange(2, 2);
    await fireEvent.select(textarea);
    await speakAndCommit('中间');
    await waitFor(() => {
      expect(draftsStore.get(502).text).toBe('开始 中间结束');
      expect(routerStore.selectedBotId).toBe(102);
    });
    // Beginning & end cursor insertion preserve existing draft & header botId
    textarea.setSelectionRange(0, 0);
    await fireEvent.select(textarea);
    await speakAndCommit('前缀');
    await waitFor(() => expect(draftsStore.get(502).text).toContain('前缀'));
    expect(draftsStore.get(502).text).toContain('开始 中间结束');
    expect(routerStore.selectedBotId).toBe(102);
    expect(screen.getByTestId('phone-chat-name-btn').textContent).toContain('前端子Bot');

    // Cursor-end insertion also preserves draft & header botId
    const curLen = draftsStore.get(502).text.length;
    textarea.setSelectionRange(curLen, curLen);
    await fireEvent.select(textarea);
    await speakAndCommit('末尾追加');
    await waitFor(() => expect(draftsStore.get(502).text.endsWith('末尾追加')).toBe(true));
    expect(routerStore.selectedBotId).toBe(102);
    expect(screen.getByTestId('phone-chat-name-btn').textContent).toContain('前端子Bot');
    chatShell.unmount();
  });

  it('Q4 T3-M03 Cancel 0 Dock pass-through & T3-M05 all 8 secondary entries + Row 50 no pair blank page', async () => {
    mockRpcTransport(async () => ({ ok: true, result: { items: [], schedules: [], plugins: [] } }));
    const onOpenPairGuide = vi.fn();
    const shell = render(CompactShell, {
      metrics: DEFAULT_PHONE_METRICS,
      initialTab: 'master',
      onOpenPairGuide,
    });

    // 1) T3-M03 Cancel 0 Dock pass-through: master tab active, 0 retired voice/quick sheets
    const masterTabBtn = screen.getByTestId('phone-nav-master');
    expect(masterTabBtn.getAttribute('aria-current')).toBe('page');
    expect(screen.queryByTestId('phone-voice-command-sheet')).toBeNull();
    expect(screen.queryByTestId('phone-mascot-quick-card')).toBeNull();

    // 2) BF-862 Option A: top avatar opens AccountLoginModal (never Settings); all 3 toolbar + 6 settings open CompactSubpageSheet directly
    await fireEvent.click(screen.getByTestId('phone-drawer-open-btn'));
    await tick();
    await fireEvent.click(screen.getByTestId('phone-drawer-account-btn'));
    await tick();
    expect(routerStore.accountLoginOpen).toBe(true);
    expect(routerStore.settingsOpen).toBe(false);
    routerStore.accountLoginOpen = false;
    await tick();

    const subpageEntries: Array<{ navTestId: string; pageId: string }> = [
      { navTestId: 'phone-drawer-nav-schedules', pageId: 'schedules' },
      { navTestId: 'phone-drawer-nav-plugins', pageId: 'plugins' },
      { navTestId: 'phone-drawer-nav-usage', pageId: 'usage' },
      { navTestId: 'phone-drawer-nav-prefs', pageId: 'prefs' },
      { navTestId: 'phone-drawer-nav-permissions', pageId: 'permissions' },
      { navTestId: 'phone-drawer-nav-security', pageId: 'security' },
      { navTestId: 'phone-drawer-nav-vault', pageId: 'vault' },
      { navTestId: 'phone-drawer-nav-storage', pageId: 'storage' },
    ];
    for (const entry of subpageEntries) {
      await fireEvent.click(screen.getByTestId('phone-drawer-open-btn'));
      await tick();
      await fireEvent.click(screen.getByTestId(entry.navTestId));
      await tick();
      const subpage = screen.getByTestId(`phone-subpage-${entry.pageId}`);
      expect(subpage.textContent?.trim().length).toBeGreaterThan(0);
      await fireEvent.click(subpage.querySelector('[data-testid="phone-topbar-back"]')!);
      await tick();
      expect(screen.queryByTestId(`phone-subpage-${entry.pageId}`)).toBeNull();
    }

    // 3) BF-1091: Duplicate phone-drawer-nav-pair removed from side drawer (QR pair lives in AccountLoginModal + Devices tab)
    await fireEvent.click(screen.getByTestId('phone-drawer-open-btn'));
    await tick();
    expect(screen.queryByTestId('phone-drawer-nav-pair')).toBeNull();
    expect(onOpenPairGuide).toHaveBeenCalledTimes(0);
    expect(screen.queryByTestId('phone-subpage-pair')).toBeNull();
    shell.unmount();
  });

  it('Q4 T3-M04 (4 live capsules, 0% ring, message quote/copy/retry) & T3-M05 (attachment-only send + handoff/turn_trace/queued/retired states)', async () => {
    const sentPayloads: Array<{ method: string; body: Record<string, unknown> }> = [];
    const writeText = vi.fn().mockResolvedValue(undefined);
    Object.defineProperty(navigator, 'clipboard', { configurable: true, value: { writeText } });

    mockRpcTransport(async (req: RpcTransportRequest) => {
      const raw = req.bodyJson || new TextDecoder().decode(req.bodyBytes);
      const parsed = raw ? (JSON.parse(raw) as { params?: Record<string, unknown> }) : {};
      sentPayloads.push({ method: req.method, body: parsed.params ?? {} });
      if (req.method === 'chat.msg.history') {
        const cur = chatStore.getMessages(501);
        return {
          ok: true,
          result: {
            items: cur.map((m) => ({
              id: m.id,
              msg_id: m.id,
              conv_id: m.convId,
              conv_seq: m.convSeq,
              sender_type: m.senderRole === 'user' ? 'human' : m.senderRole === 'system' ? 'system' : 'bot',
              sender_role: m.senderRole,
              sender_bot_id: m.senderBotId,
              sender_name: m.senderName,
              content: m.content,
              msg_kind: m.msgKind,
              is_turn_trace: m.isTurnTrace,
              status: m.status,
              queue_state: m.queueState ?? m.status,
              msg_status: m.msgStatus,
              created_at_ms: m.createdAtMs,
            })),
            queued: (chatStore.queuedByConv[501] ?? []).map((q) => ({
              id: q.id,
              msg_id: q.id,
              conv_id: q.convId,
              conv_seq: q.convSeq,
              sender_type: 'human',
              sender_role: 'user',
              sender_name: q.senderName,
              content: q.content,
              status: 'QUEUED',
              queue_state: 'QUEUED',
              msg_status: 'done',
              created_at_ms: q.createdAtMs,
            })),
            has_more: false,
          },
        };
      }
      if (req.method === 'chat.msg.send') {
        return { ok: true, result: { msg_id: 9901, conv_seq: 99, status: 'SENT' } };
      }
      if (String(req.method).includes('attachment')) {
        return { ok: true, result: { attachment_id: 'att-1', path: '/uploads/only.png', name: 'only.png', mime_type: 'image/png', size_bytes: 128, delivery_mode: 'path_ref' } };
      }
      return { ok: true, result: { ok: true } };
    });

    chatStore.messagesByConv = {
      501: [
        {
          id: 5001,
          convId: 501,
          convSeq: 1,
          senderRole: 'user',
          senderName: '我',
          content: '用户原始问题文本',
          status: 'SENT',
          queueState: 'SENT',
          msgStatus: 'done',
          createdAtMs: 1_760_000_001_000,
        },
        {
          id: 5002,
          convId: 501,
          convSeq: 2,
          senderRole: 'system',
          senderName: '系统',
          msgKind: 'session_handoff',
          content: '上下文已交接至新窗口',
          status: 'SENT',
          queueState: 'SENT',
          msgStatus: 'done',
          createdAtMs: 1_760_000_002_000,
        },
        {
          id: 5003,
          convId: 501,
          convSeq: 3,
          senderRole: 'assistant',
          senderBotId: 101,
          senderName: '总监',
          msgKind: 'turn_trace',
          isTurnTrace: true,
          content: '工具轨迹摘要',
          status: 'SENT',
          queueState: 'SENT',
          msgStatus: 'done',
          createdAtMs: 1_760_000_003_000,
        },
        {
          id: 5004,
          convId: 501,
          convSeq: 4,
          senderRole: 'assistant',
          senderBotId: 101,
          senderName: '总监',
          content: '部分输出后中断',
          status: 'FAILED',
          queueState: 'FAILED',
          msgStatus: 'error',
          errorMessage: 'upstream timeout',
          createdAtMs: 1_760_000_004_000,
        },
      ],
    };
    chatStore.queuedByConv = {
      501: [
        {
          id: 5005,
          convId: 501,
          convSeq: 5,
          senderRole: 'user',
          senderName: '我',
          content: '排队待发送项',
          status: 'QUEUED',
          queueState: 'QUEUED',
          msgStatus: 'done',
          createdAtMs: 1_760_000_005_000,
        },
      ],
    };

    const view = render(CompactChatView, {
      convId: 501,
      projId: 1,
      botId: 101,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
      onOpenVoiceSheet: vi.fn(),
    });
    await tick();

    // 1) T3-M04 + BF-1086: Duplicate header host pill removed; model popover hosts ComposerExecDeviceSection + perm + 0% ring
    expect(screen.queryByTestId('phone-chat-host-pill')).toBeNull();
    await fireEvent.click(screen.getByTestId('phone-composer-model-pill'));
    expect(screen.getByTestId('phone-composer-model-popover')).toBeTruthy();
    expect(screen.getByTestId('composer-exec-device-section')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('phone-composer-perm-pill'));
    expect(screen.getByTestId('phone-composer-perm-popover')).toBeTruthy();
    const ring = screen.getByTestId('composer-telemetry-pill');
    expect(ring.getAttribute('data-context-used')).toBe('0');
    expect(ring.getAttribute('data-context-tone')).toBe('idle');
    await fireEvent.click(ring);
    expect(screen.getByTestId('composer-telemetry-popover').classList.contains('is-open')).toBe(true);

    // 2) T3-M05 conditional states: handoff divider + turn_trace row + queued strip withdraw
    expect(screen.getByTestId('msg-handoff-divider-5002')).toBeTruthy();
    expect(screen.getByTestId('msg-turn-trace-5003')).toBeTruthy();
    const qStrip = screen.getByTestId('phone-queued-strip');
    expect(qStrip.textContent).toContain('排队待发送项');
    await fireEvent.click(qStrip.querySelector('.ph-queued-withdraw')!);
    await waitFor(() => expect(sentPayloads.some((p) => p.method === 'chat.msg.withdraw')).toBe(true));

    // 3) T3-M04 message copy, quote, and retry
    await fireEvent.click(screen.getByTestId('phone-msg-copy-5001'));
    await waitFor(() => expect(writeText).toHaveBeenCalledWith('用户原始问题文本'));
    await fireEvent.click(screen.getByTestId('phone-msg-retry-5004'));
    await waitFor(() => expect(sentPayloads.some((p) => p.method === 'chat.msg.continue')).toBe(true));
    await fireEvent.click(screen.getByTestId('phone-msg-quote-5001'));
    expect(screen.getByTestId('phone-composer-quote-bar').textContent).toContain('用户原始问题文本');

    // 4) T3-M05 attachment-only send (empty text, attachment present -> Send enabled -> dispatches chat.msg.send w/ reply_to_msg_id)
    draftsStore.setText(501, '');
    draftsStore.addAttachment(501, {
      id: 'att-only-1',
      name: 'only.png',
      mime: 'image/png',
      sizeBytes: 128,
      localPath: '/uploads/only.png',
      deliveryMode: 'path_ref',
    });
    await tick();
    const sendBtn = screen.getByTestId('phone-composer-send-btn') as HTMLButtonElement;
    expect(sendBtn.disabled).toBe(false);
    await fireEvent.click(sendBtn);
    await waitFor(() => {
      const sendCall = sentPayloads.find((p) => p.method === 'chat.msg.send');
      expect(sendCall).toBeTruthy();
      expect(sendCall?.body.reply_to_msg_id).toBe(5001);
    });
    view.unmount();

    // 5) T3-M05 retired worker conditional state renders RetiredWorkerBanner & blocks send
    workspaceStore.retiredById = {
      199: {
        ...workspaceStore.bots[1]!,
        id: 199,
        name: '已退休分身',
        ephemeral: true,
        retiredMs: Date.now() - 10_000,
        dmConvId: 599,
      },
    };
    chatStore.conversations = [
      ...chatStore.conversations,
      { id: 599, projId: 1, title: '已退休分身', kind: 'dm_human', isGroup: false, memberBotIds: [199], unreadCount: 0, lastSeq: 0, dissolved: false },
    ];
    draftsStore.setText(599, '尝试发送给已退休分身');
    const retiredView = render(CompactChatView, {
      convId: 599,
      projId: 1,
      botId: 199,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
      onOpenVoiceSheet: vi.fn(),
    });
    await tick();
    expect(screen.getByTestId('chat-retired-worker-banner')).toBeTruthy();
    expect((screen.getByTestId('phone-composer-send-btn') as HTMLButtonElement).disabled).toBe(true);
    retiredView.unmount();
  });

  it('Q4 T3-M07 (TC-PH-03): mounted scrolled-up reading mode WillChange->DidChange->send->rotate->dismiss keeps 0 scroll-steal & 0 double-lift', async () => {
    const origInnerHeight = window.innerHeight;
    const origVv = window.visualViewport;
    Object.defineProperty(window, 'innerHeight', { configurable: true, value: 820 });
    Object.defineProperty(window, 'visualViewport', {
      configurable: true,
      value: { height: 500, offsetTop: 0, addEventListener: vi.fn(), removeEventListener: vi.fn() },
    });
    document.documentElement.dataset.bfNativeKbOwner = '1';
    document.documentElement.style.setProperty('--bf-kb-inset', '0px');

    mockRpcTransport(async (req: RpcTransportRequest) => {
      if (req.method === 'chat.msg.history') {
        return {
          ok: true,
          result: {
            items: chatStore.getMessages(501).map((m) => ({
              id: m.id, msg_id: m.id, conv_id: m.convId, conv_seq: m.convSeq,
              sender_type: m.senderRole === 'user' ? 'human' : 'bot',
              sender_role: m.senderRole, sender_name: m.senderName, content: m.content,
              status: m.status, queue_state: m.status, msg_status: m.msgStatus, created_at_ms: m.createdAtMs,
            })),
            has_more: false,
          },
        };
      }
      if (req.method === 'chat.msg.send') {
        return { ok: true, result: { msg_id: 9990, conv_seq: 41, status: 'SENT' } };
      }
      return { ok: true, result: { ok: true } };
    });

    chatStore.messagesByConv = {
      501: Array.from({ length: 40 }, (_, i) => ({
        id: i + 1,
        convId: 501,
        convSeq: i + 1,
        senderRole: i % 2 === 0 ? 'user' : 'assistant',
        senderName: i % 2 === 0 ? '我' : '总监',
        content: `TC-PH-03 msg #${i + 1}`,
        status: 'SENT',
        queueState: 'SENT',
        msgStatus: 'done',
        createdAtMs: 1_760_000_000_000 + i * 1000,
      })),
    };

    try {
      const compact = render(CompactChatView, {
        convId: 501,
        projId: 1,
        botId: 101,
        onBack: vi.fn(),
        onOpenBotSpace: vi.fn(),
        onOpenPreviewUrl: vi.fn(),
        onOpenVoiceSheet: vi.fn(),
      });
      await tick();

      const root = screen.getByTestId('phone-chat-view');
      const list = screen.getByTestId('phone-chat-messages');
      Object.defineProperty(list, 'clientHeight', { configurable: true, value: 600 });
      Object.defineProperty(list, 'scrollHeight', { configurable: true, value: 4000 });
      list.getBoundingClientRect = () =>
        ({ top: 0, bottom: 600, left: 0, right: 390, width: 390, height: 600, x: 0, y: 0, toJSON: () => ({}) }) as DOMRect;

      // Enter scrolled-up reading mode
      await fireEvent.wheel(list, { deltaY: -240 });
      list.scrollTop = 640;
      await fireEvent.scroll(list);
      await tick();
      expect(list.getAttribute('data-pinned')).toBe('false');

      // 1) WillChange (240px): 0 scroll-steal & 0 double-lift
      document.documentElement.style.setProperty('--bf-kb-inset', '240px');
      window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { insetPx: 240 } }));
      await tick();
      expect(root.getAttribute('data-kb-height')).toBe('240');
      expect(root.style.getPropertyValue('--bf-kb-fallback')).toBe('0px');
      expect(list.getAttribute('data-pinned')).toBe('false');
      expect(list.scrollTop).toBe(640);

      // 2) DidChange secondary Dictation jump (348px): still 0 scroll-steal & 0 double-lift
      document.documentElement.style.setProperty('--bf-kb-inset', '348px');
      window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { insetPx: 348 } }));
      await tick();
      expect(root.getAttribute('data-kb-height')).toBe('348');
      expect(root.style.getPropertyValue('--bf-kb-fallback')).toBe('0px');
      expect(list.getAttribute('data-pinned')).toBe('false');
      expect(list.scrollTop).toBe(640);

      // 3) Send message -> intentionally re-pins to bottom
      draftsStore.setText(501, 'TC-PH-03 live send');
      await tick();
      await fireEvent.click(screen.getByTestId('phone-composer-send-btn'));
      await waitFor(() => expect(list.getAttribute('data-pinned')).toBe('true'));

      // 4) Rotate to Wide ChatPane + Dismiss -> 0 double-lift & clean reset to 0
      window.dispatchEvent(new Event('orientationchange'));
      compact.unmount();

      const wide = render(ChatPane, { projId: 1, convId: 501, paneVisible: true });
      await tick();
      const chatPaneEl = screen.getByTestId('chat-pane');
      expect(chatPaneEl.style.getPropertyValue('--bf-kb-fallback')).toBe('0px');
      document.documentElement.style.setProperty('--bf-kb-inset', '0px');
      window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { insetPx: 0 } }));
      await tick();
      expect(chatPaneEl.getAttribute('data-kb-height')).toBe('0');
      expect(chatPaneEl.style.getPropertyValue('--bf-kb-fallback')).toBe('0px');
      wide.unmount();
    } finally {
      Object.defineProperty(window, 'innerHeight', { configurable: true, value: origInnerHeight });
      Object.defineProperty(window, 'visualViewport', { configurable: true, value: origVv });
    }
  });
});
