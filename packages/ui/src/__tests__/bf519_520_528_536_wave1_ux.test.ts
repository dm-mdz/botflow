import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { RPC_LINK_IDS } from '@botflow/core/protocol';
import { resolveBotStatusDisplay } from '../lib/bot_status';
import { InteractionRegistry } from '../lib/interaction_registry';
import { stripModelTierSuffix } from '../lib/model_tiers';
import { VOICE_ERR_EMPTY } from '@botflow/core/state/voice';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { catalogStore, normalizeHarnessDiagItem } from '../bindings/catalog.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { overlayGate } from '../bindings/overlay_gate.svelte';
import { normalizePresenceState, presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { normalizeDecision, parseStructuredOptions, tasksStore } from '../bindings/tasks.svelte';
import { normalizeTodoItem, todosStore } from '../bindings/todos.svelte';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import { workspaceStore, type BotItem } from '../bindings/workspace.svelte';
import ChatApprovalDock from '../components/chat/ChatApprovalDock.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import ComposerVoiceButton from '../components/chat/ComposerVoiceButton.svelte';
import InteractionHost from '../components/chat/InteractionHost.svelte';
import { spliceTranscriptText } from '../components/chat/composer_focus';
import { ensureBuiltinInteractions } from '../components/chat/register_builtin_interactions';
import TitleBar from '../components/common/TitleBar.svelte';
import { resolveBotLiveStatus } from '../components/common/bot_poke_lines';
import BotSidebar from '../shells/wide/sidebar/BotSidebar.svelte';
import NotificationDrawer from '../shells/wide/sidebar/NotificationDrawer.svelte';
import { mockRpcTransport } from './test_harness';

function decodeParams(bytes: Uint8Array): Record<string, unknown> {
  if (!bytes || bytes.byteLength === 0) return {};
  try {
    const parsed = JSON.parse(new TextDecoder().decode(bytes)) as { params?: Record<string, unknown> };
    return parsed.params ?? {};
  } catch {
    return {};
  }
}

function makeBot(id: number, overrides: Partial<BotItem> = {}): BotItem {
  return {
    id,
    projId: 1,
    groupId: null,
    name: `Bot-${id}`,
    role: '研发',
    vendor: 'claude',
    model: 'claude-sonnet-4-5-high',
    reasoningTier: 'high',
    permMode: 'default',
    isManager: false,
    sortOrder: 0,
    hidden: false,
    pinned: false,
    handoffSummary: '',
    execDeviceId: 'dev-1',
    bindEpoch: 1,
    extraDirs: [],
    ...overrides,
  };
}

interface FakeAudioEnv {
  emitPcmFrame: (amplitude: number, sampleCount?: number) => void;
  getUserMedia: ReturnType<typeof vi.fn>;
  trackStop: ReturnType<typeof vi.fn>;
  ctxClose: ReturnType<typeof vi.fn>;
  restore: () => void;
}

function installFakeAudioEnv(opts?: { sampleRate?: number; failFirstOverconstrained?: boolean }): FakeAudioEnv {
  const sampleRate = opts?.sampleRate ?? 16_000;
  const origMediaDevices = navigator.mediaDevices;
  const origAudioCtx = window.AudioContext;
  const trackStop = vi.fn();
  const ctxClose = vi.fn(async () => undefined);
  let audioHandler: ((ev: AudioProcessingEvent) => void) | null = null;
  let gumCalls = 0;

  const getUserMedia = vi.fn(async (constraints?: MediaStreamConstraints) => {
    gumCalls += 1;
    if (opts?.failFirstOverconstrained && gumCalls === 1) {
      const err = new Error('overconstrained');
      err.name = 'OverconstrainedError';
      throw err;
    }
    void constraints;
    return { getTracks: () => [{ stop: trackStop }] };
  });

  Object.defineProperty(navigator, 'mediaDevices', {
    configurable: true,
    value: { getUserMedia },
  });

  class FakeAudioContext {
    sampleRate = sampleRate;
    state = 'running';
    destination = {};
    async resume() {}
    async close() {
      await ctxClose();
    }
    createMediaStreamSource() {
      return { connect: vi.fn(), disconnect: vi.fn() };
    }
    createScriptProcessor() {
      return {
        connect: vi.fn(),
        disconnect: vi.fn(),
        set onaudioprocess(fn: ((ev: AudioProcessingEvent) => void) | null) {
          audioHandler = fn;
        },
        get onaudioprocess() {
          return audioHandler;
        },
      };
    }
    createGain() {
      return { gain: { value: 0 }, connect: vi.fn(), disconnect: vi.fn() };
    }
  }

  Object.defineProperty(window, 'AudioContext', {
    configurable: true,
    value: FakeAudioContext,
  });

  return {
    emitPcmFrame(amplitude: number, sampleCount = 4000) {
      const data = new Float32Array(sampleCount);
      data.fill(amplitude);
      audioHandler?.({
        inputBuffer: { getChannelData: () => data },
      } as unknown as AudioProcessingEvent);
    },
    getUserMedia,
    trackStop,
    ctxClose,
    restore() {
      Object.defineProperty(navigator, 'mediaDevices', {
        configurable: true,
        value: origMediaDevices,
      });
      Object.defineProperty(window, 'AudioContext', {
        configurable: true,
        value: origAudioCtx,
      });
    },
  };
}

describe('Wave 1 W1-D: BF-520/532 presence, BF-528 structured cards & notif drawer, BF-519 focus & pill, BF-536 voice segments', () => {
  afterEach(() => {
    vi.useRealTimers();
    vi.restoreAllMocks();
    mockRpcTransport(null);
    presenceStore.byBot = {};
    workspaceStore.bots = [];
    tasksStore.tasks = [];
    tasksStore.decisions = [];
    tasksStore.pausedScopes = [];
    todosStore.items = [];
    catalogStore.harnessDiag = {};
    catalogStore.liveModelsByVendor = {};
    voiceAsrConfigStore.reset();
    draftsStore.clear(501);
    draftsStore.clear(502);
    routerStore.activePane = 'chat';
    routerStore.notificationsOpen = false;
    streamStore.clearConv(501);
  });

  it('TC-L1-13 & TC-L1-14 (BF-520 / BF-532): 11-state presenceStore, numeric+string decoding, snapshot hydration & pure bot-status mapping', () => {
    expect(normalizePresenceState(7)).toBe('WAITING_USER');
    expect(normalizePresenceState(0, 'TOOL_CALLING')).toBe('TOOL_CALLING');
    expect(normalizePresenceState('WAITING_APPROVAL')).toBe('WAITING_USER');
    expect(normalizePresenceState(9)).toBe('ERROR');
    expect(normalizePresenceState(10)).toBe('OFFLINE');

    // Snapshot hydration via workspaceStore.applySnapshot(snap.presences)
    workspaceStore.applySnapshot({
      presences: [
        {
          bot_id: 201,
          state: 7,
          state_name: 'WAITING_USER',
          presence_seq: 10,
          turn_id: 88,
          conv_id: 501,
          can_stop: true,
          wait_kind: 'decision',
          wait_ref_id: 'dec_uid_9',
        },
        {
          bot_id: 202,
          state: 9,
          state_name: 'ERROR',
          presence_seq: 5,
          error_summary: 'CLI 未登录',
        },
      ],
    });

    const p201 = presenceStore.get(201);
    expect(p201.state).toBe('WAITING_USER');
    expect(p201.waitKind).toBe('decision');
    expect(p201.waitRefId).toBe('dec_uid_9');
    expect(p201.canStop).toBe(true);

    // Out-of-order stale presence_seq <= 10 MUST be rejected
    expect(
      presenceStore.ingestTopicBot({ bot_id: 201, state: 0, state_name: 'IDLE', presence_seq: 10 }),
    ).toBe(false);
    expect(presenceStore.get(201).state).toBe('WAITING_USER');

    // Higher presence_seq advances cleanly
    expect(
      presenceStore.ingestTopicBot({ bot_id: 201, state: 6, state_name: 'TOOL_CALLING', presence_seq: 11 }),
    ).toBe(true);
    expect(presenceStore.get(201).state).toBe('TOOL_CALLING');
    expect(presenceStore.get(201).waitKind).toBeUndefined();

    // Pure mapping in bot-status.ts: ignores stale streamStore / tasksStore / todosStore
    const bot = makeBot(202, { vendor: 'claude' });
    catalogStore.harnessDiag = {
      claude: normalizeHarnessDiagItem({
        vendor: 'claude',
        status: 'ok',
        logged_in: true,
        installed: true,
        path: '/usr/local/bin/claude',
      }),
    };
    catalogStore.lastRefreshedAt = Date.now();

    const errDisp = resolveBotStatusDisplay(bot);
    expect(errDisp.status).toBe('error');
    expect(errDisp.title).toContain('CLI 未登录');

    presenceStore.clearErrorLocal(202);
    // BF-643-N5: Active non-optimistic streamStore fuses into bot-status even when presence is IDLE,
    // while stale todosStore items alone NEVER force busy/waiting when presence is IDLE.
    streamStore.ingestStreamDelta({ conv_id: 501, turn_id: 1, bot_id: 202, kind: 'text', delta: 'live' });
    todosStore.items = [
      { id: 't-stale', projId: 1, convId: 501, botId: 202, kind: 'approval', title: 'x', detail: '', createdAtMs: 1 },
    ];
    expect(resolveBotStatusDisplay(bot).status).toBe('busy');
    streamStore.clearConv(501);
    expect(resolveBotStatusDisplay(bot).status).toBe('idle');
    expect(resolveBotLiveStatus(202, 'idle')).toBe('idle');

    // Waiting sub-titles map 1:1 to waitKind
    presenceStore.ingestTopicBot({
      bot_id: 202,
      state: 7,
      state_name: 'WAITING_USER',
      wait_kind: 'question',
      wait_ref_id: 'td_q1',
      presence_seq: 6,
    });
    const waitDisp = resolveBotStatusDisplay(bot);
    expect(waitDisp.status).toBe('waiting');
    expect(waitDisp.title).toBe('待回答');
    expect(resolveBotLiveStatus(202, 'idle')).toBe('waiting');
  });

  it('TC-L1-19 & TC-L1-20 (BF-528): StructuredQuestionCard renders object & string options without [object Object], submits allow_once + submit answer_json, and deduplicates todo+decision', async () => {
    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      rpcCalls.push({ method: req.method, params: decodeParams(req.bodyBytes) });
      return { ok: true, result: { ok: true } };
    });

    // Structured option parser never emits [object Object]
    const parsed = parseStructuredOptions([
      { id: 'opt_a', label: '方案 A', desc: '低风险推荐路径', recommended: true },
      { id: 'opt_b', label: '方案 B', desc: '激进改造' },
    ]);
    expect(parsed).toHaveLength(2);
    expect(parsed[0]).toMatchObject({ id: 'opt_a', label: '方案 A', recommended: true });

    const normDec = normalizeDecision({
      id: 401,
      proj_id: 1,
      conv_id: 501,
      bot_id: 301,
      decision_uid: 'dec_dup_1',
      m4_todo_id: 'td_dup_1',
      title: '架构方案拍板',
      options_json: JSON.stringify([
        { id: 'opt_a', label: '方案 A', desc: '低风险', recommended: true },
        { id: 'opt_b', label: '方案 B' },
      ]),
      status: 'OPEN',
    });
    expect(normDec.options).toEqual(['方案 A', '方案 B']);
    expect(normDec.options.join(',')).not.toContain('[object Object]');

    // Both todo (M4) and decision share decisionUid -> InteractionHost MUST dedupe to 1 card
    const todoForDec = normalizeTodoItem({
      todo_id: 'td_dup_1',
      proj_id: 1,
      conv_id: 501,
      bot_id: 301,
      kind: 'decision',
      scope_pattern: 'dec_dup_1',
      title: '架构方案拍板',
      options_json: JSON.stringify({
        decision_id: 401,
        decision_uid: 'dec_dup_1',
        context: '请拍板发布策略',
        options: [
          { id: 'opt_a', label: '方案 A', desc: '低风险', recommended: true },
          { id: 'opt_b', label: '方案 B' },
        ],
      }),
    })!;
    const multiQTodo = normalizeTodoItem({
      todo_id: 'td_q_multi',
      proj_id: 1,
      conv_id: 501,
      bot_id: 301,
      kind: 'ask_question',
      title: '选择启用模块',
      payload_json: JSON.stringify({
        multi_select: true,
        allow_free_text: true,
        options: [
          { id: 'm1', label: '语音分段', recommended: true },
          { id: 'm2', label: '全局通知' },
        ],
      }),
    })!;
    todosStore.items = [todoForDec, multiQTodo];
    tasksStore.decisions = [normDec];

    const reg = new InteractionRegistry();
    ensureBuiltinInteractions(reg);
    const view = render(InteractionHost, {
      projId: 1,
      convId: 501,
      botId: 301,
      registry: reg,
      onOpenWorkbenchTab: () => undefined,
    });

    // QA-W1-05 + BF-558: Deduped to strictly 2 items (1/2 td_q_multi + 2/2 decision-card-401; M4 twin td_dup_1 suppressed)
    expect(screen.getByTestId('interaction-stepper-counter').textContent?.trim()).toBe('1 / 2');
    expect(screen.queryByTestId('approval-card-td_dup_1')).toBeNull();
    expect(view.container.textContent).not.toContain('[object Object]');
    expect(screen.getAllByTestId('structured-opt-recommended').length).toBeGreaterThanOrEqual(1);

    // Multi-select question submission: outer RPC action='allow_once', answer_json.action='submit'
    const qCard = screen.getByTestId('approval-card-td_q_multi');
    const cbs = qCard.querySelectorAll('input[type="checkbox"]');
    expect(cbs).toHaveLength(2);
    await fireEvent.click(cbs[0]!);
    await fireEvent.click(cbs[1]!);
    const noteInput = qCard.querySelector('[data-testid="structured-free-text"]') as HTMLInputElement;
    await fireEvent.input(noteInput, { target: { value: '一起上线' } });
    const submitBtn = qCard.querySelector('[data-testid="structured-submit-btn"]') as HTMLButtonElement;
    await fireEvent.click(submitBtn);

    await waitFor(() => {
      const ans = rpcCalls.find((c) => c.method === 'sec.todo.answer' && c.params.todo_id === 'td_q_multi');
      expect(ans).toBeDefined();
      expect(ans?.params.action).toBe('allow_once');
      const parsedAns = JSON.parse(String(ans?.params.answer_json ?? '{}')) as Record<string, unknown>;
      expect(parsedAns).toEqual({
        selected_ids: ['m1', 'm2'],
        free_text: '一起上线',
        action: 'submit',
      });
    });

    // After td_q_multi resolves, stepper collapses to the deduped task_decision card (decision-card-401)
    await waitFor(() => {
      expect(screen.getByTestId('decision-card-401')).toBeTruthy();
    });
    expect(screen.queryByTestId('approval-card-td_dup_1')).toBeNull();
    expect(view.container.textContent).not.toContain('[object Object]');
    expect(screen.getAllByTestId('structured-opt-recommended').length).toBeGreaterThanOrEqual(1);
    view.unmount();
  });

  it('TC-L1-21 & TC-L1-22 (BF-528): conv_id=0 routes current bot to dock with badge, isolates other bots to global TitleBar NotificationDrawer across Home/Tasks', async () => {
    todosStore.items = [
      normalizeTodoItem({
        todo_id: 'bg-cur-bot',
        proj_id: 1,
        conv_id: 0,
        bot_id: 301,
        kind: 'question',
        title: '当前 Bot 后台提问',
        options_json: JSON.stringify(['继续', '暂停']),
      })!,
      normalizeTodoItem({
        todo_id: 'bg-other-bot',
        proj_id: 1,
        conv_id: 0,
        bot_id: 302,
        kind: 'approval',
        title: '其他 Bot 后台审批',
      })!,
      normalizeTodoItem({
        todo_id: 'bg-device',
        proj_id: 0,
        conv_id: 0,
        bot_id: 0,
        kind: 'approval',
        title: '设备级全局授权',
      })!,
    ];

    // ChatApprovalDock with botId=301 shows bg-cur-bot with '后台任务' badge, hides bg-other-bot & bg-device
    const dock = render(ChatApprovalDock, {
      projId: 1,
      convId: 501,
      botId: 301,
      onOpenWorkbenchTab: () => undefined,
    });
    expect(screen.getByTestId('approval-card-bg-cur-bot')).toBeTruthy();
    expect(screen.getByTestId('structured-bg-badge').textContent).toContain('后台任务');
    expect(screen.queryByTestId('approval-card-bg-other-bot')).toBeNull();
    expect(screen.queryByTestId('approval-card-bg-device')).toBeNull();
    dock.unmount();

    // BF-582: TitleBar omits duplicate notification bell; BotSidebar keeps the sole sidebar-notif-btn entry toggling NotificationDrawer
    routerStore.activePane = 'home';
    const tb = render(TitleBar, { showWorkbenchToggle: false });
    const sb = render(BotSidebar);
    const dr = render(NotificationDrawer);
    expect(screen.queryByTestId('titlebar-notif-btn')).toBeNull();
    expect(screen.getByTestId('sidebar-notif-btn')).toBeTruthy();

    await fireEvent.click(screen.getByTestId('sidebar-notif-btn'));
    expect(routerStore.notificationsOpen).toBe(true);
    expect(screen.getByTestId('notification-drawer')).toBeTruthy();
    expect(screen.getByTestId('notification-item-bg-other-bot')).toBeTruthy();
    expect(screen.getByTestId('notification-item-bg-device')).toBeTruthy();
    expect(screen.getByTestId('notification-bg-tag-bg-other-bot').textContent).toContain('后台任务');
    dr.unmount();
    sb.unmount();
    tb.unmount();
  });

  it('TC-L1-06 ~ TC-L1-09 (BF-519): ComposerBar focus trio, global type-to-focus guards & cold-start model pill stripping', async () => {
    expect(stripModelTierSuffix('Claude Sonnet 4.5 High', 'claude')).toBe('Claude Sonnet 4.5');
    expect(stripModelTierSuffix('Gemini 4 Neon (High)', 'agy')).toBe('Gemini 4 Neon');
    expect(stripModelTierSuffix('Qwen / Qwen3 Max', 'opencode')).toBe('Qwen / Qwen3 Max');

    routerStore.activePane = 'chat';
    workspaceStore.bots = [makeBot(401, { vendor: 'claude', model: 'claude-sonnet-4-5-high', reasoningTier: 'high' })];

    // Mount an external search input to test activeEditable guard
    const searchInput = document.createElement('input');
    searchInput.setAttribute('data-testid', 'external-search');
    document.body.appendChild(searchInput);

    try {
      const view = render(ComposerBar, {
        convId: 501,
        botId: 401,
        initialVendor: 'claude',
        initialModel: 'claude-sonnet-4-5-high',
        initialTier: 'high',
      });

      // TC-L1-09: Cold-start model pill strips 'High' suffix & shows '· 高' on the right
      const trigger = screen.getByTestId('composer-model-trigger');
      expect(trigger.querySelector('.bf-cp-model-txt')?.textContent?.trim()).toBe('Claude Sonnet 4.5');
      expect(screen.getByTestId('composer-model-tier-tag').textContent).toContain('高');

      const textarea = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;
      const box = screen.getByTestId('composer-bar');

      // TC-L1-06: Click blank area of composer box focuses textarea; clicking internal button does not steal focus
      textarea.blur();
      await fireEvent.click(box);
      expect(document.activeElement).toBe(textarea);

      // TC-L1-07: Window focus restores focus when no editable control is focused
      textarea.blur();
      window.dispatchEvent(new Event('focus'));
      expect(document.activeElement).toBe(textarea);

      // TC-L1-08 positive: typing 'a' while unfocused focuses textarea and writes exactly 'a'
      textarea.blur();
      await fireEvent.keyDown(window, { key: 'a' });
      await tick();
      expect(document.activeElement).toBe(textarea);
      expect(draftsStore.get(501).text).toBe('a');

      // TC-L1-08 negative guards:
      // (a) Alt+V ignored
      textarea.blur();
      await fireEvent.keyDown(window, { key: 'v', altKey: true });
      expect(draftsStore.get(501).text).toBe('a');

      // (b) Cmd/Ctrl+C ignored
      await fireEvent.keyDown(window, { key: 'c', metaKey: true });
      await fireEvent.keyDown(window, { key: 'c', ctrlKey: true });
      expect(draftsStore.get(501).text).toBe('a');

      // (c) Overlay open ignored
      const rel = overlayGate.acquire('test-modal');
      await fireEvent.keyDown(window, { key: 'z' });
      expect(draftsStore.get(501).text).toBe('a');
      rel();

      // (d) Other editable input focused ignored
      searchInput.focus();
      await fireEvent.keyDown(window, { key: 'x' });
      expect(document.activeElement).toBe(searchInput);
      expect(draftsStore.get(501).text).toBe('a');

      // (e) IME composing ignored
      searchInput.blur();
      await fireEvent.keyDown(window, { key: 'a', isComposing: true });
      expect(draftsStore.get(501).text).toBe('a');

      view.unmount();
    } finally {
      searchInput.remove();
    }
  });

  it('TC-L1-35 ~ TC-L1-39 (BF-536 + BF-867): 0-RPC preheat, ordered multi-segment TOPIC_VOICE(15) merge, empty-audio hint, and conv-switch isolation', async () => {
    // 1. Smart CJK / English spacing
    expect(spliceTranscriptText('第一段', '第二段').next).toBe('第一段第二段');
    expect(spliceTranscriptText('hello', 'world').next).toBe('hello world');

    // 2. ComposerVoiceButton: 0-RPC preheat, empty-audio hint via -206008, ordered TOPIC_VOICE(15) segments, conv switch routes tail to original conv 501
    let configGetCalls = 0;
    let sessionSeq = 5190;
    let currentSessionId = 0;
    let stopMode: 'empty' | 'segments' = 'empty';

    mockRpcTransport(async (req) => {
      if (req.linkId === RPC_LINK_IDS['voice.asr.config.get']) {
        configGetCalls += 1;
        return { ok: true, result: { enabled: true, language: 'zh', format_bullets: false } };
      }
      if (req.linkId === RPC_LINK_IDS['voice.session.start']) {
        currentSessionId = ++sessionSeq;
        return { ok: true, result: { ok: true, session_id: currentSessionId } };
      }
      if (req.linkId === RPC_LINK_IDS['voice.session.stop']) {
        const sid = currentSessionId;
        const mode = stopMode;
        setTimeout(() => {
          if (mode === 'empty') {
            void pushRouter.handleMessage({
              topic: TOPICS.TOPIC_VOICE,
              payload: { session_id: sid, conv_id: 501, state: 'idle', level: 0, speech_active: false, seg_seq: 0, final_text: '', warn_code: 0, err_code: VOICE_ERR_EMPTY },
            });
          } else {
            void pushRouter.handleMessage({
              topic: TOPICS.TOPIC_VOICE,
              payload: { session_id: sid, conv_id: 501, state: 'idle', level: 0, speech_active: false, seg_seq: 2, final_text: '第二段话', warn_code: 0, err_code: 0 },
            });
          }
        }, 0);
        return { ok: true, result: { ok: true, session_id: sid, flushing: true } };
      }
      return { ok: true, result: { ok: true } };
    });

    // Preheat once at app startup
    await voiceAsrConfigStore.preheat();
    expect(configGetCalls).toBe(1);

    const hints: Array<string | null> = [];
    const errors: Array<string | null> = [];
    const delivered: Array<{ convId: number; text: string }> = [];

    const btnView = render(ComposerVoiceButton, {
      convId: 501,
      onInsertTranscriptForConv: (cid: number, text: string) => {
        delivered.push({ convId: cid, text });
        draftsStore.setText(cid, `${draftsStore.get(cid).text}${text}`);
      },
      onHint: (m: string | null) => hints.push(m),
      onError: (m: string | null) => errors.push(m),
    });

    // (a) Empty recording -> 0 extra config RPC; core pushes VOICE_ERR_EMPTY (-206008) -> clear onHint surfaced
    stopMode = 'empty';
    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await waitFor(() => expect(screen.getByTestId('composer-voice-btn').classList.contains('is-recording')).toBe(true));
    expect(configGetCalls).toBe(1);
    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await waitFor(() => {
      expect(hints.some((h) => typeof h === 'string' && h.length > 0)).toBe(true);
    });
    hints.length = 0;

    // (b) Seg 1 lands live via TOPIC_VOICE(15), switching convId to 502 triggers 5725 and routes Seg 2 strictly to original conv 501
    stopMode = 'segments';
    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await waitFor(() => expect(screen.getByTestId('composer-voice-btn').classList.contains('is-recording')).toBe(true));
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: { session_id: currentSessionId, conv_id: 501, state: 'rec', level: 48, speech_active: true, seg_seq: 1, final_text: '第一段话', warn_code: 0, err_code: 0 },
    });
    await btnView.rerender({
      convId: 502,
      onInsertTranscriptForConv: (cid: number, text: string) => {
        delivered.push({ convId: cid, text });
        draftsStore.setText(cid, `${draftsStore.get(cid).text}${text}`);
      },
      onHint: (m: string | null) => hints.push(m),
      onError: (m: string | null) => errors.push(m),
    });

    await waitFor(() => expect(delivered).toHaveLength(2));
    expect(delivered).toEqual([
      { convId: 501, text: '第一段话' },
      { convId: 501, text: '第二段话' },
    ]);
    expect(draftsStore.get(501).text).toBe('第一段话第二段话');
    expect(draftsStore.get(502).text).toBe('');
    expect(errors.filter(Boolean)).toHaveLength(0);
    expect(hints.filter(Boolean)).toHaveLength(0);
    btnView.unmount();
  });
});
