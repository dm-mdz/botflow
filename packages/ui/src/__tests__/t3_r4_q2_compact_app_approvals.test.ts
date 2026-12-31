/**
 * T3-R4-S1 (Boss S1226-164513 Option A · Q2):
 * Mounted full-compact-app tests for App.svelte in 390x844 phone portrait mode:
 * - CompactShell receives approvalsSlot (ApprovalsCenterPane) from App.svelte
 * - Cold notification tap selects approval 202 before todosStore hydrates
 * - Warm notification tap switches exact selection to approval 101 with 2 pending approvals
 * - Both distinct unsupported_on_host & permission_denied fallback notices render visibly
 *   across non-approvals tabs and inside ApprovalsCenterPane (zero duplicate banners)
 */
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import App from '../app/App.svelte';
import { approvalSelection } from '../app/approval_selection.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { connStore } from '../bindings/conn.svelte';
import { routerStore } from '../bindings/router.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { todosStore, type TodoItem } from '../bindings/todos.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { rpcClient } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';

interface HostHandles {
  botflow?: Record<string, unknown>;
  bfHost?: Record<string, unknown>;
}

function setHosts(botflow?: Record<string, unknown>, bfHost?: Record<string, unknown>): void {
  const win = window as unknown as HostHandles;
  if (botflow === undefined) delete win.botflow;
  else win.botflow = botflow;
  if (bfHost === undefined) delete win.bfHost;
  else win.bfHost = bfHost;
}

function setPhonePortraitViewport(): void {
  Object.defineProperty(window, 'innerWidth', { value: 390, configurable: true, writable: true });
  Object.defineProperty(window, 'innerHeight', { value: 844, configurable: true, writable: true });
}

function makeApprovalTodo(id: string, title: string, convId = 10): TodoItem {
  return {
    id,
    projId: 1,
    convId,
    botId: 11,
    createdAtMs: 1700000000000,
    kind: 'approval',
    title,
    detail: `Detail for ${id}`,
  };
}

