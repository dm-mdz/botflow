import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { attachAppMobileBridges } from '../app/app_mobile_bridges';
import { approvalSelection } from '../app/approval_selection.svelte';
import { ControlOnlyPairModal } from '../components/modals';
import { ApprovalsCenterPane, MediaPreviewTab } from '../components/workbench';
import BotLibraryTab from '../components/workbench/workbench/BotLibraryTab.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { connStore } from '../bindings/conn.svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { routerStore } from '../bindings/router.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { rpcClient } from '../rpc/client';
import { hostBridge } from '../rpc/host_bridge';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { mockRpcTransport } from './test_harness';

class NoopWebSocket {
  readyState = 1;
  onopen: (() => void) | null = null;
  onclose: (() => void) | null = null;
  onerror: (() => void) | null = null;
  onmessage: (() => void) | null = null;
  send(): void {}
  close(): void {
    this.readyState = 3;
  }
}

function setHosts(botflow?: Record<string, unknown>, bfHost?: Record<string, unknown>): void {
  const win = window as unknown as {
    botflow?: Record<string, unknown>;
    bfHost?: Record<string, unknown>;
  };
  if (botflow === undefined) delete win.botflow;
  else win.botflow = botflow;
  if (bfHost === undefined) delete win.bfHost;
  else win.bfHost = bfHost;
}

