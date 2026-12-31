import { beforeEach, describe, expect, it } from 'vitest';
import {
  botStatusLabel,
  resolveBotStatusDisplay,
  resolveBotStatusFromParts,
  type BotAvatarStatus,
} from '../lib/bot_status';
import { catalogStore } from '../bindings/catalog.svelte';
import { clusterStore, isNodeHarnessReady } from '../bindings/cluster.svelte';
import { normalizeClusterNode } from '../bindings/cluster_helpers';
import { presenceStore, type BotPresenceState } from '../bindings/presence.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';
import { resetTestHarness } from './test_harness';

interface GoldenTaskRef {
  id: number;
  status: 'OPEN' | 'IN_PROGRESS' | 'REVIEW' | 'BLOCKED' | 'DONE';
}

interface GoldenPresenceVectorInput {
  presence_state: BotPresenceState;
  paused: boolean;
  active_turn_id: number;
  boot_resume_breaker: boolean;
  open_decisions_count: number;
  active_tasks: readonly GoldenTaskRef[];
  historical_tasks: readonly GoldenTaskRef[];
  device_can_run_bot: boolean;
  device_online: boolean;
}

interface GoldenPresenceVectorExpected {
  ui_status_badge: BotAvatarStatus;
  device_visible: boolean;
  device_greyed: boolean;
}

interface GoldenPresenceVector {
  id: string;
  description: string;
  input: GoldenPresenceVectorInput;
  expected: GoldenPresenceVectorExpected;
}

interface GoldenPresenceVectorFile {
  schema_version: number;
  vectors: readonly GoldenPresenceVector[];
}

