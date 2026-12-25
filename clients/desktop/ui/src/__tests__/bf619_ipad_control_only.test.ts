import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '../gen/wire.gen';
import {
  int16ToPcm16leBase64,
  pcm16leBase64ToInt16,
  VoiceRecorderController,
} from '../lib/voice-recorder';
import {
  getCoreEndpoints,
  getHostPlatform,
  getPrimaryDeviceName,
  hostBridge,
  isControlOnlyHost,
  resetRuntimeCoreCredentials,
  type NativeMicChunkPayload,
} from '../rpc/host_bridge';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { clusterStore } from '../stores/cluster.svelte';
import { connStore } from '../stores/conn.svelte';
import { routerStore } from '../stores/router.svelte';
import { terminalSessionsStore } from '../stores/terminal_sessions.svelte';
import { workspaceStore } from '../stores/workspace.svelte';
import App from '../App.svelte';
import TitleBar from '../view/common/TitleBar.svelte';
import HomePane from '../view/home/HomePane.svelte';
import AgentAccountsPane from '../view/settings/AgentAccountsPane.svelte';
import PrefsSettingsPane from '../view/settings/PrefsSettingsPane.svelte';
import SecuritySettingsPane from '../view/settings/SecuritySettingsPane.svelte';
import SettingsModal from '../view/settings/SettingsModal.svelte';
import StorageImportPane from '../view/settings/StorageImportPane.svelte';
import ProfileMenu from '../view/sidebar/ProfileMenu.svelte';
import BotComputerLaunchpad from '../view/workbench/BotComputerLaunchpad.svelte';
import BrowserTab from '../view/workbench/BrowserTab.svelte';
import TakeoverSurface from '../view/workbench/TakeoverSurface.svelte';
import TerminalTab from '../view/workbench/TerminalTab.svelte';
import { mockRpcTransport } from './test_harness';

function setupBaseMocks(): void {
  mockRpcTransport(async (req) => {
    if (req.method === 'chat.snapshot') return { ok: true, result: { projects: [], bots: [] } };
    if (req.method === 'dev.cluster.status') {
      return { ok: true, result: { role: 'PRIMARY', primary_device_id: 'dev_primary' } };
    }
    if (req.method === 'dev.node.list') return { ok: true, result: { nodes: [] } };
    if (req.method === 'dev.remote_control.policy') {
      return { ok: true, result: { allow_desktop_takeover: true } };
    }
    if (req.method === 'tool.cu.action') return { ok: true, result: { ok: true } };
    if (req.method === 'tool.browser.acl.list') return { ok: true, result: { rules: [] } };
    return { ok: true, result: { ok: true } };
  });
}

