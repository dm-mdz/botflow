import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { BF_ERRORS, RPC_LINK_IDS } from '@botflow/core/protocol';
import { ROLE_TIER } from '@botflow/core/protocol';
import { clientDiagRing } from '../lib/client_diag_ring';
import { RpcError, rpcClient } from '../rpc/client';
import { formatRpcError, isDmBusyError, isPrimaryUnreachableError } from '../rpc/error_format';
import {
  resetRuntimeCoreCredentials,
  setRuntimeCoreCredentials,
  type NativeHttpRequest,
} from '../rpc/host_bridge';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { controlPrimaryRedirector } from '../bindings/control_primary_redirector.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { normalizeSettingsTab, routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { dispatchChatComposerSend } from '../components/chat/bot_perspective';
import ChatPane from '../components/chat/ChatPane.svelte';
import TitleBar from '../components/common/TitleBar.svelte';
import BotDynamicTab from '../components/workbench/workbench/BotDynamicTab.svelte';
import { mockRpcTransport } from './test_harness';

function installIpadHost(opts?: {
  apiBaseUrl?: string;
  wsUrl?: string;
  authToken?: string;
  primaryDeviceName?: string;
  onHttp?: (req: NativeHttpRequest) => Promise<{ ok: boolean; status: number; bodyText?: string; timeout?: boolean }>;
  discoverPeers?: Array<{ host: string; port: number; deviceName: string; deviceId?: string; role?: string }>;
  secureStorage?: Map<string, string>;
}): { secureStorage: Map<string, string>; appliedCreds: Array<Record<string, unknown>> } {
  const secureStorage = opts?.secureStorage ?? new Map<string, string>();
  const appliedCreds: Array<Record<string, unknown>> = [];
  (window as unknown as { __bfTabletApplyCredentials?: (c: Record<string, unknown>) => void }).__bfTabletApplyCredentials = (c) => {
    appliedCreds.push(c);
  };
  (window as unknown as { bfHost?: Record<string, unknown> }).bfHost = {
    isControlOnly: true,
    hostPlatform: 'ipad',
    windowChromeStyle: 'mac',
    apiBaseUrl: opts?.apiBaseUrl ?? 'http://192.168.1.10:41689',
    wsUrl: opts?.wsUrl ?? 'ws://192.168.1.10:41689/ws',
    authToken: opts?.authToken ?? 'tok_ipad_secret_12345',
    primaryDeviceName: opts?.primaryDeviceName ?? 'desktop-win-01',
    nativeHttpRequest: opts?.onHttp,
    nativeDiscoverLan: async () => ({ ok: true, peers: opts?.discoverPeers ?? [] }),
    nativeSecureStorageGet: async (k: string) => secureStorage.get(k) ?? null,
    nativeSecureStorageSet: async (k: string, v: string) => {
      secureStorage.set(k, v);
      return { ok: true };
    },
  };
  return { secureStorage, appliedCreds };
}