// Identical 20-vector nested standalone fallback matching 00584143:schema/golden/presence_status_vectors.json (0 flat-field drift).
const CANONICAL_FALLBACK_FILE: GoldenPresenceVectorFile = {
  schema_version: 1,
  vectors: [
    {
      id: 'v01_idle_clean',
      description: 'IDLE bot on online capable device with zero decisions or tasks',
      input: {
        presence_state: 'IDLE',
        paused: false,
        active_turn_id: 0,
        boot_resume_breaker: false,
        open_decisions_count: 0,
        active_tasks: [],
        historical_tasks: [],
        device_can_run_bot: true,
        device_online: true,
      },
      expected: {
        ui_status_badge: 'idle',
        device_visible: true,
        device_greyed: false,
      },
    },
    {
      id: 'v02_bf704_idle_historical_review_never_waiting',
      description: 'BF-704: Historical REVIEW task MUST NOT override IDLE bot to waiting',
      input: {
        presence_state: 'IDLE',
        paused: false,
        active_turn_id: 0,
        boot_resume_breaker: false,
        open_decisions_count: 0,
        active_tasks: [],
        historical_tasks: [{ id: 101, status: 'REVIEW' }],
        device_can_run_bot: true,
        device_online: true,
      },
      expected: {
        ui_status_badge: 'idle',
        device_visible: true,
        device_greyed: false,
      },
    },
    {
      id: 'v03_bf704_idle_historical_blocked_never_waiting',
      description: 'BF-704: Historical BLOCKED task MUST NOT override IDLE bot to waiting',
      input: {
        presence_state: 'IDLE',
        paused: false,
        active_turn_id: 0,
        boot_resume_breaker: false,
        open_decisions_count: 0,
        active_tasks: [],
        historical_tasks: [{ id: 102, status: 'BLOCKED' }],
        device_can_run_bot: true,
        device_online: true,
      },
      expected: {
        ui_status_badge: 'idle',
        device_visible: true,
        device_greyed: false,
      },
    },
    {
      id: 'v04_bf704_idle_mixed_historical_tasks',
      description: 'BF-704: Multiple historical DONE/REVIEW/BLOCKED tasks keep IDLE bot idle',
      input: {
        presence_state: 'IDLE',
        paused: false,
        active_turn_id: 0,
        boot_resume_breaker: false,
        open_decisions_count: 0,
        active_tasks: [],
        historical_tasks: [
          { id: 103, status: 'REVIEW' },
          { id: 104, status: 'BLOCKED' },
          { id: 105, status: 'DONE' },
        ],
        device_can_run_bot: true,
        device_online: true,
      },
      expected: {
        ui_status_badge: 'idle',
        device_visible: true,
        device_greyed: false,
      },
    },
    {
      id: 'v05_idle_with_open_decision_waiting',
      description: 'IDLE bot with open_decisions_count > 0 maps to waiting',
      input: {
        presence_state: 'IDLE',
        paused: false,
        active_turn_id: 0,
        boot_resume_breaker: false,
        open_decisions_count: 1,
        active_tasks: [],
        historical_tasks: [],
        device_can_run_bot: true,
        device_online: true,
      },
      expected: {
        ui_status_badge: 'waiting',
        device_visible: true,
        device_greyed: false,
      },
    },
    {
      id: 'v06_waiting_user_authoritative',
      description: 'Authoritative WAITING_USER presence maps to waiting even with 0 open decisions',
      input: {
        presence_state: 'WAITING_USER',
        paused: false,
        active_turn_id: 880,
        boot_resume_breaker: false,
        open_decisions_count: 0,
        active_tasks: [],
        historical_tasks: [],
        device_can_run_bot: true,
        device_online: true,
      },
      expected: {
        ui_status_badge: 'waiting',
        device_visible: true,
        device_greyed: false,
      },
    },
    {
      id: 'v07_streaming_active_busy',
      description: 'Active STREAMING presence takes priority and maps to busy',
      input: {
        presence_state: 'STREAMING',
        paused: false,
        active_turn_id: 901,
        boot_resume_breaker: false,
        open_decisions_count: 0,
        active_tasks: [{ id: 201, status: 'IN_PROGRESS' }],
        historical_tasks: [],
        device_can_run_bot: true,
        device_online: true,
      },
      expected: {
        ui_status_badge: 'busy',
        device_visible: true,
        device_greyed: false,
      },
    },
    {
      id: 'v08_thinking_active',
      description: 'Active THINKING presence maps to thinking',
      input: {
        presence_state: 'THINKING',
        paused: false,
        active_turn_id: 902,
        boot_resume_breaker: false,
        open_decisions_count: 0,
        active_tasks: [],
        historical_tasks: [],
        device_can_run_bot: true,
        device_online: true,
      },
      expected: {
        ui_status_badge: 'thinking',
        device_visible: true,
        device_greyed: false,
      },
    },
    {
      id: 'v09_tool_calling_active_busy',
      description: 'Active TOOL_CALLING presence maps to busy',
      input: {
        presence_state: 'TOOL_CALLING',
        paused: false,
        active_turn_id: 903,
        boot_resume_breaker: false,
        open_decisions_count: 0,
        active_tasks: [],
        historical_tasks: [],
        device_can_run_bot: true,
        device_online: true,
      },
      expected: {
        ui_status_badge: 'busy',
        device_visible: true,
        device_greyed: false,
      },
    },
    {
      id: 'v10_starting_active_thinking',
      description: 'Active STARTING presence maps to thinking',
      input: {
        presence_state: 'STARTING',
        paused: false,
        active_turn_id: 904,
        boot_resume_breaker: false,
        open_decisions_count: 0,
        active_tasks: [],
        historical_tasks: [],
        device_can_run_bot: true,
        device_online: true,
      },
      expected: {
        ui_status_badge: 'thinking',
        device_visible: true,
        device_greyed: false,
      },
    },
    {
      id: 'v11_queued_thinking',
      description: 'QUEUED presence maps to thinking',
      input: {
        presence_state: 'QUEUED',
        paused: false,
        active_turn_id: 0,
        boot_resume_breaker: false,
        open_decisions_count: 0,
        active_tasks: [],
        historical_tasks: [],
        device_can_run_bot: true,
        device_online: true,
      },
      expected: {
        ui_status_badge: 'thinking',
        device_visible: true,
        device_greyed: false,
      },
    },
    {
      id: 'v12_cancelling_busy',
      description: 'CANCELLING presence maps to busy',
      input: {
        presence_state: 'CANCELLING',
        paused: false,
        active_turn_id: 905,
        boot_resume_breaker: false,
        open_decisions_count: 0,
        active_tasks: [],
        historical_tasks: [],
        device_can_run_bot: true,
        device_online: true,
      },
      expected: {
        ui_status_badge: 'busy',
        device_visible: true,
        device_greyed: false,
      },
    },
    {
      id: 'v13_bf684_breaker_clears_stale_streaming',
      description: 'BF-684/BF-685: boot_resume_breaker with active_turn_id==0 clears stale STREAMING to idle',
      input: {
        presence_state: 'STREAMING',
        paused: false,
        active_turn_id: 0,
        boot_resume_breaker: true,
        open_decisions_count: 0,
        active_tasks: [],
        historical_tasks: [],
        device_can_run_bot: true,
        device_online: true,
      },
      expected: {
        ui_status_badge: 'idle',
        device_visible: true,
        device_greyed: false,
      },
    },
    {
      id: 'v14_bf684_breaker_with_open_decision_waiting',
      description: 'BF-684/BF-685: boot_resume_breaker clears stale STREAMING then honors open_decisions_count > 0',
      input: {
        presence_state: 'STREAMING',
        paused: false,
        active_turn_id: 0,
        boot_resume_breaker: true,
        open_decisions_count: 2,
        active_tasks: [],
        historical_tasks: [],
        device_can_run_bot: true,
        device_online: true,
      },
      expected: {
        ui_status_badge: 'waiting',
        device_visible: true,
        device_greyed: false,
      },
    },
    {
      id: 'v15_error_authoritative',
      description: 'ERROR presence maps consistently to error across C11/TS/Dart',
      input: {
        presence_state: 'ERROR',
        paused: false,
        active_turn_id: 0,
        boot_resume_breaker: false,
        open_decisions_count: 0,
        active_tasks: [],
        historical_tasks: [],
        device_can_run_bot: true,
        device_online: true,
      },
      expected: {
        ui_status_badge: 'error',
        device_visible: true,
        device_greyed: false,
      },
    },
    {
      id: 'v16_paused_state',
      description: 'PAUSED presence maps consistently to paused across C11/TS/Dart',
      input: {
        presence_state: 'PAUSED',
        paused: true,
        active_turn_id: 0,
        boot_resume_breaker: false,
        open_decisions_count: 0,
        active_tasks: [],
        historical_tasks: [],
        device_can_run_bot: true,
        device_online: true,
      },
      expected: {
        ui_status_badge: 'paused',
        device_visible: true,
        device_greyed: false,
      },
    },
    {
      id: 'v17_paused_flag_overrides_streaming',
      description: 'Explicit paused=true overrides STREAMING presence to paused',
      input: {
        presence_state: 'STREAMING',
        paused: true,
        active_turn_id: 906,
        boot_resume_breaker: false,
        open_decisions_count: 0,
        active_tasks: [],
        historical_tasks: [],
        device_can_run_bot: true,
        device_online: true,
      },
      expected: {
        ui_status_badge: 'paused',
        device_visible: true,
        device_greyed: false,
      },
    },
    {
      id: 'v18_bf692_offline_capable_device_visible_greyed',
      description: 'BF-692: OFFLINE device with device_can_run_bot=true stays visible and greyed',
      input: {
        presence_state: 'OFFLINE',
        paused: false,
        active_turn_id: 0,
        boot_resume_breaker: false,
        open_decisions_count: 0,
        active_tasks: [],
        historical_tasks: [],
        device_can_run_bot: true,
        device_online: false,
      },
      expected: {
        ui_status_badge: 'offline',
        device_visible: true,
        device_greyed: true,
      },
    },
    {
      id: 'v19_bf692_non_bot_host_hidden',
      description: 'BF-692: Device with device_can_run_bot=false is hidden from working device bar',
      input: {
        presence_state: 'IDLE',
        paused: false,
        active_turn_id: 0,
        boot_resume_breaker: false,
        open_decisions_count: 0,
        active_tasks: [],
        historical_tasks: [],
        device_can_run_bot: false,
        device_online: true,
      },
      expected: {
        ui_status_badge: 'idle',
        device_visible: false,
        device_greyed: false,
      },
    },
    {
      id: 'v20_streaming_priority_over_historical_tasks',
      description: 'STREAMING active turn stays busy regardless of historical REVIEW tasks',
      input: {
        presence_state: 'STREAMING',
        paused: false,
        active_turn_id: 907,
        boot_resume_breaker: false,
        open_decisions_count: 0,
        active_tasks: [{ id: 202, status: 'IN_PROGRESS' }],
        historical_tasks: [{ id: 106, status: 'REVIEW' }],
        device_can_run_bot: true,
        device_online: true,
      },
      expected: {
        ui_status_badge: 'busy',
        device_visible: true,
        device_greyed: false,
      },
    },
  ],
};

