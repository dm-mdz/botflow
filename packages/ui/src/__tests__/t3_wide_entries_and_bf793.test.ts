import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import {
  buildViewportDomSnapshot,
  computeWidePaneLayoutForSnapshot,
  readDomViewportDimensions,
  subscribeViewportDomAdapter,
  type ViewportDomSnapshot,
} from '../app/viewport_dom_adapter';
import { CrossDeviceToast, PrimaryUnreachableBanner } from '../components/common';
import { AppVersionUpdateCard, BotModelSubTab } from '../components/settings';
import SecuritySettingsPane from '../components/settings/settings/SecuritySettingsPane.svelte';
import {
  ApprovalsCenterPane,
  FilesPane,
} from '../components/workbench';
import VaultSettingsPane from '../components/settings/settings/VaultSettingsPane.svelte';
import BotLibraryTab from '../components/workbench/workbench/BotLibraryTab.svelte';
import NotificationDrawer from '../shells/wide/sidebar/NotificationDrawer.svelte';
import { catalogStore } from '../bindings/catalog.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { connStore } from '../bindings/conn.svelte';
import { controlPrimaryRedirector } from '../bindings/control_primary_redirector.svelte';
import { filesStore } from '../bindings/files.svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { routerStore } from '../bindings/router.svelte';
import { secondClock } from '../bindings/second_clock.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { rpcClient } from '../rpc/client';
import { hostBridge } from '../rpc/host_bridge';

function setBfHost(patch: Record<string, unknown> | undefined): void {
  const win = window as unknown as { bfHost?: Record<string, unknown> };
  if (patch === undefined) delete win.bfHost;
  else win.bfHost = patch;
}

function setVisualViewport(height: number): EventTarget {
  const vv = new EventTarget() as EventTarget & { height: number; width: number };
  vv.height = height;
  vv.width = window.innerWidth;
  Object.defineProperty(window, 'visualViewport', {
    configurable: true,
    value: vv,
  });
  return vv;
}

function triggerTouchPtr(el: HTMLElement): void {
  Object.defineProperty(el, 'scrollTop', { configurable: true, value: 0, writable: true });
  const mkTouch = (y: number) => ({ clientX: 40, clientY: y });
  const startEv = new Event('touchstart', { bubbles: true });
  Object.defineProperty(startEv, 'touches', { value: [mkTouch(20)] });
  el.dispatchEvent(startEv);

  const moveEv = new Event('touchmove', { bubbles: true, cancelable: true });
  Object.defineProperty(moveEv, 'touches', { value: [mkTouch(200)] });
  el.dispatchEvent(moveEv);

  const endEv = new Event('touchend', { bubbles: true });
  Object.defineProperty(endEv, 'touches', { value: [] });
  el.dispatchEvent(endEv);
}

