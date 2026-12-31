import { cleanup, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import App from '../app/App.svelte';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { overlayGate } from '../bindings/overlay_gate.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import BrowserTab from '../components/workbench/workbench/BrowserTab.svelte';
import { browserCdpSyncStore } from '../components/workbench/workbench/browser_cdp_sync.svelte';
import { mockRpcTransport } from './test_harness';

describe('BF-560: Auto-open right Workbench BrowserTab on TOPIC_TOOL_STATE browser_cdp_req Page.navigate', () => {
  beforeEach(() => {
    cleanup();
    browserCdpSyncStore.reset();
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'p1',
        name: 'Proj Alpha',
        description: '',
        workspacePath: '/repo/p1',
        archived: false,
        managerBotId: 10,
        stages: [],
        homeModulesOrder: [],
      },
      {
        id: 2,
        projUid: 'p2',
        name: 'Proj Beta',
        description: '',
        workspacePath: '/repo/p2',
        archived: false,
        managerBotId: 20,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [];
    routerStore.projId = 1;
    routerStore.activePane = 'chat';
    routerStore.workbenchOpen = false;
    routerStore.workbenchTab = 'dynamic';

    mockRpcTransport(async (req) => {
      if (req.method === 'tool.browser.acl.list') {
        return { ok: true, result: { rules: [] } };
      }
      return {
        ok: true,
        result: {
          items: [],
          projects: [
            { id: 1, proj_uid: 'p1', name: 'Proj Alpha', workspace_path: '/repo/p1' },
            { id: 2, proj_uid: 'p2', name: 'Proj Beta', workspace_path: '/repo/p2' },
          ],
          bots: [],
          rules: [],
          nodes: [],
        },
      };
    });
  });

  afterEach(() => {
    cleanup();
    browserCdpSyncStore.reset();
    vi.restoreAllMocks();
  });

  it('auto-opens right workbench to browser tab and syncs URL on matching-project Page.navigate, and also accepts proj_id <= 0', async () => {
    const view = render(App);
    await tick();

    expect(routerStore.workbenchOpen).toBe(false);
    expect(routerStore.workbenchTab).toBe('dynamic');

    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TOOL_STATE,
      payload: {
        kind: 'browser_cdp_req',
        req_id: 'cdp-req-1',
        proj_id: 1,
        method: 'Page.navigate',
        params: { url: 'https://docs.botflow.dev/w4' },
      },
    });

    await waitFor(() => {
      expect(routerStore.workbenchOpen).toBe(true);
      expect(routerStore.workbenchTab).toBe('browser');
      expect(screen.getByTestId('browser-tab')).toBeTruthy();
      expect((screen.getByTestId('browser-url-input') as HTMLInputElement).value).toBe(
        'https://docs.botflow.dev/w4',
      );
    });

    // When BrowserTab is already mounted, a new Page.navigate with proj_id=0 updates URL in-place
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TOOL_STATE,
      payload: {
        kind: 'browser_cdp_req',
        req_id: 'cdp-req-2',
        proj_id: 0,
        method: 'Page.navigate',
        params: { url: 'https://example.com/next' },
      },
    });

    await waitFor(() => {
      expect((screen.getByTestId('browser-url-input') as HTMLInputElement).value).toBe(
        'https://example.com/next',
      );
    });

    view.unmount();
  });

  it('ignores different-project Page.navigate, non-navigate CDP methods, and empty URLs without stealing focus', async () => {
    const view = render(App);
    await tick();

    // 1. Different project (proj_id=2 while active projId=1) -> must NOT open workbench
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TOOL_STATE,
      payload: {
        kind: 'browser_cdp_req',
        req_id: 'cdp-other-proj',
        proj_id: 2,
        method: 'Page.navigate',
        params: { url: 'https://other-project.example.com' },
      },
    });
    await tick();
    expect(routerStore.workbenchOpen).toBe(false);
    expect(routerStore.workbenchTab).toBe('dynamic');

    // 2. Non-navigate CDP method -> must NOT open workbench
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TOOL_STATE,
      payload: {
        kind: 'browser_cdp_req',
        req_id: 'cdp-eval-1',
        proj_id: 1,
        method: 'Runtime.evaluate',
        params: { expression: 'document.title' },
      },
    });
    await tick();
    expect(routerStore.workbenchOpen).toBe(false);

    // 3. Empty URL -> must NOT open workbench
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TOOL_STATE,
      payload: {
        kind: 'browser_cdp_req',
        req_id: 'cdp-empty-url',
        proj_id: 1,
        method: 'Page.navigate',
        params: { url: '   ' },
      },
    });
    await tick();
    expect(routerStore.workbenchOpen).toBe(false);

    view.unmount();
  });

  it('deduplicates by req_id so manual close or tab switch is respected without focus-stealing loops', async () => {
    const view = render(App);
    await tick();

    const firstPayload = {
      kind: 'browser_cdp_req',
      req_id: 'cdp-dedup-42',
      proj_id: 1,
      method: 'Page.navigate',
      params: { url: 'https://first.example.com' },
    };

    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TOOL_STATE,
      payload: firstPayload,
    });
    await waitFor(() => {
      expect(routerStore.workbenchOpen).toBe(true);
      expect(routerStore.workbenchTab).toBe('browser');
    });

    // User manually switches to 'dynamic' and closes the workbench
    routerStore.workbenchTab = 'dynamic';
    routerStore.workbenchOpen = false;
    await tick();

    // Duplicate delivery of same req_id MUST NOT re-open or switch tabs
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TOOL_STATE,
      payload: firstPayload,
    });
    await tick();
    expect(routerStore.workbenchOpen).toBe(false);
    expect(routerStore.workbenchTab).toBe('dynamic');

    // A brand-new req_id DOES auto-open again
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TOOL_STATE,
      payload: {
        ...firstPayload,
        req_id: 'cdp-dedup-43',
        params: { url: 'https://second.example.com' },
      },
    });
    await waitFor(() => {
      expect(routerStore.workbenchOpen).toBe(true);
      expect(routerStore.workbenchTab).toBe('browser');
      expect((screen.getByTestId('browser-url-input') as HTMLInputElement).value).toBe(
        'https://second.example.com',
      );
    });

    view.unmount();
  });

  it('keeps ACL interception intact when a blocked URL arrives via CDP navigate', async () => {
    const visibleSpy = vi.spyOn(overlayGate, 'setBrowserTabVisible');
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.browser.acl.list') {
        return {
          ok: true,
          result: {
            rules: [
              { id: 1, proj_id: 1, mode: 'blacklist', pattern: '*evil.example*', enabled: true },
            ],
          },
        };
      }
      return { ok: true, result: { ok: true } };
    });

    const tab = render(BrowserTab, { projId: 1 });
    await waitFor(() => {
      expect(screen.getByTestId('browser-acl-badge').textContent).toContain('(1)');
    });
    visibleSpy.mockClear();

    const opened: boolean[] = [];
    browserCdpSyncStore.handleToolStatePayload(
      {
        kind: 'browser_cdp_req',
        req_id: 'cdp-acl-1',
        proj_id: 1,
        method: 'Page.navigate',
        params: { url: 'https://evil.example/steal' },
      },
      1,
      () => opened.push(true),
    );
    await tick();

    expect(opened).toEqual([true]);
    expect((screen.getByTestId('browser-url-input') as HTMLInputElement).value).toBe(
      'https://evil.example/steal',
    );
    // Blocked URL must NOT force native view visibility
    expect(visibleSpy.mock.calls.some((call) => call[0] === true)).toBe(false);
    tab.unmount();
  });
});
