// @vitest-environment jsdom
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { createAppCoreCoordinator, mountAppLifecycle } from '../app/app_lifecycle';
import { projectGroupsStore } from '../bindings/project_groups.svelte';
import { workspaceStore, type ProjectItem } from '../bindings/workspace.svelte';
import { applyProjectPushEvent, type WorkspacePushContext } from '../bindings/workspace_push';
import { rpcClient, type RpcTransportRequest } from '../rpc/client';
import { parseProjectGroupsWire, serializeProjectGroupsForRpc } from '../rpc/proj_groups_rpc';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function makeProject(id: number, projUid: string, name: string): ProjectItem {
  return {
    id,
    projUid,
    name,
    description: '',
    workspacePath: `/workspace/${projUid}`,
    archived: false,
    managerBotId: null,
    stages: [],
    homeModulesOrder: [],
  };
}

function parseParams(req: RpcTransportRequest): Record<string, unknown> {
  if (!req.bodyBytes || req.bodyBytes.byteLength === 0) return {};
  try {
    const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> };
    return parsed.params ?? {};
  } catch {
    return {};
  }
}

describe('P1 BF-1147: Cross-Device Project Group Sync (RPC 5942/5943 + TOPIC_PROJ Live Push)', () => {
  beforeEach(() => {
    resetTestHarness();
    localStorage.clear();
    pushRouter.resetSeqs();
    projectGroupsStore.clearAccountScope('');
    projectGroupsStore.setAccountScope(null);
    projectGroupsStore.bindProjectsProvider(() => workspaceStore.projects);
    workspaceStore.projects = [
      makeProject(41, 'proj_alpha_uid', 'Alpha'),
      makeProject(42, 'proj_beta_uid', 'Beta'),
      makeProject(43, 'proj_gamma_uid', 'Gamma'),
    ];
  });

  afterEach(() => {
    vi.restoreAllMocks();
    mockRpcTransport(null);
    projectGroupsStore.clearAccountScope('');
    projectGroupsStore.clearAccountScope('acct_a');
    projectGroupsStore.clearAccountScope('acct_b');
    projectGroupsStore.setAccountScope(null);
    localStorage.clear();
    resetTestHarness();
  });

  it('resolves canonical proj_uids to host-local projectIds across devices and serializes canonical proj_uids on 5943', () => {
    // Wire payload from Host A where Alpha=10, Beta=11, plus a remote-only project
    const parsed = parseProjectGroupsWire(
      [
        {
          id: 'pg_core',
          name: 'Core',
          proj_uids: ['proj_alpha_uid', 'proj_beta_uid', 'proj_remote_only'],
          project_ids: [10, 11, 99],
          collapsed: true,
          sort_order: 2,
        },
      ],
      workspaceStore.projects,
    );
    expect(parsed).toHaveLength(1);
    expect(parsed[0]).toMatchObject({
      id: 'pg_core',
      name: 'Core',
      projectIds: [41, 42],
      projUids: ['proj_alpha_uid', 'proj_beta_uid', 'proj_remote_only'],
      collapsed: true,
      sortOrder: 2,
    });

    // Removing local project 42 on Host B drops proj_beta_uid while preserving proj_remote_only
    const wire = serializeProjectGroupsForRpc(
      [{ ...parsed[0]!, projectIds: [41] }],
      workspaceStore.projects,
    );
    expect(wire[0]).toEqual({
      id: 'pg_core',
      name: 'Core',
      proj_uids: ['proj_alpha_uid', 'proj_remote_only'],
      project_ids: [41],
      collapsed: true,
      sort_order: 2,
    });
  });

  it('pushes RPC 5943 on CRUD with canonical proj_uids and applies server updated_ms cleanly', async () => {
    const setCalls: Array<{ linkId: number; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'workspace.proj_groups.set') {
        const params = parseParams(req);
        setCalls.push({ linkId: req.linkId, params });
        return {
          ok: true,
          result: {
            ok: true,
            groups: params.groups,
            updated_ms: 1_700_000_001_000 + setCalls.length * 1000,
          },
        };
      }
      return { ok: true, result: {} };
    });

    const grp = projectGroupsStore.createGroup('Mobile Group', [41, 42]);
    expect(grp).toBeTruthy();
    await vi.waitFor(() => expect(setCalls).toHaveLength(1));
    expect(setCalls[0]?.linkId).toBe(5943);
    expect(setCalls[0]?.params.groups).toEqual([
      expect.objectContaining({
        id: grp!.id,
        name: 'Mobile Group',
        proj_uids: ['proj_alpha_uid', 'proj_beta_uid'],
        project_ids: [41, 42],
        collapsed: false,
      }),
    ]);
    await vi.waitFor(() => expect(projectGroupsStore.updatedMs).toBe(1_700_000_002_000));

    // Rename + collapse also push 5943
    projectGroupsStore.renameGroup(grp!.id, 'Synced Group');
    await vi.waitFor(() => expect(setCalls).toHaveLength(2));
    projectGroupsStore.toggleCollapsed(grp!.id);
    await vi.waitFor(() => expect(setCalls).toHaveLength(3));
    expect(projectGroupsStore.sortedGroups[0]).toMatchObject({
      name: 'Synced Group',
      collapsed: true,
    });
  });

  it('TOPIC_PROJ proj_groups_updated refetches 5942 when newer, ignores stale updated_ms <= local, and never triggers workspace.snapshot', async () => {
    const scheduleSyncReload = vi.fn();
    const pushCtx: WorkspacePushContext = {
      getProjects: () => workspaceStore.projects,
      setProjects: vi.fn(),
      getBots: () => [],
      setBots: vi.fn(),
      getRoles: () => [],
      setRoles: vi.fn(),
      scheduleSyncReload,
    };
    // workspace_push must early-return with zero full workspace reload
    applyProjectPushEvent({ event: 'proj_groups_updated', updated_ms: 2_000_000 }, pushCtx);
    expect(scheduleSyncReload).not.toHaveBeenCalled();

    const getCalls: Array<{ linkId: number }> = [];
    let serverUpdatedMs = 2_000_000;
    let serverGroups = [
      {
        id: 'pg_remote',
        name: 'From Phone',
        proj_uids: ['proj_gamma_uid'],
        project_ids: [999],
        collapsed: false,
        sort_order: 0,
      },
    ];
    mockRpcTransport(async (req) => {
      if (req.method === 'workspace.proj_groups.get') {
        getCalls.push({ linkId: req.linkId });
        return { ok: true, result: { groups: serverGroups, updated_ms: serverUpdatedMs } };
      }
      return { ok: true, result: {} };
    });

    const coord = createAppCoreCoordinator({ onSyncedProject: vi.fn() });
    coord.startCoreConnections();
    await vi.waitFor(() => expect(getCalls.length).toBeGreaterThanOrEqual(1));
    expect(getCalls[0]?.linkId).toBe(5942);
    await vi.waitFor(() => expect(projectGroupsStore.sortedGroups[0]?.name).toBe('From Phone'));
    expect(projectGroupsStore.sortedGroups[0]?.projectIds).toEqual([43]);
    expect(projectGroupsStore.updatedMs).toBe(2_000_000);

    const callsAfterBoot = getCalls.length;

    // Stale push (updated_ms <= local) must be ignored (0 extra 5942 calls)
    rpcClient.dispatchPush({
      topic: TOPICS.TOPIC_PROJ,
      event: 'proj_groups_updated',
      payload: { event: 'proj_groups_updated', updated_ms: 2_000_000 },
    });
    await new Promise((r) => setTimeout(r, 20));
    expect(getCalls).toHaveLength(callsAfterBoot);

    // Newer push (updated_ms > local) refetches 5942 & applies cross-device deletion (groups=[], updated_ms>0)
    serverUpdatedMs = 3_000_000;
    serverGroups = [];
    rpcClient.dispatchPush({
      topic: TOPICS.TOPIC_PROJ,
      event: 'proj_groups_updated',
      payload: { event: 'proj_groups_updated', updated_ms: 3_000_000 },
    });
    await vi.waitFor(() => expect(getCalls).toHaveLength(callsAfterBoot + 1));
    await vi.waitFor(() => expect(projectGroupsStore.sortedGroups).toEqual([]));
    expect(projectGroupsStore.updatedMs).toBe(3_000_000);
    expect(localStorage.getItem('bf.prefs.projectGroups')).toBeNull();
    coord.dispose();
  });

  it('performs 1-shot legacy localStorage migration when server returns groups=[] && updated_ms=0 (never loops)', async () => {
    localStorage.setItem(
      'bf.prefs.projectGroups',
      JSON.stringify([{ id: 'pg_legacy', name: 'Legacy Folder', projectIds: [41], collapsed: false, sortOrder: 0 }]),
    );
    projectGroupsStore.hydrate();
    expect(projectGroupsStore.sortedGroups.map((g) => g.name)).toEqual(['Legacy Folder']);

    const setCalls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'workspace.proj_groups.get') {
        return { ok: true, result: { groups: [], updated_ms: 0 } };
      }
      if (req.method === 'workspace.proj_groups.set') {
        const params = parseParams(req);
        setCalls.push(params);
        return { ok: true, result: { ok: true, groups: params.groups, updated_ms: 4_000_000 } };
      }
      return { ok: true, result: {} };
    });

    await projectGroupsStore.refresh(true);
    expect(setCalls).toHaveLength(1);
    expect(setCalls[0]?.groups).toEqual([
      expect.objectContaining({ id: 'pg_legacy', name: 'Legacy Folder', proj_uids: ['proj_alpha_uid'] }),
    ]);

    // Subsequent refresh returning empty/0 must NOT loop another migration push
    await projectGroupsStore.refresh(true);
    expect(setCalls).toHaveLength(1);
  });

  it('discards stale mid-flight 5942 responses across account switches via syncEpoch isolation', async () => {
    projectGroupsStore.setAccountScope('acct_a');
    let resolveGet!: (val: { ok: boolean; result: Record<string, unknown> }) => void;
    mockRpcTransport(async (req) => {
      if (req.method === 'workspace.proj_groups.get') {
        return await new Promise((res) => { resolveGet = res; });
      }
      return { ok: true, result: {} };
    });

    const inflight = projectGroupsStore.refresh(true);
    // Switch to acct_b while acct_a's 5942 is still in flight
    projectGroupsStore.setAccountScope('acct_b');
    resolveGet({
      ok: true,
      result: {
        groups: [{ id: 'pg_leak', name: 'Acct A Secret', proj_uids: ['proj_alpha_uid'], project_ids: [41], collapsed: false, sort_order: 0 }],
        updated_ms: 9_999_999,
      },
    });
    await inflight;

    expect(projectGroupsStore.accountScopeKey).toBe('acct_b');
    expect(projectGroupsStore.sortedGroups).toEqual([]);
    expect(projectGroupsStore.updatedMs).toBe(0);
    expect(localStorage.getItem('bf.acct.v1.acct_b.projectGroups')).toBeNull();
  });

  it('prevents out-of-order refresh(true) responses from clobbering newer updated_ms state', async () => {
    const resolvers: Array<(val: { ok: boolean; result: Record<string, unknown> }) => void> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'workspace.proj_groups.get') {
        return await new Promise((res) => { resolvers.push(res); });
      }
      return { ok: true, result: {} };
    });

    // Simulate two rapid TOPIC_PROJ pushes firing two overlapping refresh(true) calls
    const reqOlder = projectGroupsStore.refresh(true);
    const reqNewer = projectGroupsStore.refresh(true);
    expect(resolvers).toHaveLength(2);

    // Newer response (updated_ms=6_000_000) resolves FIRST
    resolvers[1]!({
      ok: true,
      result: {
        groups: [{ id: 'pg_new', name: 'Newer State', proj_uids: ['proj_beta_uid'], project_ids: [42], collapsed: false, sort_order: 0 }],
        updated_ms: 6_000_000,
      },
    });
    await reqNewer;
    expect(projectGroupsStore.updatedMs).toBe(6_000_000);
    expect(projectGroupsStore.sortedGroups.map((g) => g.name)).toEqual(['Newer State']);

    // Older response (updated_ms=5_000_000) resolves SECOND — MUST NOT clobber newer state!
    resolvers[0]!({
      ok: true,
      result: {
        groups: [{ id: 'pg_old', name: 'Stale Older State', proj_uids: ['proj_alpha_uid'], project_ids: [41], collapsed: true, sort_order: 0 }],
        updated_ms: 5_000_000,
      },
    });
    await reqOlder;
    expect(projectGroupsStore.updatedMs).toBe(6_000_000);
    expect(projectGroupsStore.sortedGroups.map((g) => g.name)).toEqual(['Newer State']);
    expect(projectGroupsStore.sortedGroups[0]?.projectIds).toEqual([42]);
  });

  it('QA P0-1: wires live TOPIC_PROJ proj_groups_updated push on normal boot via mountAppLifecycle() / markPushStarted()', async () => {
    const getCalls: Array<{ linkId: number }> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'workspace.proj_groups.get') {
        getCalls.push({ linkId: req.linkId });
        return {
          ok: true,
          result: {
            groups: [
              {
                id: 'pg_normal_boot',
                name: 'Live Normal Boot',
                proj_uids: ['proj_beta_uid'],
                project_ids: [888],
                collapsed: false,
                sort_order: 0,
              },
            ],
            updated_ms: 7_500_000,
          },
        };
      }
      return { ok: true, result: {} };
    });

    const coord = createAppCoreCoordinator({ onSyncedProject: vi.fn() });
    const unmount = mountAppLifecycle({
      coordinator: coord,
      needsInitialPair: true,
      getAppEl: () => undefined,
      getActiveProjId: () => 41,
      onToggleSidebar: vi.fn(),
      onOpenWorkbenchTab: vi.fn(),
      onApplyResponsiveWidth: vi.fn(),
      onWindowHiddenChange: vi.fn(),
    });
    try {
      // Never called startCoreConnections(); mountAppLifecycle calls coordinator.markPushStarted() + pushRouter.start()
      expect(getCalls).toHaveLength(0);
      rpcClient.dispatchPush({
        topic: TOPICS.TOPIC_PROJ,
        event: 'proj_groups_updated',
        payload: { event: 'proj_groups_updated', updated_ms: 7_500_000 },
      });
      await vi.waitFor(() => expect(getCalls).toHaveLength(1));
      expect(getCalls[0]?.linkId).toBe(5942);
      await vi.waitFor(() => expect(projectGroupsStore.sortedGroups[0]?.name).toBe('Live Normal Boot'));
      expect(projectGroupsStore.sortedGroups[0]?.projectIds).toEqual([42]);
      expect(projectGroupsStore.updatedMs).toBe(7_500_000);
    } finally {
      unmount();
      coord.dispose();
    }
  });

  it('QA P1-1: atomic updateGroup + rapid back-to-back mutations strictly serialize 5943 POSTs (max concurrent=1, coalesced final payload wins)', async () => {
    let activePosts = 0;
    let maxConcurrentPosts = 0;
    const dispatched: Array<{
      groups: Array<Record<string, unknown>>;
      resolve: (resp: { ok: boolean; result: Record<string, unknown> }) => void;
    }> = [];

    mockRpcTransport(async (req) => {
      if (req.method === 'workspace.proj_groups.set') {
        activePosts += 1;
        maxConcurrentPosts = Math.max(maxConcurrentPosts, activePosts);
        const params = parseParams(req);
        try {
          return await new Promise((resolve) => {
            dispatched.push({
              groups: (params.groups as Array<Record<string, unknown>>) ?? [],
              resolve,
            });
          });
        } finally {
          activePosts -= 1;
        }
      }
      return { ok: true, result: {} };
    });

    const g1 = projectGroupsStore.createGroup('Group One', [41])!;
    await vi.waitFor(() => expect(dispatched).toHaveLength(1));
    expect(maxConcurrentPosts).toBe(1);

    // Fire 3 rapid overlapping mutations while POST #1 is still in flight
    const g2 = projectGroupsStore.createGroup('Group Two', [42])!;
    expect(projectGroupsStore.updateGroup(g1.id, { name: 'Group One Final', projectIds: [42, 43] })).toBe(true);
    projectGroupsStore.toggleCollapsed(g1.id);

    // Single-flight guard: STILL only 1 in-flight POST!
    expect(dispatched).toHaveLength(1);
    expect(maxConcurrentPosts).toBe(1);
    // Atomic updateGroup stripped 42 from g2 immediately in local state
    expect(projectGroupsStore.sortedGroups.find((g) => g.id === g2.id)?.projectIds).toEqual([]);
    expect(projectGroupsStore.sortedGroups.find((g) => g.id === g1.id)).toMatchObject({
      name: 'Group One Final',
      projectIds: [42, 43],
      collapsed: true,
    });

    // Resolve POST #1 with stale snapshot -> MUST NOT clobber newer local state, triggers 1 coalesced POST #2
    dispatched[0]!.resolve({
      ok: true,
      result: { ok: true, groups: dispatched[0]!.groups, updated_ms: 8_000_000 },
    });
    await vi.waitFor(() => expect(dispatched).toHaveLength(2));
    expect(maxConcurrentPosts).toBe(1);
    expect(dispatched[1]!.groups).toEqual([
      expect.objectContaining({
        id: g1.id,
        name: 'Group One Final',
        proj_uids: ['proj_beta_uid', 'proj_gamma_uid'],
        collapsed: true,
      }),
      expect.objectContaining({
        id: g2.id,
        name: 'Group Two',
        proj_uids: [],
      }),
    ]);

    // Resolve final POST #2 -> applies updated_ms & settles with zero extra POSTs
    dispatched[1]!.resolve({
      ok: true,
      result: { ok: true, groups: dispatched[1]!.groups, updated_ms: 8_100_000 },
    });
    await vi.waitFor(() => expect(projectGroupsStore.updatedMs).toBe(8_100_000));
    expect(dispatched).toHaveLength(2);
    expect(projectGroupsStore.sortedGroups.find((g) => g.id === g1.id)).toMatchObject({
      name: 'Group One Final',
      projectIds: [42, 43],
      collapsed: true,
    });
  });

  it('QA P2(a): failed initial legacy migration does not poison migratedScopes and succeeds on subsequent refresh', async () => {
    localStorage.setItem(
      'bf.prefs.projectGroups',
      JSON.stringify([{ id: 'pg_retry', name: 'Retry Legacy', projectIds: [41], collapsed: false, sortOrder: 0 }]),
    );
    projectGroupsStore.hydrate();

    let setAttempts = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'workspace.proj_groups.get') {
        return { ok: true, result: { groups: [], updated_ms: 0 } };
      }
      if (req.method === 'workspace.proj_groups.set') {
        setAttempts += 1;
        if (setAttempts === 1) throw new Error('transient network failure');
        const params = parseParams(req);
        return { ok: true, result: { ok: true, groups: params.groups, updated_ms: 9_000_000 } };
      }
      return { ok: true, result: {} };
    });

    // Attempt 1 fails -> migratedScopes MUST NOT be poisoned
    await projectGroupsStore.refresh(true);
    expect(setAttempts).toBe(1);
    expect(projectGroupsStore.updatedMs).toBe(0);

    // Attempt 2 retries legacy migration and succeeds -> marks migratedScopes
    await projectGroupsStore.refresh(true);
    expect(setAttempts).toBe(2);
    expect(projectGroupsStore.updatedMs).toBe(9_000_000);

    // Attempt 3 does NOT loop
    await projectGroupsStore.refresh(true);
    expect(setAttempts).toBe(2);
  });
});