describe('T3-S2: BF-793 Viewport Adapter, DEF-18/19 (Rows 04/49/51/52) & ACT-15/16/18/19/23', () => {
  const origInnerWidth = window.innerWidth;
  const origInnerHeight = window.innerHeight;
  const origVisualViewport = window.visualViewport;

  beforeEach(() => {
    cleanup();
    vi.restoreAllMocks();
    setBfHost(undefined);
    delete document.documentElement.dataset.bfNativeKbOwner;
    document.documentElement.style.removeProperty('--bf-kb-inset');
    document.documentElement.style.removeProperty('--bf-kb-height');
    Object.defineProperty(window, 'innerWidth', { configurable: true, value: 1180 });
    Object.defineProperty(window, 'innerHeight', { configurable: true, value: 820 });
    setVisualViewport(820);

    connStore.status = 'connected';
    connStore.coreState = 'running';
    connStore.reconnectCount = 0;
    controlPrimaryRedirector.reset();
    remoteDeskStore.reset();
    todosStore.items = [];
    tasksStore.decisions = [];
    tasksStore.schedules = [];
    filesStore.items = [];
    routerStore.activePane = 'chat';
    routerStore.projId = 1;
    routerStore.pairGuideOpen = false;
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'proj-1',
        name: 'DemoProj',
        description: '',
        workspacePath: '/tmp/demo',
        managerBotId: 11,
        archived: false,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      {
        id: 11,
        projId: 1,
        groupId: null,
        name: 'AlphaBot',
        role: 'worker',
        vendor: 'agy',
        model: 'gemini-3-pro',
        reasoningTier: 'medium',
        permMode: 'ask',
        isManager: true,
        sortOrder: 0,
        hidden: false,
        pinned: false,
        handoffSummary: '',
        execDeviceId: 'dev-mac-1',
        bindEpoch: 1,
        extraDirs: [],
      },
    ];
    clusterStore.status = {
      ...clusterStore.status,
      primaryDeviceId: 'dev-mac-1',
      primaryDeviceName: 'MacStudio',
      localDeviceId: 'dev-mac-1',
    };
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
    setBfHost(undefined);
    delete document.documentElement.dataset.bfNativeKbOwner;
    document.documentElement.style.removeProperty('--bf-kb-inset');
    document.documentElement.style.removeProperty('--bf-kb-height');
    Object.defineProperty(window, 'innerWidth', { configurable: true, value: origInnerWidth });
    Object.defineProperty(window, 'innerHeight', { configurable: true, value: origInnerHeight });
    Object.defineProperty(window, 'visualViewport', {
      configurable: true,
      value: origVisualViewport,
    });
  });

  it('BF-793: viewport_dom_adapter treats native bfNativeKbOwner=1 as sole keyboard source even at 0px and drives pure L2 viewmodels', () => {
    // Stale WebKit visualViewport shrunk to 480px while native shell owns inset and sets 0px
    setVisualViewport(480);
    document.documentElement.dataset.bfNativeKbOwner = '1';
    document.documentElement.style.setProperty('--bf-kb-inset', '0px');

    const dimsAtZero = readDomViewportDimensions();
    expect(dimsAtZero.nativeKbOwned).toBe(true);
    expect(dimsAtZero.keyboardInsetPx).toBe(0);
    expect(dimsAtZero.visualHeight).toBe(820);

    const emitted: ViewportDomSnapshot[] = [];
    const unsub = subscribeViewportDomAdapter({
      isControlOnly: true,
      onChange: (snap) => emitted.push(snap),
    });

    // Dictation initial WillChangeFrame (260px) -> secondary DidChangeFrame jump (338px) -> dismiss (0px)
    window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { insetPx: 260 } }));
    expect(emitted.at(-1)?.keyboardInsetPx).toBe(260);
    expect(emitted.at(-1)?.visualHeight).toBe(560);
    expect(emitted.at(-1)?.shellMode).toBe('three_pane');

    window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { insetPx: 338 } }));
    expect(emitted.at(-1)?.keyboardInsetPx).toBe(338);
    expect(emitted.at(-1)?.visualHeight).toBe(482);

    // Native dismisses to 0px while visualViewport stays stale at 480px -> MUST stay 0px!
    window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { insetPx: 0 } }));
    expect(emitted.at(-1)?.keyboardInsetPx).toBe(0);
    expect(emitted.at(-1)?.visualHeight).toBe(820);

    // Portrait rotation via bf-viewport-metrics routes control-only to phone_portrait & resets safe areas
    window.dispatchEvent(
      new CustomEvent('bf-viewport-metrics', {
        detail: {
          width: 780,
          height: 1180,
          orientation: 'portrait',
          safeAreaTop: 24,
          safeAreaBottom: 0,
        },
      }),
    );
    const portraitSnap = emitted.at(-1)!;
    expect(portraitSnap.shellMode).toBe('phone_portrait');
    expect(portraitSnap.safeAreaTop).toBe(24);
    expect(portraitSnap.safeAreaBottom).toBe(0);
    expect(portraitSnap.hasSafeAreaPatch).toBe(true);

    // Pure wide_layout_vm pane collapse check (<820 collapses workbench)
    const widePanes = computeWidePaneLayoutForSnapshot(portraitSnap, {
      sidebarOpen: true,
      workbenchOpen: true,
    });
    expect(widePanes).toEqual({ sidebarOpen: true, workbenchOpen: false });

    const countBeforeUnsub = emitted.length;
    unsub();
    window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { insetPx: 300 } }));
    expect(emitted.length).toBe(countBeforeUnsub);

    // Non-native host falls back to visualViewport delta
    delete document.documentElement.dataset.bfNativeKbOwner;
    const webSnap = buildViewportDomSnapshot({ isControlOnly: false });
    expect(webSnap.nativeKbOwned).toBe(false);
    expect(webSnap.keyboardInsetPx).toBe(340);
    expect(webSnap.shellMode).toBe('three_pane');
  });

  it('DEF-18 Row 04 & Row 49: NotificationDrawer opens Approvals Center CTA and AppVersionUpdateCard runs inline update check', async () => {
    const onOpenApprovals = vi.fn();
    const onClose = vi.fn();
    vi.spyOn(todosStore, 'refresh').mockResolvedValue();
    vi.spyOn(tasksStore, 'refreshDecisions').mockResolvedValue();

    render(NotificationDrawer, { open: true, onClose, onOpenApprovals });
    await fireEvent.click(screen.getByTestId('notification-go-approvals-btn'));
    expect(onOpenApprovals).toHaveBeenCalledTimes(1);
    expect(onClose).toHaveBeenCalledTimes(1);

    cleanup();
    const checkSpy = vi.spyOn(hostBridge, 'checkAppUpdate').mockResolvedValueOnce({
      ok: true,
      provider: 'github',
      tagName: 'v9.9.9',
      htmlUrl: 'https://github.com/dm-mdz/botflow/releases/tag/v9.9.9',
      notes: 'T3 release',
    });
    render(AppVersionUpdateCard);
    await fireEvent.click(screen.getByTestId('app-version-check-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('app-version-update-status').textContent).toContain('9.9.9');
    });
    expect(screen.getByTestId('app-version-download-btn')).toBeTruthy();

    // Unsupported host (null IPC response) shows honest error, never fake up-to-date
    checkSpy.mockResolvedValueOnce(null);
    await fireEvent.click(screen.getByTestId('app-version-check-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('app-version-retry-btn')).toBeTruthy();
    });
  });

  it('DEF-19 Row 51 & Row 52: PrimaryUnreachableBanner countdown + Inspect CTA, CrossDeviceToast, and unpaired recovery', async () => {
    // Unpaired control-only state shows clean unpaired recovery banner
    setBfHost({ isControlOnly: true, authToken: '' });
    const onOpenPairGuide = vi.fn();
    const view1 = render(PrimaryUnreachableBanner, { onOpenPairGuide });
    expect(screen.getByTestId('unpaired-recovery-banner')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('unpaired-recovery-pair-btn'));
    expect(onOpenPairGuide).toHaveBeenCalledTimes(1);
    view1.unmount();

    // Paired but unreachable shows countdown + Inspect Devices + Reconnect
    setBfHost({ isControlOnly: true, authToken: 'tok-live', apiBaseUrl: 'http://127.0.0.1:41689' });
    connStore.status = 'reconnecting';
    connStore.reconnectCount = 2;
    secondClock.nowMs = 1_700_000_005_000;
    const onInspectDevices = vi.fn();
    const reconnectSpy = vi.spyOn(connStore, 'reconnectNow').mockImplementation(() => undefined);

    render(PrimaryUnreachableBanner, { onInspectDevices });
    expect(screen.getByTestId('primary-unreachable-banner')).toBeTruthy();
    expect(screen.getByTestId('primary-banner-countdown').textContent).toContain('s');
    await fireEvent.click(screen.getByTestId('primary-banner-inspect-devices-btn'));
    expect(onInspectDevices).toHaveBeenCalledTimes(1);
    await fireEvent.click(screen.getByTestId('primary-banner-reconnect-btn'));
    expect(reconnectSpy).toHaveBeenCalledTimes(1);

    // CrossDeviceToast renders redirect notice and dismisses via clearNotice()
    controlPrimaryRedirector.redirectNotice = 'Switched to MacStudio primary';
    render(CrossDeviceToast);
    expect(screen.getByTestId('cross-device-toast-msg').textContent).toContain('MacStudio');
    await fireEvent.click(screen.getByTestId('cross-device-toast-dismiss'));
    expect(controlPrimaryRedirector.redirectNotice).toBeNull();
  });

  it('ACT-15 & Row 52 PTR: ApprovalsCenterPane renders 3 tabs, batch approves pending todos, handles decisions/schedules & PTR refresh', async () => {
    const answered: Array<{ id: string | number; action: string }> = [];
    vi.spyOn(todosStore, 'answer').mockImplementation(async (id, action) => {
      answered.push({ id, action });
      todosStore.items = todosStore.items.filter((t) => String(t.id) !== String(id));
    });
    const todosRef = vi.spyOn(todosStore, 'refresh').mockResolvedValue();
    const decRef = vi.spyOn(tasksStore, 'refreshDecisions').mockResolvedValue();
    const taskRef = vi.spyOn(tasksStore, 'refresh').mockResolvedValue();
    const ansDecSpy = vi.spyOn(tasksStore, 'answerDecision').mockResolvedValue();
    vi.spyOn(rpcClient, 'call').mockResolvedValue({ ok: true, items: [] });

    todosStore.items = [
      { id: 'td_1', projId: 1, convId: 10, botId: 11, createdAtMs: 1000, kind: 'approval', title: 'Run tests', detail: 'vitest' },
      { id: 'td_2', projId: 1, convId: 10, botId: 11, createdAtMs: 1001, kind: 'approval', title: 'Build UI', detail: 'vite build' },
    ];
    tasksStore.decisions = [
      {
        id: 501,
        projId: 1,
        convId: 10,
        decisionUid: 'dec-501',
        question: 'Ship Train 3?',
        options: ['Approve'],
        status: 'OPEN',
        structuredOptions: [{ id: 'yes', label: 'Approve', recommended: true }],
      },
    ];

    render(ApprovalsCenterPane, { projId: 1, enablePtr: true });
    expect(screen.getByTestId('approvals-tab-pending')).toBeTruthy();
    expect(screen.getByTestId('approvals-tab-decisions')).toBeTruthy();
    expect(screen.getByTestId('approvals-tab-schedules')).toBeTruthy();

    // Batch approve 2 pending approvals
    await fireEvent.click(screen.getByTestId('approvals-batch-approve-btn'));
    await waitFor(() => {
      expect(answered).toEqual([
        { id: 'td_1', action: 'allow_once' },
        { id: 'td_2', action: 'allow_once' },
      ]);
    });

    // PTR gesture triggers refreshAll
    triggerTouchPtr(screen.getByTestId('approvals-scroll-body'));
    await waitFor(() => {
      expect(todosRef).toHaveBeenCalled();
      expect(decRef).toHaveBeenCalled();
      expect(taskRef).toHaveBeenCalled();
    });

    // Switch to Decisions tab (6153-6155) & answer decision
    await fireEvent.click(screen.getByTestId('approvals-tab-decisions'));
    await fireEvent.click(screen.getByTestId('approvals-decision-opt-501-yes'));
    expect(ansDecSpy).toHaveBeenCalledWith('dec-501', 'yes', '');

    // Switch to Schedules tab (6156-6158)
    await fireEvent.click(screen.getByTestId('approvals-tab-schedules'));
    expect(screen.getByTestId('schedules-tab')).toBeTruthy();
  });

  it('ACT-16 & ACT-19: VaultSettingsPane + remoteDeskStore preserve 4620/4622 grant & 6412 mobile read-only guarantees while retired VaultDelegateTab & RemoteDeskPolicyCard stay absent', async () => {
    setBfHost({ isControlOnly: true, authToken: 'mob-tok', apiBaseUrl: 'http://127.0.0.1:41689' });
    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method, params) => {
      const rec = (params ?? {}) as Record<string, unknown>;
      rpcCalls.push({ method, params: rec });
      if (method === 'sec.vault.grant.list') {
        return {
          grants: [
            {
              grant_id: 'vg-1',
              bot_id: 11,
              bot_name: 'AlphaBot',
              ref_id: 'ref-gh',
              scope: 'https://github.com',
              usage_kind: 'vault_run',
              mode: 'always',
            },
          ],
        };
      }
      if (method === 'dev.remote_control.policy') {
        return { ok: true, allow_desktop_takeover: true };
      }
      return { ok: true, items: [], grants: [] };
    });

    // VaultSettingsPane omits delegate sub-tab (BF-876) & never calls 4615 sec.delegate.set on DM_ROLE_MOBILE
    const vsp = render(VaultSettingsPane);
    expect(screen.getByTestId('vault-lease-policy-banner')).toBeTruthy();
    expect(screen.queryByTestId('vsp-subtab-delegate')).toBeNull();
    expect(screen.queryByTestId('vault-delegate-config-block')).toBeNull();
    vsp.unmount();

    // 4620 sec.vault.grant.list & 4622 sec.vault.grant.revoke still wired through remoteDeskStore
    await remoteDeskStore.refreshMobileVaultGrants();
    expect(remoteDeskStore.mobileGrants.some((g) => g.grant_id === 'vg-1')).toBe(true);
    await remoteDeskStore.revokeMobileVaultGrant(remoteDeskStore.mobileGrants[0]!);
    expect(rpcCalls.some((c) => c.method === 'sec.vault.grant.revoke')).toBe(true);
    expect(rpcCalls.some((c) => c.method === 'sec.delegate.set')).toBe(false);

    cleanup();
    // ACT-19 & BF-876: SecuritySettingsPane omits RemoteDeskPolicyCard; remoteDeskStore 6412 stays get-only on mobile
    const secView = render(SecuritySettingsPane, { projId: 1 });
    expect(screen.queryByTestId('remote-desk-policy-readonly-badge')).toBeNull();
    expect(screen.queryByTestId('remote-desk-session-controls')).toBeNull();
    secView.unmount();

    const setInputSpy = vi.spyOn(remoteDeskStore, 'setInputPolicy').mockResolvedValue();
    const closeSpy = vi.spyOn(remoteDeskStore, 'closeStandaloneAfar').mockResolvedValue();
    await remoteDeskStore.refreshHostCapability('dev-mac-1');
    await remoteDeskStore.setInputPolicy('view_only');
    expect(setInputSpy).toHaveBeenCalledWith('view_only');
    await remoteDeskStore.closeStandaloneAfar('viewer-1');
    expect(closeSpy).toHaveBeenCalled();
    expect(rpcCalls.some((c) => c.method === 'dev.remote_control.policy' && c.params.action === 'set')).toBe(false);

    setBfHost(undefined);
  });

  it('ACT-18 & ACT-23: BotModelSubTab perm mode wiring (5900) and FilesPane/BotLibraryTab PTR refresh', async () => {
    const updateBotSpy = vi.spyOn(workspaceStore, 'updateBot').mockResolvedValue();
    catalogStore.liveModelsByVendor = {
      agy: [
        {
          id: 'gemini-3-pro',
          display_name: 'Gemini 3 Pro',
        },
      ],
    };
    vi.spyOn(rpcClient, 'call').mockResolvedValue({ ok: true, items: [] });

    render(BotModelSubTab, { projId: 1 });
    const permSelect = screen.getByTestId('bot-model-perm-11') as HTMLSelectElement;
    await fireEvent.change(permSelect, { target: { value: 'auto' } });
    await waitFor(() => {
      expect(updateBotSpy).toHaveBeenCalledWith(11, { permMode: 'auto' });
    });

    cleanup();
    // ACT-23 + Row 52: FilesPane PTR triggers tool.attachment.list refresh
    const listSpy = vi.spyOn(rpcClient, 'call').mockResolvedValue({ ok: true, items: [] });
    render(FilesPane, { projId: 1, enablePtr: true });
    const beforeFilesCalls = listSpy.mock.calls.length;
    triggerTouchPtr(screen.getByTestId('files-pane'));
    await waitFor(() => {
      expect(listSpy.mock.calls.length).toBeGreaterThan(beforeFilesCalls);
    });

    cleanup();
    const libCallsBefore = listSpy.mock.calls.length;
    render(BotLibraryTab, { projId: 1, bot: workspaceStore.bots[0] ?? null, enablePtr: true });
    triggerTouchPtr(screen.getByTestId('bot-library-tab'));
    await waitFor(() => {
      expect(listSpy.mock.calls.length).toBeGreaterThan(libCallsBefore);
    });
  });
});