function readRuntimeProc(): { cwd: () => string; env: Record<string, string | undefined> } | null {
  const proc = (
    globalThis as unknown as {
      process?: { cwd?: () => string; env?: Record<string, string | undefined> };
    }
  ).process;
  if (!proc?.cwd || !proc?.env) return null;
  return { cwd: () => proc.cwd!(), env: proc.env };
}

async function loadGoldenVectorFile(): Promise<{
  source: string;
  file: GoldenPresenceVectorFile;
}> {
  const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
    existsSync: (p: string) => boolean;
    readFileSync: (p: string, enc: 'utf8') => string;
  };
  const pathMod = (await import(/* @vite-ignore */ ['node', 'path'].join(':'))) as {
    resolve: (...parts: string[]) => string;
  };
  const proc = readRuntimeProc();
  const envPath = proc?.env.BOTFLOW_GOLDEN_PRESENCE_PATH?.trim() ?? '';
  const cwd = proc?.cwd() ?? '.';
  const candidates = [
    ...(envPath ? [envPath] : []),
    pathMod.resolve(cwd, '../../schema/golden/presence_status_vectors.json'),
    pathMod.resolve(cwd, 'schema/golden/presence_status_vectors.json'),
  ];
  for (const candidate of candidates) {
    if (!fsMod.existsSync(candidate)) continue;
    const parsed = JSON.parse(fsMod.readFileSync(candidate, 'utf8')) as GoldenPresenceVectorFile;
    if (
      parsed &&
      parsed.schema_version === 1 &&
      Array.isArray(parsed.vectors) &&
      parsed.vectors.length >= 20
    ) {
      return { source: candidate, file: parsed };
    }
  }
  return { source: 'standalone_fallback', file: CANONICAL_FALLBACK_FILE };
}

