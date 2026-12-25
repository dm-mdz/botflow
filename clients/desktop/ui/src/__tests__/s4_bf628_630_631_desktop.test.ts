import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '../gen/wire.gen';
import {
  DEFAULT_VOICE_HOTKEY,
  formatVoiceHotkeyLabel,
  matchVoiceHotkeyEvent,
  toElectronAccelerator,
  validateVoiceHotkey,
  voiceHotkeyBus,
} from '../lib/voice-hotkey';
import {
  int16ToPcm16leBase64,
  transcribeVoiceSegment,
  VoiceRecorderController,
  type VoiceSegmentPayload,
} from '../lib/voice-recorder';
import { VoiceVadSegmenter } from '../lib/voice-vad-segmenter';
import { chatStore } from '../stores/chat.svelte';
import { clusterStore, normalizeClusterNode, type ClusterNode } from '../stores/cluster.svelte';
import { prefsStore } from '../stores/prefs.svelte';
import { presenceStore } from '../stores/presence.svelte';
import { routerStore } from '../stores/router.svelte';
import { streamStore } from '../stores/stream.svelte';
import { voiceAsrConfigStore } from '../stores/voice_asr_config.svelte';
import { workspaceStore } from '../stores/workspace.svelte';
import { normalizeBot, normalizeProject } from '../stores/workspace_normalizers';
import ChatPane from '../view/chat/ChatPane.svelte';
import VoiceAsrSettingsCard from '../view/settings/VoiceAsrSettingsCard.svelte';
import VoiceHotkeySettingRow from '../view/settings/VoiceHotkeySettingRow.svelte';
import BotDynamicTab from '../view/workbench/BotDynamicTab.svelte';
import DeviceSquareCard from '../view/workbench/DeviceSquareCard.svelte';
import TakeoverSurface from '../view/workbench/TakeoverSurface.svelte';
import {
  isLocalOrEmptyRemoteTarget,
  resolveRemoteTargetDisplayName,
} from '../view/workbench/takeover-surface-helpers';
import { resolveDefaultRemoteDeviceId } from '../view/workbench/workbench-pane-helpers';
import { mockHostBridge, mockRpcTransport } from './test_harness';

function makePcm(samples: number, amp: number): Int16Array {
  const out = new Int16Array(samples);
  for (let i = 0; i < samples; i += 1) {
    out[i] = Math.round(Math.sin(i * 0.2) * amp);
  }
  return out;
}

