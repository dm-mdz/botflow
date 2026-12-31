import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import {
  DEFAULT_VOICE_HOTKEY,
  formatVoiceHotkeyLabel,
  matchVoiceHotkeyEvent,
  toElectronAccelerator,
  validateVoiceHotkey,
  voiceHotkeyBus,
} from '../lib/voice_hotkey';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { subscribeVoiceStatePush } from '../bindings/actions/voice_rpc_actions';
import { VoiceSessionController } from '../components/chat/voice_session_controller';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore, normalizeClusterNode, type ClusterNode } from '../bindings/cluster.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import ChatPane from '../components/chat/ChatPane.svelte';
import VoiceAsrSettingsCard from '../components/settings/settings/VoiceAsrSettingsCard.svelte';
import VoiceHotkeySettingRow from '../components/settings/settings/VoiceHotkeySettingRow.svelte';
import BotDynamicTab from '../components/workbench/workbench/BotDynamicTab.svelte';
import DeviceSquareCard from '../components/workbench/workbench/DeviceSquareCard.svelte';
import TakeoverSurface from '../components/workbench/workbench/TakeoverSurface.svelte';
import {
  isLocalOrEmptyRemoteTarget,
  resolveRemoteTargetDisplayName,
} from '../components/workbench/workbench/takeover_surface_helpers';
import { resolveDefaultRemoteDeviceId } from '../components/workbench/workbench/workbench_pane_helpers';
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

  it('BF-628 + BF-867: VoiceSessionController forwards remote_pcm chunks to 5728 and delivers sequential TOPIC_VOICE(15) final_text', async () => {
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

    const pcmChunks: string[] = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.session.start') return { ok: true, result: { ok: true, session_id: 6281 } };
      if (req.method === 'voice.session.pcm') {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: { pcm_b64?: string } };
        pcmChunks.push(String(parsed.params?.pcm_b64 ?? ''));
        return { ok: true, result: { ok: true, accepted_bytes: 3200 } };
      }
      if (req.method === 'voice.session.stop') {
        setTimeout(() => {
          void pushRouter.handleMessage({
            topic: TOPICS.TOPIC_VOICE,
            payload: { session_id: 6281, conv_id: 0, state: 'idle', level: 0, speech_active: false, seg_seq: 1, final_text: '短句指令', warn_code: 0, err_code: 0 },
          });
        }, 0);
        return { ok: true, result: { ok: true, session_id: 6281, flushing: true } };
      }
      return { ok: true, result: { ok: true } };
    });

    const finals: string[] = [];
    const ctrl = new VoiceSessionController({ onDeliver: (_cid, t) => finals.push(t) });
    await ctrl.start({ convId: 0, language: 'zh' });
    micHolder.emit?.({ pcm16leBase64: 'AAAA', sampleRate: 16000, rmsLevel: 0.4, elapsedMs: 100 });
    await ctrl.stop();
    await ctrl.waitForTerminal(500);
    expect(pcmChunks).toEqual(['AAAA']);
    expect(finals).toEqual(['短句指令']);
    ctrl.destroy();
  });

  it('BF-628 V-09..V-11: 5720/5721 proxy fields align 1:1 with Rev3, TOPIC_VOICE(15) carries failover fields, and VoiceProxyHostSection renders cleanly (no 本机 on iPad)', async () => {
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

    let seenPush: { final_text: string; executed_on_device_id?: string; failover_used?: boolean; failover_from_device_id?: string } | null = null;
    const off = subscribeVoiceStatePush((p) => { seenPush = p; });
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: {
        session_id: 6282,
        conv_id: 0,
        state: 'idle',
        level: 0,
        speech_active: false,
        seg_seq: 1,
        final_text: '转写完成',
        warn_code: 0,
        err_code: 0,
        executed_on_device_id: 'dev_win',
        failover_used: true,
        failover_from_device_id: 'dev_mac',
      },
    });
    off();
    expect(seenPush).toMatchObject({
      final_text: '转写完成',
      executed_on_device_id: 'dev_win',
      failover_used: true,
      failover_from_device_id: 'dev_mac',
    });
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