describe('BF-710 Gate 4: Cross-Client Golden Presence & Compute-Device Contract (TS Runner, 20/20 Nested Schema)', () => {
  beforeEach(() => {
    resetTestHarness();
    streamStore.activeBotPhase = {};
    presenceStore.byBot = {};
    tasksStore.tasks = [];
    tasksStore.decisions = [];
    tasksStore.pausedScopes = [];
    clusterStore.nodes = [];
  });

  it('satisfies all 20 nested golden presence & device vectors identically across resolveBotStatusDisplay, resolveBotStatusFromParts & isNodeHarnessReady', async () => {
    const { source, file } = await loadGoldenVectorFile();
    expect(file.schema_version, `${source}: schema_version`).toBe(1);
    expect(file.vectors, `${source}: vector count`).toHaveLength(20);
    if (source !== 'standalone_fallback') {
      expect(file, `${source}: standalone fallback must match frozen JSON 1:1`).toEqual(
        CANONICAL_FALLBACK_FILE,
      );
    }

    for (let i = 0; i < file.vectors.length; i += 1) {
      const v = file.vectors[i]!;
      expect(v.input, `${v.id}: nested input required`).toBeDefined();
      expect(v.expected, `${v.id}: nested expected required`).toBeDefined();
      const inp = v.input;
      const exp = v.expected;
      const botId = 9000 + i;
      const devId = `dev-golden-${i}`;

      const bot = normalizeBot({
        id: botId,
        proj_id: 1,
        name: `GoldenBot-${i}`,
        vendor: 'codex',
        model: 'gpt-5.4',
        exec_device_id: 'dev-local',
      });
      catalogStore.harnessDiag = {
        codex: {
          vendor: 'codex',
          installed: true,
          ready: true,
          unauthenticated: false,
          status: 'ok',
          loggedIn: true,
          enabled: true,
          version: '0.2.0',
          binPath: '/usr/local/bin/codex',
        },
      };
      const node = normalizeClusterNode(
        {
          device_id: devId,
          name: `Host-${i}`,
          os_label: inp.device_can_run_bot ? 'macOS' : 'iPadOS',
          device_form_factor: inp.device_can_run_bot ? 'desktop' : 'tablet',
          role_tier: inp.device_can_run_bot ? 3 : 1,
          online: inp.device_online,
          is_local: false,
          is_primary: false,
          can_run_bot: inp.device_can_run_bot,
          bot_cap: inp.device_can_run_bot ? 'harness_ready' : 'control_only',
          harness_caps: inp.device_can_run_bot
            ? { codex: { enabled: true, version: '0.2.0' } }
            : {},
        },
        'dev-primary',
        'dev-local',
      );
      clusterStore.nodes = [node];
      const deviceVisible = isNodeHarnessReady(node);
      const deviceGreyed = deviceVisible && !node.online;
      expect(deviceVisible, `${v.id}: device_visible mismatch`).toBe(exp.device_visible);
      expect(deviceGreyed, `${v.id}: device_greyed mismatch`).toBe(exp.device_greyed);

      presenceStore.byBot = {
        [botId]: {
          botId,
          state: inp.presence_state,
          bootEpoch: 1,
          presenceSeq: 1,
          activeTurnId: inp.active_turn_id > 0 ? inp.active_turn_id : null,
          activeConvId: inp.active_turn_id > 0 ? 1 : null,
          execDeviceId: 'dev-local',
          leaseExpireMs: 0,
          canStop: inp.presence_state === 'STREAMING' || inp.presence_state === 'THINKING',
        },
      };
      streamStore.activeBotPhase = {};
      tasksStore.tasks = [
        ...inp.active_tasks.map((tk) => ({
          id: tk.id,
          projId: 1,
          title: `Active ${tk.id}`,
          description: '',
          batchId: null,
          status: tk.status,
          assigneeBotId: botId,
          updatedAtMs: Date.now(),
        })),
        ...inp.historical_tasks.map((ht) => ({
          id: ht.id,
          projId: 1,
          title: `Hist ${ht.id}`,
          description: '',
          batchId: null,
          status: ht.status,
          assigneeBotId: botId,
          updatedAtMs: Date.now() - 3600_000,
        })),
      ];
      tasksStore.decisions = Array.from({ length: inp.open_decisions_count }, (_, idx) => ({
        id: 7000 + i * 10 + idx,
        decisionUid: `dec_golden_${i}_${idx}`,
        projId: 1,
        question: `Decision ${idx}`,
        options: ['Approve', 'Reject'],
        status: 'OPEN',
        createdAtMs: Date.now(),
      }));
      tasksStore.pausedScopes = inp.paused
        ? [{ scopeType: 'bot', scopeId: botId, paused: true, reason: 'golden', pausedMs: Date.now() }]
        : [];

      // BF-684/BF-685: boot_resume_breaker with active_turn_id===0 clears stale busy state via real clearLocalBusy.
      if (inp.boot_resume_breaker && inp.active_turn_id === 0) {
        presenceStore.clearLocalBusy(botId);
      }

      // Open decisions promote post-breaker IDLE presence to WAITING_USER (never historical REVIEW/BLOCKED tasks!).
      const postBreaker = presenceStore.get(botId);
      const effectivePresenceState: BotPresenceState =
        !inp.paused && postBreaker.state === 'IDLE' && inp.open_decisions_count > 0
          ? 'WAITING_USER'
          : postBreaker.state;
      if (effectivePresenceState !== postBreaker.state) {
        presenceStore.byBot = {
          ...presenceStore.byBot,
          [botId]: {
            ...postBreaker,
            state: effectivePresenceState,
            waitKind: 'decision',
          },
        };
      }

      const display = resolveBotStatusDisplay(bot);
      const label = botStatusLabel(display.status);
      expect(display.status, `${v.id}: ui_status_badge mismatch`).toBe(exp.ui_status_badge);
      expect(display.title, `${v.id}: zero sleep/zZ title`).not.toMatch(/休眠|Sleeping|zZ/);
      expect(label, `${v.id}: zero sleep/zZ badge`).not.toMatch(/休眠|Sleeping|zZ/);
      if (exp.ui_status_badge === 'idle') {
        expect(label, `${v.id}: idle label must never be 待确认`).toBe('空闲');
      }

      const direct = resolveBotStatusFromParts(
        effectivePresenceState,
        inp.paused,
        catalogStore.harnessDiag.codex,
        true,
        { waitKind: effectivePresenceState === 'WAITING_USER' ? 'decision' : undefined },
      );
      expect(direct.status, `${v.id}: direct parts mismatch`).toBe(exp.ui_status_badge);
    }
  });

  it('standalone fallback matches the exact 20-vector nested schema with zero flat-field drift', () => {
    expect(CANONICAL_FALLBACK_FILE.schema_version).toBe(1);
    expect(CANONICAL_FALLBACK_FILE.vectors).toHaveLength(20);
    for (const v of CANONICAL_FALLBACK_FILE.vectors) {
      const raw = v as unknown as Record<string, unknown>;
      expect(raw.presence_state).toBeUndefined();
      expect(raw.expected_status).toBeUndefined();
      expect(typeof v.input.device_can_run_bot).toBe('boolean');
      expect(typeof v.input.device_online).toBe('boolean');
      expect(typeof v.expected.ui_status_badge).toBe('string');
      expect(typeof v.expected.device_visible).toBe('boolean');
      expect(typeof v.expected.device_greyed).toBe('boolean');
    }
  });

  it('BF-692 golden device vector: offline compute device with can_run_bot=true remains visible & greyed while non-bot host stays hidden', () => {
    const offlineCompute = normalizeClusterNode(
      {
        device_id: 'dev-win-offline',
        name: 'desktop-win-01',
        os_label: 'Windows',
        device_form_factor: 'desktop',
        role_tier: 3,
        online: false,
        is_local: false,
        is_primary: false,
        can_run_bot: true,
        bot_cap: 'harness_ready',
        harness_caps: { codex: { enabled: true, version: '0.2.0' } },
      },
      'dev-primary',
      'dev-local',
    );
    expect(offlineCompute.deviceId).toBe('dev-win-offline');
    expect(offlineCompute.online).toBe(false);
    expect(offlineCompute.botCap).toBe('harness_ready');
    expect(offlineCompute.harnessCaps.codex?.enabled).toBe(true);
    expect(isNodeHarnessReady(offlineCompute)).toBe(true);

    const nonBotHost = normalizeClusterNode(
      {
        device_id: 'dev-ipad-ctrl',
        name: 'iPad Pro',
        os_label: 'iPadOS',
        device_form_factor: 'tablet',
        role_tier: 1,
        online: true,
        is_local: false,
        is_primary: false,
        can_run_bot: false,
        bot_cap: 'control_only',
        harness_caps: {},
      },
      'dev-primary',
      'dev-local',
    );
    expect(isNodeHarnessReady(nonBotHost)).toBe(false);
  });
});