describe('T3-R2-S2 F1: Real Production UI & Lifecycle Wiring for Mobile Native Bridges', () => {
  beforeEach(() => {
    cleanup();
    vi.restoreAllMocks();
    rpcClient.disconnectPush();
    mockRpcTransport(async () => ({ ok: true, result: { items: [] } }));
    vi.stubGlobal('WebSocket', NoopWebSocket);
    setHosts(undefined, undefined);
    connStore.status = 'connected';
    connStore.bannerMessage = null;
    remoteDeskStore.reset();
    approvalSelection.reset();
    todosStore.items = [];
    routerStore.activePane = 'home';
    routerStore.projId = 1;
    routerStore.convId = 0;
    routerStore.notificationsOpen = false;
    clusterStore.status = {
      ...clusterStore.status,
      localDeviceId: 'mob-ios-1',
      primaryDeviceId: 'mac-primary-1',
    };
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'proj-1',
        name: 'T3Proj',
        description: '',
        workspacePath: '/tmp/t3',
        managerBotId: 11,
        archived: false,
        stages: [],
        homeModulesOrder: [],
      },
    ];
  });

  afterEach(() => {
    cleanup();
    rpcClient.disconnectPush();
    mockRpcTransport(null);
    vi.unstubAllGlobals();
    vi.restoreAllMocks();
    setHosts(undefined, undefined);
  });

  it('qr.scan: ControlOnlyPairModal handles success, unsupported_on_host manual recovery, and permission_denied OS hint', async () => {
    const futureExp = Date.now() + 120_000;
    const qrPayload = JSON.stringify({
      host: '192.168.50.7',
      port: 41689,
      token: 'tok-qr-live-1',
      device_id: 'mac-primary-1',
      device_name: 'MacStudio',
      expires_at_ms: futureExp,
    });
    const qrScanMock = vi.fn().mockResolvedValueOnce({ ok: true, rawText: qrPayload, expiresAtMs: futureExp });
    setHosts({ qrScan: qrScanMock }, { isControlOnly: true });

    const onPaired = vi.fn();
    render(ControlOnlyPairModal, { open: true, onPaired });
    await fireEvent.click(screen.getByTestId('control-only-pair-btn'));
    await waitFor(() => {
      expect(qrScanMock).toHaveBeenCalledTimes(1);
      expect(onPaired).toHaveBeenCalledWith(
        expect.objectContaining({
          ok: true,
          authToken: 'tok-qr-live-1',
          apiBaseUrl: 'http://192.168.50.7:41689',
        }),
      );
    });

    // unsupported_on_host shows visible recovery notice & focuses manual host input
    qrScanMock.mockResolvedValueOnce({ ok: false, errorCode: 'unsupported_on_host', error: 'no camera in sim' });
    await fireEvent.click(screen.getByTestId('control-only-pair-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('control-only-qr-unsupported-notice')).toBeTruthy();
    });
    expect(document.activeElement).toBe(screen.getByTestId('control-only-host-input'));

    // permission_denied shows distinct OS settings hint (never conflated with unsupported_on_host)
    qrScanMock.mockResolvedValueOnce({ ok: false, errorCode: 'permission_denied', error: 'camera_denied' });
    await fireEvent.click(screen.getByTestId('control-only-pair-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('control-only-qr-permission-hint')).toBeTruthy();
    });
    expect(screen.queryByTestId('control-only-qr-unsupported-notice')).toBeNull();
  });

  it('system.share (file): MediaPreviewTab and BotLibraryTab invoke native share with copy/save fallback on unsupported_on_host', async () => {
    const shareMock = vi
      .fn()
      .mockResolvedValueOnce({ ok: true })
      .mockResolvedValueOnce({ ok: false, errorCode: 'unsupported_on_host', error: 'unsupported' })
      .mockResolvedValueOnce({ ok: false, errorCode: 'permission_denied', error: 'denied' });
    setHosts({ mobileSixBridges: { shareSystem: shareMock } });

    render(MediaPreviewTab, {
      projId: 1,
      file: {
        path: '/tmp/t3/report.pdf',
        name: 'report.pdf',
        kind: 'pdf',
        url: 'http://127.0.0.1:41689/file/preview/tok-1',
      },
    });

    // 1) Success
    await fireEvent.click(screen.getByTestId('media-preview-share-btn'));
    await waitFor(() => {
      expect(shareMock).toHaveBeenCalledWith(
        expect.objectContaining({ kind: 'file', title: 'report.pdf', filePath: '/tmp/t3/report.pdf' }),
      );
      expect(screen.getByTestId('media-preview-share-notice').textContent).toContain('分享');
    });

    // 2) unsupported_on_host -> visible copy/save fallback notice
    await fireEvent.click(screen.getByTestId('media-preview-share-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('media-preview-share-notice').textContent).toContain('不支持系统分享');
    });

    // 3) permission_denied -> OS settings notice
    await fireEvent.click(screen.getByTestId('media-preview-share-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('media-preview-share-notice').textContent).toContain('权限');
    });

    // BotLibraryTab file share button also wired
    cleanup();
    const libShareMock = vi.fn().mockResolvedValueOnce({ ok: true });
    setHosts({ systemShare: libShareMock });
    vi.spyOn(rpcClient, 'call').mockResolvedValue({
      ok: true,
      items: [
        {
          id: 91,
          proj_id: 1,
          bot_id: 11,
          file_path: '/tmp/t3/spec.md',
          mime_type: 'text/markdown',
          size_bytes: 120,
          created_ms: 1700000000000,
        },
      ],
    });
    render(BotLibraryTab, { projId: 1 });
    await waitFor(() => {
      expect(screen.getByTestId('bot-library-share-btn')).toBeTruthy();
    });
    await fireEvent.click(screen.getByTestId('bot-library-share-btn'));
    await waitFor(() => {
      expect(libShareMock).toHaveBeenCalledWith(
        expect.objectContaining({ kind: 'file', title: 'spec.md' }),
      );
      expect(screen.getByTestId('bot-library-share-notice')).toBeTruthy();
    });
  });

  it('notif.local + onNotificationTap: sends OS notification on mobile approval, navigates on tap, and reports unsupported/denied fallback', async () => {
    const hooks: { tap?: (payload: Record<string, unknown>) => void } = {};
    const notifMock = vi
      .fn()
      .mockResolvedValueOnce({ ok: true })
      .mockResolvedValueOnce({ ok: false, errorCode: 'unsupported_on_host' })
      .mockResolvedValueOnce({ ok: false, errorCode: 'permission_denied' });

    setHosts(
      {
        notifLocal: notifMock,
        onNotificationTap: (cb: (p: Record<string, unknown>) => void) => {
          hooks.tap = cb;
          return () => {
            delete hooks.tap;
          };
        },
      },
      { isControlOnly: true },
    );

    const fallbacks: Array<{ reason: string; id: string }> = [];
    const unsub = attachAppMobileBridges({
      onNotifFallback: (reason, id) => fallbacks.push({ reason, id }),
    });

    // 1) Successful native notification dispatch on TOPIC_TODO approval
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TODO,
      payload: {
        event: 'todo_created',
        todo: { id: 'td_notif_1', kind: 'approval', title: 'Approve deploy', proj_id: 1, conv_id: 42 },
      },
    });
    await waitFor(() => {
      expect(notifMock).toHaveBeenCalledWith(
        expect.objectContaining({
          id: 'td_notif_1',
          approvalId: 'td_notif_1',
          todoId: 'td_notif_1',
          title: 'Approve deploy',
          route: '/approvals',
          routeHint: 'approvals:td_notif_1',
        }),
      );
    });

    // 2) Tapping native notification deep-links directly to approval conversation & opens bell drawer
    todosStore.items = [
      { id: 'td_notif_1', projId: 1, convId: 42, botId: 11, createdAtMs: 1000, kind: 'approval', title: 'Approve deploy', detail: 'deploy build' },
    ];
    hooks.tap?.({ routeHint: 'approvals:td_notif_1' });
    expect(routerStore.projId).toBe(1);
    expect(routerStore.convId).toBe(42);
    expect(routerStore.activePane).toBe('chat');
    expect(routerStore.notificationsOpen).toBe(true);

    // 3) unsupported_on_host & permission_denied report distinct in-app fallback
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TODO,
      payload: { todo: { id: 'td_notif_2', kind: 'approval', title: 'Fallback 1' } },
    });
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TODO,
      payload: { todo: { id: 'td_notif_3', kind: 'approval', title: 'Fallback 2' } },
    });
    await waitFor(() => {
      expect(fallbacks).toEqual([
        { reason: 'unsupported_on_host', id: 'td_notif_2' },
        { reason: 'permission_denied', id: 'td_notif_3' },
      ]);
    });

    unsub();
  });

  it('system.networkType + onNetworkTypeChange: surfaces offline on none and triggers reconnect probe on online recovery', async () => {
    const hooks: { net?: (t: string) => void } = {};
    const netQueryMock = vi.fn().mockResolvedValue({ ok: true, networkType: 'none' });
    const connReconnectSpy = vi.spyOn(connStore, 'reconnectNow').mockImplementation(() => undefined);
    const rpcReconnectSpy = vi.spyOn(rpcClient, 'reconnectNow').mockImplementation(() => undefined);

    setHosts({
      systemNetworkType: netQueryMock,
      onNetworkTypeChange: (cb: (t: string) => void) => {
        hooks.net = cb;
        return () => {
          delete hooks.net;
        };
      },
    });

    const unsub = attachAppMobileBridges();
    await waitFor(() => {
      expect(netQueryMock).toHaveBeenCalledTimes(1);
      expect(connStore.status).toBe('offline');
    });

    // Network recovers to wifi -> triggers reconnect probe
    hooks.net?.('wifi');
    expect(connReconnectSpy).toHaveBeenCalledTimes(1);
    expect(rpcReconnectSpy).toHaveBeenCalledTimes(1);

    // Dropping back to none surfaces offline cleanly
    connStore.status = 'connected';
    hooks.net?.('none');
    expect(connStore.status).toBe('offline');
    expect(connStore.bannerMessage).toContain('断开');

    unsub();
  });

  it('lifecycle.state + onLifecycleStateChange: inactive RETAINS active remote desk session while paused triggers immediate <100ms emergencyKill', async () => {
    const hooks: { life?: (state: string) => void } = {};
    const sendReleaseAllSpy = vi.fn().mockResolvedValue({ ok: true });
    const nativeCloseSpy = vi.fn().mockResolvedValue({ ok: true });
    vi.spyOn(hostBridge, 'nativeRemoteDesk', 'get').mockReturnValue({
      openSession: vi.fn().mockResolvedValue({ ok: true }),
      updateBounds: vi.fn().mockResolvedValue(undefined),
      setInputMode: vi.fn().mockResolvedValue({ ok: true }),
      setAudio: vi.fn().mockResolvedValue({ ok: true }),
      sendReleaseAll: sendReleaseAllSpy,
      closeSession: nativeCloseSpy,
      onMetrics: () => () => {},
      onFatalError: () => () => {},
    });

    remoteDeskStore.state = {
      ...remoteDeskStore.state,
      targetDeviceId: 'mac-primary-1',
      afarSessionId: 'afar-sess-live',
      inputMode: 'human_exclusive',
    };
    const closeStandaloneSpy = vi.spyOn(remoteDeskStore, 'closeStandaloneAfar').mockResolvedValue();
    const hiddenChanges: boolean[] = [];

    setHosts({
      lifecycleState: vi.fn().mockResolvedValue({ ok: true, state: 'resumed' }),
      onLifecycleStateChange: (cb: (s: string) => void) => {
        hooks.life = cb;
        return () => {
          delete hooks.life;
        };
      },
    });

    const unsub = attachAppMobileBridges({
      onWindowHiddenChange: (h) => hiddenChanges.push(h),
    });

    // 1) inactive MUST RETAIN active remote desk session (0 kill!)
    hooks.life?.('inactive');
    expect(nativeCloseSpy).not.toHaveBeenCalled();
    expect(closeStandaloneSpy).not.toHaveBeenCalled();
    expect(remoteDeskStore.state.afarSessionId).toBe('afar-sess-live');

    // 2) paused MUST immediately trigger <100ms emergencyKill
    const t0 = performance.now();
    hooks.life?.('paused');
    const elapsedMs = performance.now() - t0;
    expect(elapsedMs).toBeLessThan(100);
    expect(sendReleaseAllSpy).toHaveBeenCalledTimes(1);
    expect(nativeCloseSpy).toHaveBeenCalledWith('paused_emergency_kill');
    expect(closeStandaloneSpy).toHaveBeenCalledWith('mob-ios-1', 'paused_emergency_kill');
    expect(hiddenChanges.at(-1)).toBe(true);

    // 3) resumed restores visibility
    hooks.life?.('resumed');
    expect(hiddenChanges.at(-1)).toBe(false);

    unsub();
  });

  it('Q2 P1 WARM & COLD 2-item approval selection (approval-101 vs approval-202) + visible unsupported_on_host & permission_denied fallback banner', async () => {
    const hooks: { tap?: (payload: Record<string, unknown>) => void } = {};
    const notifMock = vi
      .fn()
      .mockResolvedValueOnce({ ok: false, errorCode: 'unsupported_on_host', error: 'no native notif' })
      .mockResolvedValueOnce({ ok: false, errorCode: 'permission_denied', error: 'notif denied' });

    setHosts(
      {
        notifLocal: notifMock,
        onNotificationTap: (cb: (p: Record<string, unknown>) => void) => {
          hooks.tap = cb;
          return () => {
            delete hooks.tap;
          };
        },
      },
      { isControlOnly: true },
    );

    const unsub = attachAppMobileBridges();

    // 1) COLD launch tap BEFORE todosStore hydrates & BEFORE ApprovalsCenterPane mounts
    hooks.tap?.({ approvalId: 'approval-202', routeHint: 'approvals:approval-202' });
    expect(approvalSelection.pendingApprovalId).toBe('approval-202');

    // Mount ApprovalsCenterPane while todos are still empty, then hydrate 2 pending approvals
    const view = render(ApprovalsCenterPane, { projId: 1 });
    todosStore.items = [
      {
        id: 'approval-101',
        projId: 1,
        convId: 10,
        botId: 11,
        createdAtMs: 1000,
        kind: 'approval',
        title: 'First pending approval',
        detail: 'first',
      },
      {
        id: 'approval-202',
        projId: 1,
        convId: 10,
        botId: 11,
        createdAtMs: 1001,
        kind: 'approval',
        title: 'Second pending approval',
        detail: 'second',
      },
    ];

    await waitFor(() => {
      const card101 = screen.getByTestId('approvals-pending-item-approval-101');
      const card202 = screen.getByTestId('approvals-pending-item-approval-202');
      expect(card101.getAttribute('data-selected')).toBe('false');
      expect(card202.getAttribute('data-selected')).toBe('true');
      expect(card202.getAttribute('aria-current')).toBe('true');
      expect(document.activeElement).toBe(card202);
    });

    // 2) WARM tap with { approvalId: 'approval-101', route: '/approvals' } switches exact selection & navigates to tasks
    hooks.tap?.({ approvalId: 'approval-101', route: '/approvals' });
    expect(routerStore.activePane).toBe('tasks');
    await waitFor(() => {
      const card101 = screen.getByTestId('approvals-pending-item-approval-101');
      const card202 = screen.getByTestId('approvals-pending-item-approval-202');
      expect(card101.getAttribute('data-selected')).toBe('true');
      expect(card101.getAttribute('aria-current')).toBe('true');
      expect(card202.getAttribute('data-selected')).toBe('false');
      expect(document.activeElement).toBe(card101);
    });

    // Warm tap back to approval-202 with { approvalId: 'approval-202', route: '/approvals' }
    hooks.tap?.({ approvalId: 'approval-202', route: '/approvals' });
    await waitFor(() => {
      expect(screen.getByTestId('approvals-pending-item-approval-202').getAttribute('data-selected')).toBe('true');
      expect(screen.getByTestId('approvals-pending-item-approval-101').getAttribute('data-selected')).toBe('false');
    });

    // 3) unsupported_on_host & permission_denied render distinct visible in-app fallback banners
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TODO,
      payload: {
        event: 'todo_created',
        todo: { id: 'approval-202', kind: 'approval', title: 'Second pending approval', proj_id: 1, conv_id: 10 },
      },
    });
    await waitFor(() => {
      const banner = screen.getByTestId('approvals-notif-fallback-banner');
      expect(banner.getAttribute('data-fallback-reason')).toBe('unsupported_on_host');
      expect(banner.textContent).toContain('不支持系统通知');
    });
    await fireEvent.click(screen.getByTestId('approvals-notif-fallback-focus'));
    await waitFor(() => {
      expect(screen.getByTestId('approvals-pending-item-approval-202').getAttribute('data-selected')).toBe('true');
    });

    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TODO,
      payload: {
        event: 'todo_created',
        todo: { id: 'approval-101', kind: 'approval', title: 'First pending approval', proj_id: 1, conv_id: 10 },
      },
    });
    await waitFor(() => {
      const banner = screen.getByTestId('approvals-notif-fallback-banner');
      expect(banner.getAttribute('data-fallback-reason')).toBe('permission_denied');
      expect(banner.textContent).toContain('权限被拒');
    });
    await fireEvent.click(screen.getByTestId('approvals-notif-fallback-dismiss'));
    expect(screen.queryByTestId('approvals-notif-fallback-banner')).toBeNull();

    view.unmount();
    unsub();
  });
});