describe('S4 #26061: BF-628 (VAD 20ms/80ms + Proxy + Hotkey), BF-630 (Visible-Conv), BF-631 (iPad controlOnly)', () => {
  const origBfHost = window.bfHost;

  afterEach(() => {
    cleanup();
    window.bfHost = origBfHost;
    mockRpcTransport(null);
    voiceHotkeyBus.reset();
    prefsStore.resetVoiceHotkey();
    prefsStore.setVoiceHotkeyGlobal(false);
    prefsStore.setLang('zh-CN');
    voiceAsrConfigStore.reset();
    streamStore.clearVisibleConvOverride();
    streamStore.clearConv(63001);
    streamStore.clearConv(63002);
    streamStore.clearConv(63003);
    routerStore.convId = 0;
    clusterStore.nodes = [];
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    presenceStore.byBot = {};
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    vi.restoreAllMocks();
  });

  it('BF-628 + BF-679: 1:1 Yiwei single-frame silence reset (level>=8), 890ms pause cut & 100ms first-utterance final', async () => {
    // 1:1 Yiwei_C: level < 8 stays idle (does not enter spoken); level >= 8 immediately resets trailingSilenceMs=0
    const vad = new VoiceVadSegmenter();
    for (let i = 0; i < 15; i += 1) {
      const dec = vad.pushFrame({ level: 4, frameMs: 20 });
      expect(dec.isSpeech).toBe(false);
      expect(vad.isSpoken).toBe(false);
    }
    for (let i = 0; i < 25; i += 1) vad.pushFrame({ level: 70, frameMs: 20 }); // 500ms speech
    for (let i = 0; i < 25; i += 1) vad.pushFrame({ level: 0, frameMs: 20 }); // 500ms silence
    expect(vad.trailingSilenceMs).toBe(500);
    // Single speech sub-frame (level >= 8) immediately clears trailingSilenceMs (no 80ms re-arm delay)
    const resumed = vad.pushFrame({ level: 12, frameMs: 20 });
    expect(resumed.isSpeech).toBe(true);
    expect(resumed.trailingSilenceMs).toBe(0);

    // End-to-end on VoiceRecorderController via Tablet 100ms native chunks:
    // 1) First utterance 100ms short command manually stopped -> emits segment (>= 3200B, NOT too_short)!
    const micHolder: {
      emit: ((p: { pcm16leBase64: string; sampleRate: number; rmsLevel: number; elapsedMs: number }) => void) | null;
    } = { emit: null };
    mockHostBridge({
      isControlOnly: true,
      hostPlatform: 'ipad',
      nativeMicStart: async (cb) => {
        micHolder.emit = cb;
        return { ok: true };
      },
      nativeMicStop: async () => ({ ok: true }),
    });

    const segs: VoiceSegmentPayload[] = [];
    const empties: string[] = [];
    const rec = new VoiceRecorderController({
      onSegment: (s) => { segs.push(s); },
      onEmptyAudio: (r) => { empties.push(r); },
    });
    await rec.start();
    micHolder.emit?.({
      pcm16leBase64: int16ToPcm16leBase64(makePcm(1600, 12000)), // 100ms first utterance
      sampleRate: 16000,
      rmsLevel: 0.4,
      elapsedMs: 100,
    });
    await rec.stop();
    expect(empties).toEqual([]);
    expect(segs).toHaveLength(1);
    expect(segs[0]?.isFinal).toBe(true);
    expect(segs[0]?.durationMs).toBeGreaterThanOrEqual(100);

    // 2) 400ms speech + 1000ms silence (>= 890ms Yiwei short pause threshold) -> auto pause cut
    const segs2: VoiceSegmentPayload[] = [];
    const rec2 = new VoiceRecorderController({ onSegment: (s) => { segs2.push(s); } });
    await rec2.start();
    for (let i = 0; i < 2; i += 1) {
      micHolder.emit?.({
        pcm16leBase64: int16ToPcm16leBase64(makePcm(3200, 12000)),
        sampleRate: 16000,
        rmsLevel: 0.4,
        elapsedMs: (i + 1) * 200,
      });
    }
    for (let i = 0; i < 5; i += 1) {
      micHolder.emit?.({
        pcm16leBase64: int16ToPcm16leBase64(new Int16Array(3200)),
        sampleRate: 16000,
        rmsLevel: 0,
        elapsedMs: 400 + (i + 1) * 200,
      });
    }
    expect(segs2.length).toBe(1);
    await rec2.stop();
  });

  it('BF-628 V-09..V-11: 5720..5723 proxy fields align 1:1 with Rev3 and VoiceProxyHostSection renders cleanly (no 本机 on iPad)', async () => {
    mockHostBridge({ isControlOnly: true, hostPlatform: 'ipad' });
    const savedBodies: Record<string, unknown>[] = [];
    mockRpcTransport(async (req) => {
      const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes) || '{}') as Record<string, unknown>;
      const params = (parsed.params ?? parsed) as Record<string, unknown>;
      if (req.method === 'voice.asr.config.get') {
        return {
          ok: true,
          result: {
            enabled: true,
            mode: 'local',
            endpoint_url: 'http://127.0.0.1:8765/v1/audio/transcriptions',
            language: 'zh',
            format_bullets: true,
            proxy_device_id: 'dev_mac',
            proxy_policy: 'auto_failover',
            fallback_device_ids: ['dev_win'],
            active_proxy_device_id: 'dev_mac',
            proxy_candidates: [
              { device_id: 'dev_mac', name: 'MacMini', online: true, is_primary: true, is_local: true, has_api_key: false, local_asr_ready: true },
              { device_id: 'dev_win', name: 'desktop-win-01', online: true, is_primary: false, is_local: false, has_api_key: true, local_asr_ready: false },
            ],
          },
        };
      }
      if (req.method === 'voice.asr.config.set') {
        savedBodies.push(params);
        return { ok: true, result: { ok: true, active_proxy_device_id: params.proxy_device_id } };
      }
      if (req.method === 'voice.asr.transcribe') {
        return {
          ok: true,
          result: {
            ok: true,
            text: '转写完成',
            latency_ms: 120,
            executed_on_device_id: 'dev_win',
            failover_used: true,
            failover_from_device_id: 'dev_mac',
          },
        };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(VoiceAsrSettingsCard);
    const select = (await screen.findByTestId('settings-asr-proxy-host')) as HTMLSelectElement;
    expect(select.value).toBe('dev_mac');
    // BF-631 invariant inside proxy selector: iPad must show 当前连接, NEVER 本机
    expect(select.textContent).toContain('当前连接');
    expect(select.textContent).not.toContain('本机');

    await fireEvent.change(select, { target: { value: 'dev_win' } });
    const failoverChk = screen.getByTestId('settings-asr-proxy-failover') as HTMLInputElement;
    expect(failoverChk.checked).toBe(true);
    await fireEvent.click(failoverChk);
    await fireEvent.click(screen.getByTestId('settings-asr-save-btn'));
    await waitFor(() => expect(savedBodies.length).toBeGreaterThan(0));
    expect(savedBodies.at(-1)?.proxy_device_id).toBe('dev_win');
    expect(savedBodies.at(-1)?.proxy_policy).toBe('pinned');

    const tr = await transcribeVoiceSegment({ audioB64: 'AAAA', proxyDeviceId: 'dev_mac' });
    expect(tr.ok).toBe(true);
    expect(tr.executedOnDeviceId).toBe('dev_win');
    expect(tr.failoverUsed).toBe(true);
    expect(tr.failoverFromDeviceId).toBe('dev_mac');
    view.unmount();
  });

  it('BF-628 V-12..V-17: Voice hotkey validation rejects Shift-only printable combos, detects conflicts, matches Opt+A via e.code, and rolls back globalShortcut conflict', async () => {
    expect(DEFAULT_VOICE_HOTKEY).toBe('Alt+A');
    expect(formatVoiceHotkeyLabel('Alt+A', true)).toBe('⌥A');
    expect(formatVoiceHotkeyLabel('Alt+A', false)).toBe('Alt+A');
    expect(toElectronAccelerator('Ctrl+Shift+V')).toBe('Control+Shift+V');

    // macOS Option+A reports e.key === 'å' but e.code === 'KeyA'
    expect(matchVoiceHotkeyEvent(new KeyboardEvent('keydown', { key: 'å', code: 'KeyA', altKey: true }), 'Alt+A')).toBe(true);

    // Layer 1: Reject Shift-only printable/space (V-17), bare key, system-reserved; allow F8 / Shift+F8
    const shiftA = validateVoiceHotkey('Shift+A', false);
    expect(shiftA.ok).toBe(false);
    if (!shiftA.ok) expect(shiftA.code).toBe('SHIFT_ONLY_PRINTABLE');
    const shiftSpace = validateVoiceHotkey('Shift+Space', false);
    expect(shiftSpace.ok).toBe(false);
    if (!shiftSpace.ok) expect(shiftSpace.code).toBe('SHIFT_ONLY_PRINTABLE');
    expect(validateVoiceHotkey('A', false).ok).toBe(false);
    expect(validateVoiceHotkey('Meta+Q', true).ok).toBe(false);
    expect(validateVoiceHotkey('F8', false).ok).toBe(true);
    expect(validateVoiceHotkey('Shift+F8', false).ok).toBe(true);

    // Layer 2: App conflict detection (V-15)
    const ctrlF = validateVoiceHotkey('Ctrl+F', false);
    expect(ctrlF.ok).toBe(false);
    if (!ctrlF.ok) expect(ctrlF.code).toBe('APP_CONFLICT');
    expect(validateVoiceHotkey('Alt+V', false).ok).toBe(true);

    // UI VoiceHotkeySettingRow + globalShortcut conflict rollback (V-16)
    const setGlobalSpy = vi.fn(async (accel: string | null) =>
      accel ? { ok: false, code: 'GLOBAL_SHORTCUT_CONFLICT' } : { ok: true },
    );
    mockHostBridge({ windowChromeStyle: 'win', isControlOnly: false, setVoiceGlobalShortcut: setGlobalSpy });

    const view = render(VoiceHotkeySettingRow);
    const capBtn = screen.getByTestId('settings-voice-hotkey-input');
    expect(capBtn.textContent?.trim()).toBe('Alt+A');
    expect(screen.getByTestId('settings-voice-hotkey-alt-a-tip')).toBeTruthy();

    await fireEvent.click(capBtn);
    await fireEvent.keyDown(capBtn, { key: 'A', code: 'KeyA', shiftKey: true });
    expect(screen.getByTestId('settings-voice-hotkey-error').textContent).toContain('Shift');
    expect(prefsStore.voiceHotkey).toBe('Alt+A');

    await fireEvent.keyDown(capBtn, { key: 'v', code: 'KeyV', altKey: true });
    expect(prefsStore.voiceHotkey).toBe('Alt+V');

    const globalChk = screen.getByTestId('settings-voice-hotkey-global') as HTMLInputElement;
    await fireEvent.click(globalChk);
    await waitFor(() => expect(setGlobalSpy).toHaveBeenCalledWith('Alt+V'));
    await waitFor(() => expect(prefsStore.voiceHotkeyGlobal).toBe(false));
    expect(screen.getByTestId('settings-voice-hotkey-error').textContent).toContain('已被系统或其他应用占用');
    view.unmount();
  });

  it('BF-630 P0-1(a/b/c): lightweightOnly/needsHydrate forces single-flight 5929, clears stale placeholder on bg finish, and scopes onWsOpen & heartbeat to visibleConvIds', async () => {
    const bot1 = normalizeBot({ id: 9101, proj_id: 1, name: 'Bot1', vendor: 'agy', model: 'gemini-4-neon-high', is_manager: true });
    const bot2 = normalizeBot({ id: 9102, proj_id: 1, name: 'Bot2', vendor: 'agy', model: 'gemini-4-neon-high' });
    workspaceStore.projects = [normalizeProject({ id: 1, name: 'BF', work_dir: '/repo', manager_bot_id: 9101 })];
    workspaceStore.bots = [bot1, bot2];
    chatStore.conversations = [
      { id: 63001, projId: 1, title: 'Conv1', isGroup: false, dissolved: false, memberBotIds: [9101], unreadCount: 0, pinned: false },
      { id: 63002, projId: 1, title: 'Conv2', isGroup: false, dissolved: false, memberBotIds: [9102], unreadCount: 0, pinned: false },
      { id: 63003, projId: 1, title: 'Conv3', isGroup: false, dissolved: false, memberBotIds: [9102], unreadCount: 0, pinned: false },
    ];

    const resumeCalls: number[] = [];
    const historyCalls: number[] = [];
    mockRpcTransport(async (req) => {
      const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes) || '{}') as Record<string, unknown>;
      const params = (parsed.params ?? parsed) as Record<string, unknown>;
      if (req.method === 'chat.stream.resume') {
        resumeCalls.push(Number(params.conv_id ?? 0));
        return { ok: true, result: { active: false } };
      }
      if (req.method === 'chat.msg.history') {
        historyCalls.push(Number(params.conv_id ?? 0));
        return { ok: true, result: { items: [] } };
      }
      return { ok: true, result: {} };
    });

    // Only 63001 is visible
    streamStore.setVisibleConvIds(new Set([63001]), true);
    // Heartbeat on background conv 63002 MUST NOT send 5929
    streamStore.enqueueStreamDelta({ conv_id: 63002, turn_id: 5, turn_uid: 't5', bot_id: 9102, kind: 'heartbeat' });
    expect(resumeCalls).toEqual([]);
    expect(streamStore.getHot(63002)?.lightweightOnly).toBe(true);
    expect(streamStore.getHot(63002)?.needsHydrate).toBe(true);

    // Scoped onWsOpen resumes ONLY visible conv 63001 (0 background fanout)
    await streamStore.resumeVisibleActiveStreams();
    expect(resumeCalls).toEqual([63001]);

    // Background conv 63003 has a stale streaming placeholder, then finishes in background -> needsHydrate=true
    chatStore.beginOptimisticPlaceholder(63003, 9102);
    expect(chatStore.getMessages(63003).length).toBe(1);
    streamStore.enqueueStreamDelta({ conv_id: 63003, turn_id: 9, turn_uid: 't9', bot_id: 9102, kind: 'done' });
    expect(streamStore.getHot(63003)?.active).toBe(false);
    expect(streamStore.getHot(63003)?.needsHydrate).toBe(true);

    // Switching ChatPane into 63003 clears stale streaming placeholder and forces history load
    routerStore.convId = 63003;
    const pane = render(ChatPane, { convId: 63003, projId: 1, paneVisible: true });
    await tick();
    await new Promise((r) => setTimeout(r, 15));
    expect(historyCalls).toContain(63003);
    expect(chatStore.getMessages(63003)).toHaveLength(0);
    expect(streamStore.getHot(63003)?.needsHydrate).toBe(false);
    pane.unmount();
  });

  it('BF-631 T-01..T-06: iPad controlOnly bans 本机, distinguishes 当前连接/主节点/运行主机, unlocks direct-core takeover, and guards OS label & control_only filter', () => {
    mockHostBridge({ isControlOnly: true, hostPlatform: 'ipad', windowChromeStyle: 'mac' });

    // Guard (a): Windows host with missing raw os MUST NOT be mislabeled as macOS on iPadOS
    const normWin = normalizeClusterNode({ device_id: 'dev_win', name: 'desktop-win-01', is_local: true, online: true }, 'dev_mac', 'dev_win');
    expect(normWin.osLabel).toBe('桌面端');
    const unnamedLocal = normalizeClusterNode({ device_id: 'dev_local', is_local: true, online: true }, 'dev_local', 'dev_local');
    expect(unnamedLocal.name).toBe('当前连接电脑');

    const localPrimary: ClusterNode = {
      deviceId: 'dev_mac',
      name: 'primary-mac-01',
      osLabel: 'macOS',
      deviceFormFactor: 'desktop',
      roleTier: ROLE_TIER.WORKSTATION,
      online: true,
      rttMs: 4,
      isLocal: true,
      isPrimary: true,
      remoteControlAllowed: true,
      botCap: 'harness_ready',
      harnessCaps: {},
    };
    const ipadSelf: ClusterNode = {
      ...localPrimary,
      deviceId: 'dev_ipad',
      name: 'iPad Air 4',
      isLocal: false,
      isPrimary: false,
      botCap: 'control_only',
    };
    clusterStore.nodes = [ipadSelf, localPrimary];
    clusterStore.status.localDeviceId = 'dev_mac';

    // Guard (c): resolveDefaultRemoteDeviceId skips control_only & allows local primary on controlOnly
    expect(resolveDefaultRemoteDeviceId(null, true)).toBe('dev_mac');
    expect(isLocalOrEmptyRemoteTarget('dev_mac', 'dev_mac', localPrimary, true)).toBe(false);
    expect(isLocalOrEmptyRemoteTarget('dev_mac', 'dev_mac', localPrimary, false)).toBe(true);
    expect(resolveRemoteTargetDisplayName('dev_local', { isLocal: true }, false, (s) => s, true)).toBe('当前连接电脑');

    // DeviceSquareCard on iPad: 0 本机, shows 当前连接 + meta 主节点 + 运行主机 + remote control button!
    const card = render(DeviceSquareCard, {
      node: localPrimary,
      managed: true,
      isCurrent: true,
      onToggleManaged: () => {},
      onConnect: () => {},
    });
    expect(card.container.textContent).toContain('当前连接');
    expect(card.container.textContent).toContain('主节点');
    expect(card.container.textContent).toContain('运行主机');
    expect(card.container.textContent).not.toContain('本机');
    expect(screen.getByTestId('device-connect-btn-dev_mac')).toBeTruthy();
    card.unmount();

    // TakeoverSurface on iPad with empty target shows iPad copy (0 本机无需远程控制自己)
    const tkEmpty = render(TakeoverSurface, { targetDeviceId: '' });
    expect(screen.getByTestId('takeover-local-empty-notice').textContent).toBe('当前暂无可远程连接的在线电脑');
    tkEmpty.unmount();

    // BotDynamicTab unnamed fallback shows 当前连接电脑 (0 本机)
    clusterStore.nodes = [];
    const dyn = render(BotDynamicTab, { bot: null });
    expect(dyn.container.textContent).not.toContain('本机电脑');
    dyn.unmount();
  });
});