describe('BF-619 W1-A: Desktop Svelte 5 isControlOnly gates & tablet native bridges', () => {
  beforeEach(() => {
    setupBaseMocks();
    resetRuntimeCoreCredentials();
    delete window.bfHost;
    connStore.status = 'connected';
    connStore.coreState = 'running';
    connStore.bannerMessage = '';
    connStore.reconnectCount = 0;
    clusterStore.nodes = [];
    clusterStore.status = {
      ...clusterStore.status,
      primaryDeviceName: 'desktop-win-01',
      localDeviceId: 'dev_local',
      remoteControlEnabled: true,
    };
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    routerStore.settingsOpen = false;
    routerStore.selectedBotId = 0;
    terminalSessionsStore.clearProject(0);
    terminalSessionsStore.clearProject(1);
  });

  afterEach(() => {
    vi.restoreAllMocks();
    mockRpcTransport(null);
    resetRuntimeCoreCredentials();
    delete window.bfHost;
  });

  it('host_bridge: defaults to desktop and exposes isControlOnly + 4 native bridges for tablet', async () => {
    expect(isControlOnlyHost()).toBe(false);
    expect(getHostPlatform()).toBe('desktop');
    expect(hostBridge.nativeMicStart).toBeUndefined();
    expect(hostBridge.nativeH264).toBeUndefined();

    const pairMock = vi.fn().mockResolvedValue({
      ok: true,
      apiBaseUrl: 'https://192.168.1.10:41680',
      wsUrl: 'wss://192.168.1.10:41680/ws',
      authToken: 'tok_ipad_1',
      primaryDeviceName: 'StudioMac',
    });
    const getSec = vi.fn().mockResolvedValue('secret_val');
    const setSec = vi.fn().mockResolvedValue({ ok: true });
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'ipad',
      primaryDeviceName: 'StudioMac',
      nativePairPrimary: pairMock,
      nativeSecureStorageGet: getSec,
      nativeSecureStorageSet: setSec,
    };

    expect(isControlOnlyHost()).toBe(true);
    expect(getHostPlatform()).toBe('ipad');
    expect(getPrimaryDeviceName()).toBe('StudioMac');
    expect((await hostBridge.nativePairPrimary?.())?.ok).toBe(true);
    expect(await hostBridge.nativeSecureStorageGet?.('bf_auth_token')).toBe('secret_val');
    expect((await hostBridge.nativeSecureStorageSet?.('bf_auth_token', 'v2'))?.ok).toBe(true);
    expect(pairMock).toHaveBeenCalledTimes(1);
    expect(getSec).toHaveBeenCalledWith('bf_auth_token');
    expect(setSec).toHaveBeenCalledWith('bf_auth_token', 'v2');
  });

  it('G1 TitleBar & R1 P2-3 ProfileMenu: desktop retains chrome/quit; iPad hides them and shows primary badge + repair', async () => {
    window.bfHost = {
      windowChromeStyle: 'win',
      isControlOnly: false,
      coreRestart: async () => ({ ok: true }),
    };
    connStore.status = 'offline';
    connStore.bannerMessage = '连接已断开';
    const tbDesktop = render(TitleBar, { connState: 'offline' });
    expect(screen.getByTestId('window-controls')).toBeTruthy();
    expect(screen.getByTestId('titlebar-restart-core-btn')).toBeTruthy();
    expect(screen.queryByTestId('titlebar-control-only-badge')).toBeNull();
    tbDesktop.unmount();

    const pmDesktop = render(ProfileMenu, {
      open: true,
      companionEnabled: false,
      onClose: () => {},
      onToggleCompanion: () => {},
      onOpenSettings: () => {},
    });
    expect(screen.getByTestId('profile-quit-btn')).toBeTruthy();
    pmDesktop.unmount();

    const pairMock = vi.fn().mockResolvedValue({
      ok: true,
      apiBaseUrl: 'https://10.0.0.5:41680',
      wsUrl: 'wss://10.0.0.5:41680/ws',
      authToken: 'tok_repaired',
      primaryDeviceName: 'OfficePC',
    });
    window.bfHost = {
      windowChromeStyle: 'win',
      isControlOnly: true,
      hostPlatform: 'ipad',
      primaryDeviceName: 'OfficePC',
      nativePairPrimary: pairMock,
    };

    connStore.status = 'connected';
    connStore.bannerMessage = '';
    const tbIpadOnline = render(TitleBar, { connState: 'connected' });
    expect(screen.queryByTestId('window-controls')).toBeNull();
    expect(screen.getByTestId('titlebar-nav-left').classList.contains('is-tablet-inset')).toBe(true);
    expect(screen.getByTestId('titlebar-status-dot')).toBeTruthy();
    expect(screen.getByTestId('titlebar-primary-pill').textContent).toContain('OfficePC');
    expect(screen.queryByTestId('titlebar-conn-badge')).toBeNull();
    expect(screen.queryByTestId('titlebar-control-only-badge')).toBeNull();
    tbIpadOnline.unmount();

    connStore.status = 'offline';
    connStore.bannerMessage = '主电脑已离线';
    const tbIpadOffline = render(TitleBar, { connState: 'offline' });
    expect(screen.queryByTestId('titlebar-restart-core-btn')).toBeNull();
    expect(screen.queryByTestId('titlebar-conn-badge')).toBeNull();
    expect(screen.getByTestId('titlebar-status-dot').classList.contains('is-offline')).toBe(true);
    expect(screen.getByTestId('titlebar-control-only-badge').textContent).toContain('未连接');
    const repairBtn = screen.getByTestId('titlebar-repair-primary-btn');
    await fireEvent.click(repairBtn);
    await waitFor(() => {
      expect(pairMock).toHaveBeenCalledTimes(1);
      expect(getCoreEndpoints().authToken).toBe('tok_repaired');
    });
    tbIpadOffline.unmount();

    const pmIpad = render(ProfileMenu, {
      open: true,
      companionEnabled: false,
      onClose: () => {},
      onToggleCompanion: () => {},
      onOpenSettings: () => {},
    });
    expect(screen.queryByTestId('profile-quit-btn')).toBeNull();
    pmIpad.unmount();
  });

  it('G2 App.svelte: skips setMinimizeToTray, hides desktop empty chrome when unpaired, removes role_tier=1 jargon, and supports LAN+Account+QR pairing', async () => {
    const setTrayMock = vi.fn();
    const discoverMock = vi.fn().mockResolvedValue({
      ok: true,
      peers: [
        {
          host: '192.168.1.88',
          port: 41689,
          deviceName: 'MacPC',
          role: 'primary',
          accountHint: 'alice',
          spkiFingerprint: 'a'.repeat(64),
        },
      ],
    });
    const loginMock = vi.fn().mockResolvedValue({
      ok: true,
      apiBaseUrl: 'http://192.168.1.88:41689',
      wsUrl: 'ws://192.168.1.88:41689/ws',
      authToken: 'tok_account_login_1',
      accountName: 'alice',
      primaryDeviceName: 'MacPC',
    });
    const pairMock = vi.fn().mockResolvedValue({
      ok: true,
      apiBaseUrl: 'http://192.168.1.99:41689',
      wsUrl: 'ws://192.168.1.99:41689/ws',
      authToken: 'tok_new_primary',
      primaryDeviceName: 'MainDesktop',
    });
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'ipad',
      authToken: '',
      setMinimizeToTray: setTrayMock,
      nativeDiscoverLan: discoverMock,
      nativeLoginPrimary: loginMock,
      nativePairPrimary: pairMock,
    };

    // Unpaired HomePane must hide desktop-only empty chrome
    connStore.status = 'offline';
    const homeUnpaired = render(HomePane, { onOpenPairGuide: () => {} });
    expect(screen.getByTestId('home-control-only-empty')).toBeTruthy();
    expect(screen.queryByTestId('home-import-legacy-btn')).toBeNull();
    expect(screen.queryByTestId('home-create-first-project-btn')).toBeNull();
    expect(screen.queryByTestId('home-new-project-btn')).toBeNull();
    expect(document.body.textContent ?? '').not.toContain('开启内嵌终端与浏览器');
    expect(document.body.textContent ?? '').not.toContain('导入旧版数据');
    homeUnpaired.unmount();

    const app = render(App);
    await waitFor(() => {
      expect(screen.getByTestId('control-only-pair-guide')).toBeTruthy();
    });
    expect(setTrayMock).not.toHaveBeenCalled();
    expect(screen.getByTestId('control-only-pair-guide').textContent ?? '').not.toContain('role_tier');

    // LAN auto-discovery prefills host and account name
    await waitFor(() => {
      expect(discoverMock).toHaveBeenCalledTimes(1);
      expect((screen.getByTestId('control-only-host-input') as HTMLInputElement).value).toBe(
        '192.168.1.88:41689',
      );
      expect((screen.getByTestId('control-only-account-input') as HTMLInputElement).value).toBe(
        'alice',
      );
    });

    // Direct Account + Passphrase + LAN Host login works cleanly
    const passInput = screen.getByTestId('control-only-passphrase-input') as HTMLInputElement;
    passInput.value = 'secret-pass-42';
    await fireEvent.click(screen.getByTestId('control-only-login-btn'));
    await waitFor(() => {
      expect(loginMock).toHaveBeenCalledWith(
        expect.objectContaining({
          host: '192.168.1.88',
          port: 41689,
          accountName: 'alice',
          passphrase: 'secret-pass-42',
          spkiFingerprint: undefined,
        }),
      );
      expect(getCoreEndpoints().authToken).toBe('tok_account_login_1');
      expect(screen.queryByTestId('control-only-pair-guide')).toBeNull();
    });
    app.unmount();

    // QR pairing flow also passes fallbackHost/fallbackPort and applies credentials
    resetRuntimeCoreCredentials();
    const appQr = render(App);
    await waitFor(() => {
      expect(screen.getByTestId('control-only-pair-guide')).toBeTruthy();
    });
    await fireEvent.click(screen.getByTestId('control-only-pair-btn'));
    await waitFor(() => {
      expect(pairMock).toHaveBeenCalledTimes(1);
      expect(getCoreEndpoints().authToken).toBe('tok_new_primary');
      expect(screen.queryByTestId('control-only-pair-guide')).toBeNull();
    });
    appQr.unmount();
  });

  it('G3 Workbench: Launchpad labels, TerminalTab hard-blocks local PTY, BrowserTab redirects, TakeoverSurface attaches/detaches H264', async () => {
    window.bfHost = { isControlOnly: true, hostPlatform: 'ipad' };

    const lp = render(BotComputerLaunchpad, { bot: null, onOpenTool: () => {} });
    expect(screen.getByTestId('workbench-tab-terminal').textContent).toContain('远端终端');
    expect(screen.getByTestId('workbench-tab-browser').textContent).toContain('远端浏览器');
    lp.unmount();

    const termCalls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.term.open') {
        const body = req.bodyBytes.length
          ? (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as Record<string, unknown>)
          : {};
        const params = (body.params ?? body) as Record<string, unknown>;
        termCalls.push(params);
        return { ok: true, result: { term_id: 91 } };
      }
      if (req.method === 'dev.remote_control.policy') {
        return { ok: true, result: { allow_desktop_takeover: true } };
      }
      if (req.method === 'tool.cu.action') return { ok: true, result: { ok: true } };
      return { ok: true, result: { ok: true } };
    });

    // No online desktop compute nodes -> must NEVER call tool.term.open without device_id
    clusterStore.nodes = [];
    const termEmpty = render(TerminalTab, { projId: 1 });
    await waitFor(() => {
      expect(screen.getByTestId('term-control-only-empty').textContent).toContain(
        '当前无在线执行电脑，无法打开远端终端',
      );
    });
    expect(termCalls.length).toBe(0);
    termEmpty.unmount();

    // Online desktop compute node present -> auto falls back to remote device_id
    clusterStore.nodes = [
      {
        deviceId: 'dev_win_node',
        name: 'WinWorkstation',
        osLabel: 'Windows',
        roleTier: ROLE_TIER.WORKSTATION,
        deviceFormFactor: 'desktop',
        botCap: 'harness_ready',
        isLocal: false,
        isPrimary: true,
        remoteControlAllowed: true,
        rttMs: 5,
        online: true,
        lastSeenMs: Date.now(),
        harnessCaps: {},
      },
    ];
    const termRemote = render(TerminalTab, { projId: 1 });
    await waitFor(() => {
      expect(termCalls.length).toBe(1);
    });
    expect(termCalls[0]?.device_id).toBe('dev_win_node');
    termRemote.unmount();

    // BrowserTab on iPad never calls Electron browserViewShowAndSyncBounds and shows remote banner
    const showBoundsMock = vi.fn();
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'ipad',
      browserViewShowAndSyncBounds: showBoundsMock,
    };
    const bt = render(BrowserTab, { projId: 1 });
    expect(screen.getByTestId('browser-control-only-banner')).toBeTruthy();
    expect(showBoundsMock).not.toHaveBeenCalled();
    bt.unmount();

    // TakeoverSurface attaches nativeH264 and detaches on unmount
    const attachMock = vi.fn().mockResolvedValue({ ok: true });
    const updateBoundsMock = vi.fn().mockResolvedValue(undefined);
    const detachMock = vi.fn().mockResolvedValue(undefined);
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'ipad',
      nativeH264: {
        attach: attachMock,
        updateBounds: updateBoundsMock,
        detach: detachMock,
      },
    };
    const tk = render(TakeoverSurface, { projId: 1, targetDeviceId: 'dev_win_node' });
    await waitFor(() => {
      expect(attachMock).toHaveBeenCalledWith('dev_win_node', expect.any(Object));
    });
    tk.unmount();
    await waitFor(() => {
      expect(detachMock).toHaveBeenCalled();
    });
  });

  it('G4-G6 Settings: hides local engines, tray toggle, local storage dir & cold backup on iPad while preserving desktop', async () => {
    // Desktop defaults intact
    delete window.bfHost;
    const acctDesk = render(AgentAccountsPane);
    expect(screen.getByTestId('accounts-tab-harness')).toBeTruthy();
    acctDesk.unmount();

    const prefsDesk = render(PrefsSettingsPane);
    expect(screen.getByTestId('prefs-minimize-tray-row')).toBeTruthy();
    prefsDesk.unmount();

    const storeDesk = render(StorageImportPane);
    expect(screen.getByTestId('storage-change-dir-btn')).toBeTruthy();
    expect(screen.getByTestId('storage-export-backup-btn')).toBeTruthy();
    expect(screen.getByTestId('storage-import-backup-btn')).toBeTruthy();
    storeDesk.unmount();

    const modalDesk = render(SettingsModal, { open: true });
    expect(screen.getByTestId('settings-app-edition').textContent).toContain('本地桌面版');
    modalDesk.unmount();

    // iPad pure control-only gates
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'ipad',
      primaryDeviceName: 'MainPC',
    };

    const acctIpad = render(AgentAccountsPane, { initialSubTab: 'harness' });
    expect(screen.queryByTestId('accounts-tab-harness')).toBeNull();
    expect(screen.queryByTestId('harness-install-card')).toBeNull();
    expect(screen.getByTestId('accounts-control-only-notice').textContent).toContain(
      '纯控制端不安装本机 CLI 引擎',
    );
    expect(screen.getByTestId('accounts-repair-primary-btn')).toBeTruthy();
    acctIpad.unmount();

    const secIpad = render(SecuritySettingsPane, { projId: 1 });
    expect(screen.getByTestId('security-workspace-card').textContent).toContain(
      '主电脑工作区路径（只读）',
    );
    expect(screen.getByTestId('security-control-only-card').textContent).toContain('TLS SPKI');
    expect(screen.getByTestId('security-control-only-card').textContent).toContain('Ed25519');
    expect(screen.getByTestId('security-control-only-card').textContent).not.toContain('role_tier');
    secIpad.unmount();

    const prefsIpad = render(PrefsSettingsPane);
    expect(screen.queryByTestId('prefs-minimize-tray-row')).toBeNull();
    prefsIpad.unmount();

    const storeIpad = render(StorageImportPane);
    expect(screen.queryByTestId('storage-change-dir-btn')).toBeNull();
    expect(screen.queryByTestId('storage-open-dir-btn')).toBeNull();
    expect(screen.queryByTestId('storage-export-backup-btn')).toBeNull();
    expect(screen.queryByTestId('storage-import-backup-btn')).toBeNull();
    expect(screen.getByTestId('storage-control-only-notice').textContent).toContain(
      '数据真源托管在主电脑 SQLite',
    );
    storeIpad.unmount();

    const modalIpad = render(SettingsModal, { open: true });
    expect(screen.getByTestId('settings-app-edition').textContent).toContain('纯控制端（平板）');
    modalIpad.unmount();
  });

  it('Native mic bridge: VoiceRecorderController consumes pcm16leBase64 chunks and stops native mic cleanly', async () => {
    const chunkListeners: Array<(p: NativeMicChunkPayload) => void> = [];
    const micStart = vi.fn().mockImplementation(async (cb: (p: NativeMicChunkPayload) => void) => {
      chunkListeners.push(cb);
      return { ok: true };
    });
    const micStop = vi.fn().mockResolvedValue({ ok: true });
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'ipad',
      nativeMicStart: micStart,
      nativeMicStop: micStop,
    };

    const segments: Array<{ audioB64: string; durationMs: number; isFinal: boolean }> = [];
    const levels: number[] = [];
    const recorder = new VoiceRecorderController({
      onLevel: (lvl) => levels.push(lvl),
      onSegment: (seg) => {
        segments.push({ audioB64: seg.audioB64, durationMs: seg.durationMs, isFinal: seg.isFinal });
      },
    });

    await recorder.start();
    expect(micStart).toHaveBeenCalledTimes(1);
    expect(recorder.isRecording).toBe(true);

    // Emit 2x 200ms (400ms total) active speech PCM16LE chunks
    const samples = new Int16Array(3200);
    for (let i = 0; i < samples.length; i += 1) {
      samples[i] = Math.round(Math.sin(i * 0.12) * 14000);
    }
    const b64 = int16ToPcm16leBase64(samples);
    expect(pcm16leBase64ToInt16(b64).length).toBe(3200);

    const emitChunk = chunkListeners[0];
    expect(emitChunk).toBeDefined();
    emitChunk?.({ pcm16leBase64: b64, sampleRate: 16000, rmsLevel: 0.42, elapsedMs: 200 });
    emitChunk?.({ pcm16leBase64: b64, sampleRate: 16000, rmsLevel: 0.45, elapsedMs: 400 });

    await recorder.stop();
    expect(micStop).toHaveBeenCalledTimes(1);
    expect(levels.length).toBeGreaterThan(0);
    expect(segments.length).toBe(1);
    expect(segments[0]?.isFinal).toBe(true);
    expect(segments[0]?.durationMs).toBeGreaterThanOrEqual(250);
  });

  it('P1-1 TakeoverSurface: single attach without $effect loop, visibilitychange detach+reattach, and ok=false canvas fallback', async () => {
    clusterStore.nodes = [
      {
        deviceId: 'dev_win_node',
        name: 'WinWorkstation',
        osLabel: 'Windows',
        roleTier: ROLE_TIER.WORKSTATION,
        deviceFormFactor: 'desktop',
        botCap: 'harness_ready',
        isLocal: false,
        isPrimary: true,
        remoteControlAllowed: true,
        rttMs: 5,
        online: true,
        lastSeenMs: Date.now(),
        harnessCaps: {},
      },
    ];

    // 1) Single attach (no attach->detach->attach loop when phase flips connecting->streaming)
    //    + visibilitychange hidden -> detach, visible -> re-attach
    const attachMock = vi.fn().mockResolvedValue({ ok: true });
    const updateBoundsMock = vi.fn().mockResolvedValue(undefined);
    const detachMock = vi.fn().mockResolvedValue(undefined);
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'ipad',
      nativeH264: { attach: attachMock, updateBounds: updateBoundsMock, detach: detachMock },
    };

    const hiddenDesc = Object.getOwnPropertyDescriptor(document, 'hidden');
    let hiddenVal = false;
    Object.defineProperty(document, 'hidden', { configurable: true, get: () => hiddenVal });
    try {
      const tk = render(TakeoverSurface, { projId: 1, targetDeviceId: 'dev_win_node' });
      await waitFor(() => {
        expect(screen.getByTestId('takeover-canvas').getAttribute('data-native-h264')).toBe('true');
        expect(screen.getByTestId('takeover-phase-badge').textContent?.trim()).toBe('桌面直播中');
      });
      // Let any microtasks/effects settle and confirm strictly 1 attach, 0 detach
      await new Promise((r) => setTimeout(r, 20));
      expect(attachMock).toHaveBeenCalledTimes(1);
      expect(detachMock).toHaveBeenCalledTimes(0);

      // Background -> detaches cleanly
      hiddenVal = true;
      document.dispatchEvent(new Event('visibilitychange'));
      await waitFor(() => {
        expect(detachMock).toHaveBeenCalledTimes(1);
        expect(screen.getByTestId('takeover-canvas').getAttribute('data-native-h264')).toBe('false');
      });

      // Foreground resume -> re-attaches cleanly while takeover remains active
      hiddenVal = false;
      document.dispatchEvent(new Event('visibilitychange'));
      await waitFor(() => {
        expect(attachMock).toHaveBeenCalledTimes(2);
        expect(screen.getByTestId('takeover-canvas').getAttribute('data-native-h264')).toBe('true');
      });

      tk.unmount();
      await waitFor(() => {
        expect(detachMock).toHaveBeenCalledTimes(2);
      });
    } finally {
      if (hiddenDesc) Object.defineProperty(document, 'hidden', hiddenDesc);
      else Reflect.deleteProperty(document, 'hidden');
    }

    // 2) attach() returns ok=false -> stays false, never fakes streaming, canvas fallback renders frames
    const failAttachMock = vi.fn().mockResolvedValue({ ok: false, error: 'media port unreachable' });
    const failDetachMock = vi.fn().mockResolvedValue(undefined);
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'ipad',
      nativeH264: { attach: failAttachMock, updateBounds: updateBoundsMock, detach: failDetachMock },
    };

    const tkFallback = render(TakeoverSurface, { projId: 1, targetDeviceId: 'dev_win_node' });
    await waitFor(() => {
      expect(failAttachMock).toHaveBeenCalledTimes(1);
    });
    await new Promise((r) => setTimeout(r, 20));
    expect(screen.getByTestId('takeover-canvas').getAttribute('data-native-h264')).toBe('false');
    expect(screen.getByTestId('takeover-phase-badge').textContent?.trim()).toBe('连接中');

    // Push a 2D canvas JPEG frame via TOPIC_TOOL_STATE -> cleanly streams on canvas fallback
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TOOL_STATE,
      payload: {
        target_device_id: 'dev_win_node',
        frame_data_url: 'data:image/png;base64,iVBORw0KGgo=',
        width: 1280,
        height: 720,
        frame_seq: 3,
      },
    });
    await waitFor(() => {
      expect(screen.getByTestId('takeover-phase-badge').textContent?.trim()).toBe('桌面直播中');
    });
    expect(screen.getByTestId('takeover-canvas').getAttribute('data-native-h264')).toBe('false');
    expect(failAttachMock).toHaveBeenCalledTimes(1);
    tkFallback.unmount();
  });
});