describe('T3-R4-S1 Q2: Full Mounted App.svelte Phone Portrait (390x844) Approvals Routing & Fallbacks', () => {
  beforeEach(() => {
    cleanup();
    vi.restoreAllMocks();
    setPhonePortraitViewport();
    approvalSelection.reset();
    todosStore.items = [];
    tasksStore.decisions = [];
    tasksStore.schedules = [];
    connStore.status = 'connected';
    connStore.bannerMessage = null;
    routerStore.activePane = 'home';
    routerStore.projId = 1;
    routerStore.convId = 0;
    routerStore.notificationsOpen = false;
    routerStore.pairGuideOpen = false;
    clusterStore.status = {
      ...clusterStore.status,
      localDeviceId: 'mob-ios-1',
      primaryDeviceId: 'mac-primary-1',
    };
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'proj-1',
        name: 'T3R4Proj',
        description: '',
        workspacePath: '/tmp/t3r4',
        managerBotId: 11,
        archived: false,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      {
        id: 11,
        botUid: 'bot-11',
        projId: 1,
        groupId: null,
        name: 'ManagerBot',
        role: 'manager',
        vendor: 'codex',
        model: 'gpt-5',
        reasoningTier: 'medium',
        permMode: 'workspace_write',
        isManager: true,
        sortOrder: 0,
        hidden: false,
        pinned: false,
        handoffSummary: '',
        execDeviceId: 'mac-primary-1',
        bindEpoch: 1,
        extraDirs: [],
        dmConvId: 10,
      },
    ];
    vi.spyOn(rpcClient, 'call').mockResolvedValue({ ok: true });
    vi.spyOn(rpcClient, 'connectPush').mockImplementation(() => undefined);
    vi.spyOn(rpcClient, 'disconnectPush').mockImplementation(() => undefined);
    vi.spyOn(todosStore, 'refresh').mockResolvedValue();
    vi.spyOn(tasksStore, 'refresh').mockResolvedValue();
    vi.spyOn(tasksStore, 'refreshDecisions').mockResolvedValue();
  });

  afterEach(() => {
    cleanup();
    approvalSelection.reset();
    vi.restoreAllMocks();
    setHosts(undefined, undefined);
  });

  it('cold tap selects 202 before hydration completes, then warm tap switches exact selection to 101 in mounted full phone-portrait App', async () => {
    const hooks: { tap?: (payload: Record<string, unknown>) => void } = {};
    setHosts(
      {
        notifLocal: vi.fn().mockResolvedValue({ ok: true }),
        onNotificationTap: (cb: (p: Record<string, unknown>) => void) => {
          hooks.tap = cb;
          return () => {
            delete hooks.tap;
          };
        },
        systemNetworkType: vi.fn().mockResolvedValue({ ok: true, networkType: 'wifi' }),
        lifecycleState: vi.fn().mockResolvedValue({ ok: true, state: 'resumed' }),
      },
      {
        isControlOnly: true,
        apiBaseUrl: 'http://127.0.0.1:41689',
        wsUrl: 'ws://127.0.0.1:41689/ws',
        authToken: 'tok-compact-test',
      },
    );

    const view = render(App);
    const appRoot = view.container.querySelector('.bf-app');
    expect(appRoot?.getAttribute('data-shell-mode')).toBe('phone_portrait');
    expect(screen.getByTestId('phone-shell')).toBeTruthy();
    expect(screen.queryByTestId('approvals-center-pane')).toBeNull();

    // 1) COLD TAP while todosStore.items is still empty: CompactShell switches to approvals tab & renders ApprovalsCenterPane
    expect(todosStore.items).toHaveLength(0);
    hooks.tap?.({ approvalId: '202', route: '/approvals', routeHint: 'approvals:202' });

    await waitFor(() => {
      expect(screen.getByTestId('approvals-center-pane')).toBeTruthy();
      expect(screen.getByTestId('approvals-pending-empty')).toBeTruthy();
    });
    expect(routerStore.notificationsOpen).toBe(false);
    expect(approvalSelection.pendingApprovalId).toBe('202');

    // Hydrate 2 pending approvals (101 & 202) -> 202 MUST be selected & focused, 101 MUST NOT be selected
    todosStore.items = [
      makeApprovalTodo('101', 'Approval One Zero One', 10),
      makeApprovalTodo('202', 'Approval Two Zero Two', 10),
    ];

    await waitFor(() => {
      const card101 = screen.getByTestId('approvals-pending-item-101');
      const card202 = screen.getByTestId('approvals-pending-item-202');
      expect(card202.getAttribute('data-selected')).toBe('true');
      expect(card202.getAttribute('aria-current')).toBe('true');
      expect(card202.classList.contains('is-selected')).toBe(true);
      expect(document.activeElement).toBe(card202);
      expect(card101.getAttribute('data-selected')).toBe('false');
      expect(card101.getAttribute('aria-current')).toBeNull();
    });

    // 2) Navigate into fullscreen chat first to verify warm tap exits chat & switches directly to exact approval 101
    routerStore.convId = 10;
    routerStore.activePane = 'chat';
    await waitFor(() => {
      expect(screen.queryByTestId('approvals-center-pane')).toBeNull();
    });

    hooks.tap?.({ approvalId: '101', route: '/approvals', routeHint: 'approvals:101' });

    await waitFor(() => {
      expect(screen.getByTestId('approvals-center-pane')).toBeTruthy();
      const card101 = screen.getByTestId('approvals-pending-item-101');
      const card202 = screen.getByTestId('approvals-pending-item-202');
      expect(card101.getAttribute('data-selected')).toBe('true');
      expect(card101.getAttribute('aria-current')).toBe('true');
      expect(document.activeElement).toBe(card101);
      expect(card202.getAttribute('data-selected')).toBe('false');
      expect(card202.getAttribute('aria-current')).toBeNull();
    });
    expect(routerStore.notificationsOpen).toBe(false);

    view.unmount();
  });

  it('pre-mount cold launch selection opens CompactShell directly on approvals tab and selects 202 after hydration', async () => {
    setHosts(
      {
        notifLocal: vi.fn().mockResolvedValue({ ok: true }),
      },
      {
        isControlOnly: true,
        apiBaseUrl: 'http://127.0.0.1:41689',
        wsUrl: 'ws://127.0.0.1:41689/ws',
        authToken: 'tok-compact-cold',
      },
    );

    approvalSelection.setSelectedApprovalId('202');
    const view = render(App);

    await waitFor(() => {
      expect(screen.getByTestId('approvals-center-pane')).toBeTruthy();
    });
    expect(routerStore.notificationsOpen).toBe(false);

    todosStore.items = [
      makeApprovalTodo('101', 'First Approval'),
      makeApprovalTodo('202', 'Second Approval'),
    ];

    await waitFor(() => {
      expect(screen.getByTestId('approvals-pending-item-202').getAttribute('data-selected')).toBe('true');
      expect(screen.getByTestId('approvals-pending-item-101').getAttribute('data-selected')).toBe('false');
    });

    view.unmount();
  });

  it('renders BOTH distinct unsupported_on_host and permission_denied fallback notices visibly on non-approvals tabs and inside ApprovalsCenterPane', async () => {
    const notifMock = vi
      .fn()
      .mockResolvedValueOnce({ ok: false, errorCode: 'unsupported_on_host', error: 'host lacks notif' })
      .mockResolvedValueOnce({ ok: false, errorCode: 'permission_denied', error: 'os notif denied' });

    setHosts(
      {
        notifLocal: notifMock,
        systemNetworkType: vi.fn().mockResolvedValue({ ok: true, networkType: 'wifi' }),
        lifecycleState: vi.fn().mockResolvedValue({ ok: true, state: 'resumed' }),
      },
      {
        isControlOnly: true,
        apiBaseUrl: 'http://127.0.0.1:41689',
        wsUrl: 'ws://127.0.0.1:41689/ws',
        authToken: 'tok-compact-fb',
      },
    );

    todosStore.items = [
      makeApprovalTodo('101', 'Alpha Approval'),
      makeApprovalTodo('202', 'Beta Approval'),
    ];

    const view = render(App);
    expect(screen.getByTestId('phone-shell')).toBeTruthy();
    expect(screen.queryByTestId('approvals-center-pane')).toBeNull();

    // 1) unsupported_on_host while user is on master tab -> visible compact fallback banner appears immediately
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TODO,
      payload: {
        event: 'todo_created',
        todo: { id: '202', kind: 'approval', title: 'Beta Approval', proj_id: 1, conv_id: 10 },
      },
    });

    let unsupportedText = '';
    await waitFor(() => {
      const compactBanner = screen.getByTestId('compact-notif-fallback-banner');
      expect(compactBanner.getAttribute('data-fallback-reason')).toBe('unsupported_on_host');
      unsupportedText = compactBanner.textContent ?? '';
      expect(unsupportedText).toContain('不支持系统通知');
    });

    // Clicking Focus switches CompactShell to ApprovalsCenterPane, selects 202, and avoids duplicate banners
    await fireEvent.click(screen.getByTestId('compact-notif-fallback-open'));
    await waitFor(() => {
      expect(screen.getByTestId('approvals-center-pane')).toBeTruthy();
      expect(screen.getByTestId('approvals-pending-item-202').getAttribute('data-selected')).toBe('true');
      const paneBanner = screen.getByTestId('approvals-notif-fallback-banner');
      expect(paneBanner.getAttribute('data-fallback-reason')).toBe('unsupported_on_host');
      expect(screen.queryByTestId('compact-notif-fallback-banner')).toBeNull();
    });

    // 2) permission_denied while on approvals tab -> distinct visible banner updates inside ApprovalsCenterPane
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TODO,
      payload: {
        event: 'todo_created',
        todo: { id: '101', kind: 'approval', title: 'Alpha Approval', proj_id: 1, conv_id: 10 },
      },
    });

    let deniedText = '';
    await waitFor(() => {
      const paneBanner = screen.getByTestId('approvals-notif-fallback-banner');
      expect(paneBanner.getAttribute('data-fallback-reason')).toBe('permission_denied');
      deniedText = paneBanner.textContent ?? '';
      expect(deniedText).toContain('权限被拒');
    });
    expect(deniedText).not.toBe(unsupportedText);

    // Dismiss clears the banner cleanly
    await fireEvent.click(screen.getByTestId('approvals-notif-fallback-dismiss'));
    expect(screen.queryByTestId('approvals-notif-fallback-banner')).toBeNull();

    view.unmount();
  });
});