describe('BF-662: iPad Follower Auto-Redirect, Cross-Host UID/Draft Migration & Full Chinese Error i18n', () => {
  beforeEach(() => {
    vi.restoreAllMocks();
    clientDiagRing.reset();
    controlPrimaryRedirector.reset();
    resetRuntimeCoreCredentials();
    draftsStore.clearAll();
    chatStore.resetForHostSwitch();
    routerStore.projId = 0;
    routerStore.selectedBotId = 0;
    routerStore.convId = 0;
    routerStore.closePairGuide();
    routerStore.settingsOpen = false;
    clusterStore.init();
  });

  afterEach(() => {
    controlPrimaryRedirector.reset();
    resetRuntimeCoreCredentials();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    delete (window as unknown as { __bfTabletApplyCredentials?: unknown }).__bfTabletApplyCredentials;
  });

  it('T1: iPad attached to desktop-win-01 probes 6404 on Mac (even when desktop-win-01 marks Mac offline), tears down old WS, persists Keychain, and migrates UID + draft losslessly (conv_uid present)', async () => {
    const probeRequests: NativeHttpRequest[] = [];
    const { secureStorage } = installIpadHost({
      onHttp: async (req) => {
        const body = req.bodyBase64 ? (JSON.parse(atob(req.bodyBase64)) as { method?: string; link_id?: number }) : {};
        if (body.method === 'dev.cluster.status' || body.link_id === 6404) {
          probeRequests.push(req);
          return {
            ok: true,
            status: 200,
            bodyText: JSON.stringify({
              ok: true,
              result: {
                role: 'PRIMARY',
                cluster_epoch: 4,
                primary_device_id: 'dev_mac',
                local_device_id: 'dev_mac',
              },
            }),
          };
        }
        if (body.method === 'chat.conv.list') {
          return {
            ok: true,
            status: 200,
            bodyText: JSON.stringify({
              ok: true,
              result: {
                items: [
                  { id: 98349, conv_uid: 'c_dao', proj_id: 200, title: 'Dao DM', is_group: false, member_bot_ids: [86889] },
                ],
              },
            }),
          };
        }
        return { ok: true, status: 200, bodyText: JSON.stringify({ ok: true, result: { items: [], messages: [] } }) };
      },
    });
    secureStorage.set(
      'bf_paired_primary_v1',
      JSON.stringify({ apiBaseUrl: 'http://192.168.1.10:41689', spkiFingerprint: 'old_fp_abc' }),
    );

    // Seed desktop-win-01 state (botId=13, convId=34, convUid='c_dao') with unsent draft + positive replyTo.msgId
    workspaceStore.projects = [{ id: 1, projUid: 'p_bf', name: 'BotFlow', workspacePath: '/w' } as never];
    workspaceStore.bots = [{ id: 13, projId: 1, botUid: 'b_dao', name: 'Dao', dmConvId: 34, vendor: 'agy' } as never];
    chatStore.conversations = [
      { id: 34, convUid: 'c_dao', projId: 1, title: 'Dao DM', isGroup: false, dissolved: false, memberBotIds: [13] },
    ];
    routerStore.projId = 1;
    routerStore.selectedBotId = 13;
    routerStore.convId = 34;
    draftsStore.setText(34, '测试草稿');
    draftsStore.setReplyTo(34, { msgId: 999, sender: 'Dao', snippet: '引用原文' });

    clusterStore.status = {
      ...clusterStore.status,
      role: 'FOLLOWER_SYNCED',
      epoch: 4,
      primaryDeviceId: 'dev_mac',
      localDeviceId: 'dev_win',
      primaryDeviceName: 'primary-mac-01',
    };
    clusterStore.nodes = [
      {
        deviceId: 'dev_win',
        name: 'desktop-win-01',
        osLabel: 'Windows',
        deviceFormFactor: 'desktop',
        roleTier: ROLE_TIER.WORKSTATION,
        online: true,
        rttMs: 2,
        isLocal: true,
        isPrimary: false,
        remoteControlAllowed: true,
        addrLan: '192.168.1.10:41689',
        harnessCaps: {},
      },
      {
        deviceId: 'dev_mac',
        name: 'primary-mac-01',
        osLabel: 'macOS',
        deviceFormFactor: 'desktop',
        roleTier: ROLE_TIER.WORKSTATION,
        online: false, // desktop-win-01 falsely reports Mac offline!
        rttMs: 0,
        isLocal: false,
        isPrimary: true,
        remoteControlAllowed: true,
        addrLan: '192.168.1.20:41689',
        harnessCaps: {},
      },
    ];

    const reconnectSpy = vi.spyOn(rpcClient, 'reconnectNow').mockImplementation(() => {});
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.conv.list') {
        return {
          ok: true,
          result: {
            conversations: [
              { id: 98349, conv_uid: 'c_dao', proj_id: 200, title: 'Dao DM', is_group: false, member_bot_ids: [86889] },
            ],
          },
        };
      }
      if (req.method === 'chat.msg.history') return { ok: true, result: { messages: [] } };
      return { ok: true, result: {} };
    });

    controlPrimaryRedirector.attachCoordinator({
      bootstrapCoreData: async () => {
        workspaceStore.projects = [{ id: 200, projUid: 'p_bf', name: 'BotFlow', workspacePath: '/mac' } as never];
        workspaceStore.bots = [{ id: 86889, projId: 200, botUid: 'b_dao', name: 'Dao', dmConvId: 98349, vendor: 'agy' } as never];
        clusterStore.status = {
          ...clusterStore.status,
          role: 'PRIMARY',
          epoch: 4,
          primaryDeviceId: 'dev_mac',
          localDeviceId: 'dev_mac',
          primaryDeviceName: 'primary-mac-01',
        };
      },
    });
    controlPrimaryRedirector.start();

    const redirected = await controlPrimaryRedirector.triggerUrgentRedirect('test_t1');
    expect(redirected).toBe(true);

    // 1. Probed real link_id=6404 with Bearer token
    expect(probeRequests).toHaveLength(1);
    expect(probeRequests[0]!.url).toBe('http://192.168.1.20:41689/rpc');
    const sentBody = JSON.parse(atob(probeRequests[0]!.bodyBase64!)) as { link_id: number; method: string };
    expect(sentBody.link_id).toBe(RPC_LINK_IDS['dev.cluster.status']);
    expect(sentBody.link_id).toBe(6404);
    expect(probeRequests[0]!.headers?.Authorization).toBe('Bearer tok_ipad_secret_12345');

    // 2. Old desktop-win-01 WS forcibly closed via reconnectNow with Mac endpoint
    expect(reconnectSpy).toHaveBeenCalledWith({
      apiBaseUrl: 'http://192.168.1.20:41689',
      wsUrl: 'ws://192.168.1.20:41689/ws',
      authToken: 'tok_ipad_secret_12345',
    });

    // 3. Keychain updated and plain http clears stale spkiFingerprint
    const persisted = JSON.parse(secureStorage.get('bf_paired_primary_v1')!) as Record<string, unknown>;
    expect(persisted.apiBaseUrl).toBe('http://192.168.1.20:41689');
    expect(persisted.spkiFingerprint).toBe('');

    // 4. Cross-host UID remap & draft lossless migration
    expect(routerStore.projId).toBe(200);
    expect(routerStore.selectedBotId).toBe(86889);
    expect(routerStore.convId).toBe(98349);
    expect(draftsStore.get(34).text).toBe('');
    expect(draftsStore.get(98349).text).toBe('测试草稿');
    expect(draftsStore.get(98349).replyTo?.msgId).toBe(-1);
    expect(draftsStore.get(98349).replyTo?.isPartial).toBe(true);
    expect(controlPrimaryRedirector.redirectNotice).toContain('已自动切回主设备 primary-mac-01');

    // 5. BF-658 DFX anchor recorded without token/IP leaks
    const report = clientDiagRing.formatTextReport({ client: 'ipad' });
    expect(report).toContain('%%01CLI_WS/6/PROXY_FAILOVER(l):');
    expect(report).not.toContain('tok_ipad_secret_12345');
    expect(report).not.toContain('192.168.1.20');
  });

  it('T2: remaps cleanly when chat.conv.list omits conv_uid (S3 P2-2) and detects switch even if creds were pre-mutated by modal/shim (S3 P2-1)', async () => {
    installIpadHost({ apiBaseUrl: 'http://192.168.1.10:41689' });
    controlPrimaryRedirector.syncActiveEndpoint('http://192.168.1.10:41689');

    workspaceStore.projects = [{ id: 1, projUid: 'p_1', name: 'P1', workspacePath: '/a' } as never];
    workspaceStore.bots = [{ id: 13, projId: 1, botUid: 'b_1', name: 'Worker', dmConvId: 34, vendor: 'agy' } as never];
    chatStore.conversations = [
      { id: 34, projId: 1, title: 'Worker DM', isGroup: false, dissolved: false, memberBotIds: [13] }, // NO convUid!
    ];
    routerStore.projId = 1;
    routerStore.selectedBotId = 13;
    routerStore.convId = 34;
    draftsStore.setText(34, '缺省convUid草稿');

    // Simulate ControlOnlyPairModal / shim pre-mutating runtime credentials BEFORE switchControlHostEndpoint runs!
    setRuntimeCoreCredentials({
      apiBaseUrl: 'http://192.168.1.20:41689',
      wsUrl: 'ws://192.168.1.20:41689/ws',
      authToken: 'tok_new',
    });

    vi.spyOn(rpcClient, 'reconnectNow').mockImplementation(() => {});
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.conv.list') {
        return {
          ok: true,
          result: {
            items: [
              // conv_uid intentionally omitted by 90df58a2 core
              { id: 777, proj_id: 99, title: 'Worker DM', is_group: false, member_bot_ids: [555] },
            ],
          },
        };
      }
      if (req.method === 'chat.msg.history') return { ok: true, result: { messages: [] } };
      return { ok: true, result: {} };
    });

    controlPrimaryRedirector.attachCoordinator({
      bootstrapCoreData: async () => {
        workspaceStore.projects = [{ id: 99, projUid: 'p_1', name: 'P1', workspacePath: '/b' } as never];
        workspaceStore.bots = [{ id: 555, projId: 99, botUid: 'b_1', name: 'Worker', dmConvId: 777, vendor: 'agy' } as never];
      },
    });

    const ok = await controlPrimaryRedirector.switchControlHostEndpoint(
      {
        apiBaseUrl: 'http://192.168.1.20:41689',
        wsUrl: 'ws://192.168.1.20:41689/ws',
        authToken: 'tok_new',
        primaryDeviceName: 'primary-mac-01',
      },
      { source: 'manual_pair' },
    );

    expect(ok).toBe(true);
    expect(routerStore.projId).toBe(99);
    expect(routerStore.selectedBotId).toBe(555);
    expect(routerStore.convId).toBe(777);
    expect(draftsStore.get(34).text).toBe('');
    expect(draftsStore.get(777).text).toBe('缺省convUid草稿');
  });

  it('T3: eventless Topic 13 triggers 6404 probe, 401 opens pairGuidePrefill without dropping conn, and 5 failed probes coalesce into 1 DFX slot (60s)', async () => {
    let statusToReturn = 503;
    installIpadHost({
      onHttp: async () => ({
        ok: false,
        status: statusToReturn,
        bodyText: '',
      }),
    });
    clusterStore.status = {
      ...clusterStore.status,
      role: 'FOLLOWER_SYNCED',
      epoch: 4,
      primaryDeviceId: 'dev_mac',
      localDeviceId: 'dev_win',
    };
    clusterStore.nodes = [
      {
        deviceId: 'dev_mac',
        name: 'primary-mac-01',
        osLabel: 'macOS',
        deviceFormFactor: 'desktop',
        roleTier: ROLE_TIER.WORKSTATION,
        online: false,
        rttMs: 0,
        isLocal: false,
        isPrimary: true,
        remoteControlAllowed: true,
        addrLan: '192.168.1.20:41689',
        harnessCaps: {},
      },
    ];

    controlPrimaryRedirector.start();

    // 5 consecutive probe failures -> must coalesce in 60s window
    for (let i = 0; i < 5; i += 1) {
      await controlPrimaryRedirector.triggerUrgentRedirect('retry_loop');
    }
    expect(clientDiagRing.getStats().count).toBe(1);
    expect(clientDiagRing.getStats().suppressed).toBe(4);
    const skipReport = clientDiagRing.formatTextReport({ client: 'ipad' });
    expect(skipReport).toContain('CLI_WS/4/PRIMARY_REDIRECT_SKIP');
    expect(skipReport).toContain('suppressed=4');

    // Now return HTTP 401 on eventless Topic 13 structural push -> opens pairGuidePrefill without reconnectNow
    statusToReturn = 401;
    const reconnectSpy = vi.spyOn(rpcClient, 'reconnectNow');
    mockRpcTransport(async () => ({ ok: true, result: {} }));
    pushRouter.start();
    rpcClient.dispatchPush({
      topic: TOPICS.TOPIC_DEV,
      payload: { role: 'FOLLOWER_SYNCED', primary: 'dev_mac', cluster_epoch: 5 },
    });

    await waitFor(() => {
      expect(routerStore.pairGuideOpen).toBe(true);
      expect(routerStore.pairGuidePrefill?.host).toBe('192.168.1.20');
      expect(routerStore.pairGuidePrefill?.port).toBe(41689);
    });
    expect(reconnectSpy).not.toHaveBeenCalled();
  });

  it('T4: error precedence formats primary unreachable & DM_ERRNO_BASE codes in pure Chinese, ChatPane .bf-err shows inline recovery actions while ComposerBar stays pure-icon, and BotDynamicTab renders 3-state card (0 休眠中)', async () => {
    installIpadHost();

    // 1. Cross-device phrase precedence beats generic -209007 / DM_FAILD
    const priErr = new RpcError('chat.msg.send', {
      code: BF_ERRORS.BF_CLUSTER_E_DEVICE_OFFLINE,
      name: 'BF_CLUSTER_E_DEVICE_OFFLINE',
      message: 'primary unreachable',
    });
    expect(isPrimaryUnreachableError(priErr)).toBe(true);
    expect(formatRpcError(priErr)).toBe('无法连通集群主设备（当前连接在从机），消息草稿已保留');
    expect(
      formatRpcError(
        new RpcError('chat.msg.send', {
          code: -100000,
          name: 'DM_FAILD',
          message: 'forward chat.msg.send to primary failed',
        }),
      ),
    ).toBe('无法连通集群主设备（当前连接在从机），消息草稿已保留');
    expect(
      formatRpcError(new RpcError('chat.msg.send', { code: -100003, name: 'DM_NOT_FOUND', message: 'not found' })),
    ).toContain('不存在');
    expect(
      formatRpcError(new RpcError('chat.msg.send', { code: -100017, name: 'DM_UNSUPPORTED', message: 'unsupported' })),
    ).toContain('不支持');
    expect(
      isDmBusyError(new RpcError('chat.msg.send', { code: -100005, name: 'DM_BUSY', message: 'busy' })),
    ).toBe(true);
    expect(
      formatRpcError(new RpcError('chat.msg.send', { code: -100006, name: 'DM_IO', message: 'io' })),
    ).toBe('与主设备通信中断，正在尝试恢复连接');
    // Wide printable ASCII guard with quotes/commas/equals
    expect(formatRpcError(new Error("forward 'chat.msg.send' failed, rc=-100006"), '发送失败')).toBe('发送失败');

    // 2. Real dispatchChatComposerSend path (bot-perspective.ts:404) formats primary unreachable & flags primaryUnreachable
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.send') {
        return {
          ok: false,
          error: { code: BF_ERRORS.BF_CLUSTER_E_DEVICE_OFFLINE, name: 'BF_CLUSTER_E_DEVICE_OFFLINE', message: 'primary unreachable' },
        };
      }
      return { ok: true, result: {} };
    });

    const bot = {
      id: 13,
      projId: 1,
      name: 'Dao',
      vendor: 'agy' as const,
      model: 'gemini-2.5-pro',
      reasoningTier: 'high',
      permMode: 'default',
      dmConvId: 34,
      execDeviceId: '',
    };
    workspaceStore.projects = [{ id: 1, name: 'BotFlow', workspacePath: '/w' } as never];
    workspaceStore.bots = [bot as never];
    chatStore.conversations = [
      { id: 34, projId: 1, title: 'Dao DM', isGroup: false, dissolved: false, memberBotIds: [13] },
    ];
    routerStore.projId = 1;
    routerStore.selectedBotId = 13;
    routerStore.convId = 34;

    const sendRes = await dispatchChatComposerSend({
      projId: 1,
      conv: chatStore.conversations[0]!,
      primaryBot: bot as never,
      payload: { convId: 34, text: 'hello', vendor: 'agy', model: 'gemini-2.5-pro', tier: 'high', approvalMode: 'default' },
    });
    expect(sendRes.ok).toBe(false);
    expect(sendRes.primaryUnreachable).toBe(true);
    expect(sendRes.error).toBe('无法连通集群主设备（当前连接在从机），消息草稿已保留');

    // 3. Render ChatPane, trigger send failure -> verify .bf-err inline buttons & pure-icon ComposerBar untouched
    draftsStore.setText(34, 'hello');
    const chatView = render(ChatPane, { projId: 1, convId: 34 });
    const sendBtn = screen.getByTestId('composer-send-btn');
    // Pure icon redline: 0 text inside send button
    expect(sendBtn.textContent?.trim() ?? '').toBe('');
    await fireEvent.click(sendBtn);
    await waitFor(() => {
      expect(screen.getByText('无法连通集群主设备（当前连接在从机），消息草稿已保留')).toBeTruthy();
      expect(screen.getByTestId('composer-switch-primary-btn')).toBeTruthy();
      expect(screen.getByTestId('composer-open-primary-settings-btn')).toBeTruthy();
    });
    await fireEvent.click(screen.getByTestId('composer-open-primary-settings-btn'));
    expect(routerStore.settingsOpen).toBe(true);
    expect(normalizeSettingsTab(routerStore.settingsTab)).toBe('storage');
    chatView.unmount();

    // 4. BotDynamicTab 3-state computer card (0 '休眠中') & empty execDeviceId resolves isPrimary (not follower isLocal)
    clusterStore.status = {
      ...clusterStore.status,
      role: 'FOLLOWER_SYNCED',
      primaryDeviceId: 'dev_mac',
      localDeviceId: 'dev_win',
      primaryDeviceName: 'primary-mac-01',
    };
    clusterStore.nodes = [
      {
        deviceId: 'dev_win',
        name: 'desktop-win-01',
        osLabel: 'Windows',
        deviceFormFactor: 'desktop',
        roleTier: ROLE_TIER.WORKSTATION,
        online: true,
        rttMs: 2,
        isLocal: true,
        isPrimary: false,
        remoteControlAllowed: true,
        harnessCaps: {},
      },
      {
        deviceId: 'dev_mac',
        name: 'primary-mac-01',
        osLabel: 'macOS',
        deviceFormFactor: 'desktop',
        roleTier: ROLE_TIER.WORKSTATION,
        online: true,
        rttMs: 5,
        isLocal: false,
        isPrimary: true,
        remoteControlAllowed: true,
        harnessCaps: {},
      },
    ];
    presenceStore.byBot = {};
    const dynView = render(BotDynamicTab, { projId: 1, bot: bot as never });
    expect(screen.getByTestId('bot-computer-status').textContent).toContain('在线待命 · primary-mac-01');
    expect(screen.getByTestId('bot-computer-status').textContent).not.toContain('休眠中');

    // Offline primary when idle -> 已离线
    clusterStore.nodes = [
      clusterStore.nodes[0]!,
      { ...clusterStore.nodes[1]!, online: false },
    ];
    await waitFor(() => {
      expect(screen.getByTestId('bot-computer-status').textContent).toContain('已离线 · primary-mac-01');
    });

    // Busy overrides offline -> 运行中
    presenceStore.byBot = { 13: { botId: 13, state: 'STREAMING', convId: 34, updatedAt: Date.now() } as never };
    await waitFor(() => {
      expect(screen.getByTestId('bot-computer-status').textContent).toContain('运行中 · primary-mac-01');
    });
    dynView.unmount();

    // 5. TitleBar shows '{localNodeName} · 从机' pill when follower-attached & opens pair guide on click
    const tbView = render(TitleBar, { connState: 'connected' });
    const pill = screen.getByTestId('titlebar-primary-pill');
    expect(pill.textContent?.trim()).toBe('desktop-win-01 · 从机');
    expect(screen.getByTestId('titlebar-status-dot').classList.contains('is-follower')).toBe(true);
    await fireEvent.click(pill);
    expect(routerStore.pairGuideOpen).toBe(true);
    tbView.unmount();
  });
});
