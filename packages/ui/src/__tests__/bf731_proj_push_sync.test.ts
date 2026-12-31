import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeProject, type BotItem, type BotRole, type ProjectItem } from '../bindings/workspace_normalizers';
import { applyProjectPushEvent, type WorkspacePushContext } from '../bindings/workspace_push';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function makePushHarness(initialProjects: ProjectItem[] = []) {
  let projects = initialProjects.slice();
  let bots: BotItem[] = [];
  let roles: BotRole[] = [];
  const setProjectsSpy = vi.fn((next: ProjectItem[]) => {
    projects = next;
  });
  const setRolesSpy = vi.fn((next: BotRole[]) => {
    roles = next;
  });
  const scheduleSyncReload = vi.fn();

  const ctx: WorkspacePushContext = {
    getProjects: () => projects,
    setProjects: setProjectsSpy,
    getBots: () => bots,
    setBots: (next) => {
      bots = next;
    },
    getRoles: () => roles,
    setRoles: setRolesSpy,
    scheduleSyncReload,
  };

  return {
    ctx,
    getProjects: () => projects,
    getRoles: () => roles,
    setProjectsSpy,
    setRolesSpy,
    scheduleSyncReload,
  };
}

describe('BF-731 (#1001) Desktop+iPad TOPIC_PROJ push sync & bounded trailing rerun', () => {
  beforeEach(() => {
    resetTestHarness();
    vi.useFakeTimers();
    workspaceStore.resetSyncState();
    pushRouter.resetSeqs();
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    workspaceStore.groups = [];
    workspaceStore.roles = [];
    workspaceStore.init();
  });

  afterEach(() => {
    workspaceStore.resetSyncState();
    resetTestHarness();
    vi.useRealTimers();
  });

  it('TC-BF731-A01: bare C11 updated payload schedules sync reload 1x with zero stale setProjects mutation', () => {
    const initial = [normalizeProject({ id: 1, proj_uid: 'proj-1', name: '旧项目名' })];
    const h = makePushHarness(initial);

    applyProjectPushEvent({ event: 'updated', proj_id: 1, proj_uid: 'proj-1' }, h.ctx);

    expect(h.scheduleSyncReload).toHaveBeenCalledTimes(1);
    expect(h.setProjectsSpy).not.toHaveBeenCalled();
    expect(h.getProjects()[0]?.name).toBe('旧项目名');
  });

  it('TC-BF731-A02: all 7 structural events (via event/action/kind) trigger sync reload with 0 ghost rows, preserving sync & role_updated', () => {
    const initial = [normalizeProject({ id: 1, proj_uid: 'proj-1', name: '项目A' })];
    const structuralEvents = [
      'created',
      'deleted',
      'archived',
      'restored',
      'copied',
      'workspace_updated',
      'ui_pref_updated',
    ] as const;
    const aliasKeys = ['event', 'action', 'kind'] as const;

    for (let i = 0; i < structuralEvents.length; i += 1) {
      const ev = structuralEvents[i]!;
      const key = aliasKeys[i % aliasKeys.length]!;
      const h = makePushHarness(initial);

      applyProjectPushEvent({ [key]: ev, proj_id: 99, proj_uid: 'proj-99' }, h.ctx);

      expect(h.scheduleSyncReload).toHaveBeenCalledTimes(1);
      expect(h.setProjectsSpy).not.toHaveBeenCalled();
      expect(h.getProjects()).toHaveLength(1);
    }

    const syncHarness = makePushHarness(initial);
    applyProjectPushEvent({ kind: 'sync', proj_id: 0 }, syncHarness.ctx);
    expect(syncHarness.scheduleSyncReload).toHaveBeenCalledTimes(1);
    expect(syncHarness.setProjectsSpy).not.toHaveBeenCalled();

    const roleHarness = makePushHarness(initial);
    applyProjectPushEvent(
      { event: 'role_updated', role: { id: 7, proj_id: 1, name: '研发', role_prompt: 'prompt' } },
      roleHarness.ctx,
    );
    expect(roleHarness.scheduleSyncReload).not.toHaveBeenCalled();
    expect(roleHarness.setRolesSpy).toHaveBeenCalledTimes(1);
    expect(roleHarness.getRoles()).toHaveLength(1);
  });

  it('TC-BF731-A03: edge payloads route cleanly (empty no-op, invalid proj_id w/ event, whitespace name, unknown proj_id w/o name) and snapshot errors recover >=3x', async () => {
    const initial = [normalizeProject({ id: 1, proj_uid: 'proj-1', name: '稳定项目' })];

    const emptyH = makePushHarness(initial);
    applyProjectPushEvent({}, emptyH.ctx);
    expect(emptyH.scheduleSyncReload).not.toHaveBeenCalled();
    expect(emptyH.setProjectsSpy).not.toHaveBeenCalled();

    const zeroIdH = makePushHarness(initial);
    applyProjectPushEvent({ event: 'updated', proj_id: 0 }, zeroIdH.ctx);
    expect(zeroIdH.scheduleSyncReload).toHaveBeenCalledTimes(1);
    expect(zeroIdH.setProjectsSpy).not.toHaveBeenCalled();

    const whitespaceH = makePushHarness(initial);
    applyProjectPushEvent({ event: 'updated', proj_id: 1, name: '   ' }, whitespaceH.ctx);
    expect(whitespaceH.scheduleSyncReload).toHaveBeenCalledTimes(1);
    expect(whitespaceH.setProjectsSpy).not.toHaveBeenCalled();

    const unknownNoNameH = makePushHarness(initial);
    applyProjectPushEvent({ event: 'updated', proj_id: 777, description: '孤立描述' }, unknownNoNameH.ctx);
    expect(unknownNoNameH.scheduleSyncReload).toHaveBeenCalledTimes(1);
    expect(unknownNoNameH.setProjectsSpy).not.toHaveBeenCalled();
    expect(unknownNoNameH.getProjects()).toHaveLength(1);

    // Snapshot error preserves existing projects cache and recovers cleanly across 3 consecutive rounds.
    workspaceStore.projects = [normalizeProject({ id: 1, proj_uid: 'proj-1', name: '初始名' })];
    let shouldFail = true;
    let serverName = '初始名';
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.snapshot') {
        if (shouldFail) throw new Error('transient snapshot failure');
        return {
          ok: true,
          result: {
            projects: [{ id: 1, proj_uid: 'proj-1', name: serverName }],
            bots: [],
            groups: [],
            roles: [],
          },
        };
      }
      return { ok: true, result: {} };
    });

    for (let round = 1; round <= 3; round += 1) {
      shouldFail = true;
      await pushRouter.handleMessage({
        topic: TOPICS.TOPIC_PROJ,
        payload: { event: 'updated', proj_id: 1, proj_uid: 'proj-1' },
      });
      await vi.advanceTimersByTimeAsync(4100);
      expect(workspaceStore.projects).toHaveLength(1);
      expect(workspaceStore.projects[0]?.name).toBe(round === 1 ? '初始名' : `恢复后-${round - 1}`);

      shouldFail = false;
      serverName = `恢复后-${round}`;
      await pushRouter.handleMessage({
        topic: TOPICS.TOPIC_PROJ,
        payload: { event: 'updated', proj_id: 1, proj_uid: 'proj-1' },
      });
      await vi.advanceTimersByTimeAsync(4100);
      expect(workspaceStore.projects[0]?.name).toBe(`恢复后-${round}`);
    }
  });

  it('TC-BF731-A04: rich incremental payloads merge in-place with 0 scheduleSyncReload calls', () => {
    const initial = [normalizeProject({ id: 1, proj_uid: 'proj-1', name: '原名', desc: '旧描述' })];
    const h = makePushHarness(initial);

    applyProjectPushEvent({ event: 'updated', proj_id: 1, name: '新名', description: '新描述' }, h.ctx);
    expect(h.scheduleSyncReload).not.toHaveBeenCalled();
    expect(h.setProjectsSpy).toHaveBeenCalledTimes(1);
    expect(h.getProjects()[0]?.name).toBe('新名');
    expect(h.getProjects()[0]?.description).toBe('新描述');

    applyProjectPushEvent({ id: 2, proj_uid: 'proj-2', name: '新增完整项目', work_dir: '/tmp/p2' }, h.ctx);
    expect(h.scheduleSyncReload).not.toHaveBeenCalled();
    expect(h.getProjects().map((p) => p.id)).toEqual([1, 2]);
  });

  it('TC-BF731-A05a: E2E workspaceStore + pushRouter bare updated refreshes projects[0].name', async () => {
    workspaceStore.projects = [normalizeProject({ id: 1, proj_uid: 'proj-1', name: '桌面旧名' })];
    let snapshotCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.snapshot') {
        snapshotCalls += 1;
        return {
          ok: true,
          result: {
            projects: [{ id: 1, proj_uid: 'proj-1', name: 'iPad改名后' }],
            bots: [],
            groups: [],
            roles: [],
          },
        };
      }
      return { ok: true, result: {} };
    });

    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_PROJ,
      payload: { event: 'updated', proj_id: 1, proj_uid: 'proj-1' },
    });
    expect(snapshotCalls).toBe(0);
    await vi.advanceTimersByTimeAsync(820);

    expect(snapshotCalls).toBe(1);
    expect(workspaceStore.projects[0]?.name).toBe('iPad改名后');
  });

  it('TC-BF731-A05b: in-flight external loadSnapshot (>800ms) + mid-flight bare TOPIC_PROJ triggers bounded max-1 trailing rerun automatically (x3 consecutive)', async () => {
    workspaceStore.projects = [normalizeProject({ id: 1, proj_uid: 'proj-1', name: 'Init' })];
    let callSeq = 0;
    let activeCalls = 0;
    let maxConcurrentCalls = 0;
    let wave = 1;
    let waveCallIndex = 0;

    mockRpcTransport(async (req) => {
      if (req.method !== 'chat.snapshot') return { ok: true, result: {} };
      callSeq += 1;
      waveCallIndex += 1;
      activeCalls += 1;
      maxConcurrentCalls = Math.max(maxConcurrentCalls, activeCalls);
      const isSlowExternal = waveCallIndex === 1;
      const resolvedName = isSlowExternal ? `Stale-${wave}` : `Renamed-${wave}`;
      const delayMs = isSlowExternal ? 1000 : 20;
      await new Promise<void>((resolve) => {
        setTimeout(resolve, delayMs);
      });
      activeCalls -= 1;
      return {
        ok: true,
        result: {
          projects: [{ id: 1, proj_uid: 'proj-1', name: resolvedName }],
          bots: [],
          groups: [],
          roles: [],
        },
      };
    });

    for (let round = 1; round <= 3; round += 1) {
      wave = round;
      waveCallIndex = 0;
      const beforeCalls = callSeq;

      const externalSnap = workspaceStore.loadSnapshot();
      await vi.advanceTimersByTimeAsync(50);

      // Bare TOPIC_PROJ updated arrives while external loadSnapshot() is still in flight (>800ms).
      await pushRouter.handleMessage({
        topic: TOPICS.TOPIC_PROJ,
        payload: { event: 'updated', proj_id: 1, proj_uid: 'proj-1' },
      });

      // Debounce fires at T=850ms while external snapshot is still pending (finishes at T=1000ms).
      await vi.advanceTimersByTimeAsync(850);
      expect(callSeq - beforeCalls).toBe(1);

      // External snapshot resolves at T=1000ms -> bounded max-1 trailing rerun starts & finishes automatically
      // WITHOUT any second push event.
      await vi.advanceTimersByTimeAsync(200);
      await externalSnap;

      expect(callSeq - beforeCalls).toBe(2);
      expect(workspaceStore.projects[0]?.name).toBe(`Renamed-${round}`);

      // Wait past 4000ms minCooldownMs so next round starts clean cold-idle.
      await vi.advanceTimersByTimeAsync(4100);
      expect(callSeq - beforeCalls).toBe(2);
    }

    expect(maxConcurrentCalls).toBe(1);
  });

  it('TC-BF731-A05c: 2-overlap old -> B -> C lands B on trailing rerun and C after cooldown with <=1 in-flight', async () => {
    workspaceStore.projects = [normalizeProject({ id: 1, proj_uid: 'proj-1', name: 'Old' })];
    let snapshotCalls = 0;
    let activeCalls = 0;
    let maxConcurrent = 0;

    mockRpcTransport(async (req) => {
      if (req.method !== 'chat.snapshot') return { ok: true, result: {} };
      snapshotCalls += 1;
      const seq = snapshotCalls;
      activeCalls += 1;
      maxConcurrent = Math.max(maxConcurrent, activeCalls);
      const delayMs = seq === 1 ? 1000 : seq === 2 ? 300 : 20;
      const name = seq === 1 ? 'Old' : seq === 2 ? 'B' : 'C';
      await new Promise<void>((resolve) => {
        setTimeout(resolve, delayMs);
      });
      activeCalls -= 1;
      return {
        ok: true,
        result: {
          projects: [{ id: 1, proj_uid: 'proj-1', name }],
          bots: [],
          groups: [],
          roles: [],
        },
      };
    });

    const p1 = workspaceStore.loadSnapshot();
    await vi.advanceTimersByTimeAsync(50);
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_PROJ,
      payload: { event: 'updated', proj_id: 1, proj_uid: 'proj-1' },
    });

    // At T=1050ms, p1 settled ('Old') and trailing p2 ('B', 300ms) is in flight.
    await vi.advanceTimersByTimeAsync(1000);
    await p1;
    expect(snapshotCalls).toBe(2);

    // Second bare push arrives mid-flight during trailing p2 ('B' -> 'C').
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_PROJ,
      payload: { event: 'updated', proj_id: 1, proj_uid: 'proj-1' },
    });

    // p2 completes at T=1300ms -> lands 'B'; scheduler re-arms dirty obeying 4000ms minCooldownMs.
    await vi.advanceTimersByTimeAsync(300);
    expect(workspaceStore.projects[0]?.name).toBe('B');
    expect(snapshotCalls).toBe(2);

    // Cooldown elapses -> p3 runs and lands 'C' automatically.
    await vi.advanceTimersByTimeAsync(4100);
    expect(snapshotCalls).toBe(3);
    expect(workspaceStore.projects[0]?.name).toBe('C');
    expect(maxConcurrent).toBe(1);
  });

  it('TC-BF731-A05d: setDocumentHidden(true) & resetSyncState() cancel pending trailing rerun with 0 background/post-reset RPC', async () => {
    workspaceStore.projects = [normalizeProject({ id: 1, proj_uid: 'proj-1', name: 'Old' })];
    let snapshotCalls = 0;

    mockRpcTransport(async (req) => {
      if (req.method !== 'chat.snapshot') return { ok: true, result: {} };
      snapshotCalls += 1;
      const seq = snapshotCalls;
      const delayMs = seq === 1 || seq === 3 ? 1000 : 20;
      const name = seq === 1 ? 'Stale-Hidden' : seq === 2 ? 'Resumed-Latest' : 'Stale-Reset';
      await new Promise<void>((resolve) => {
        setTimeout(resolve, delayMs);
      });
      return {
        ok: true,
        result: {
          projects: [{ id: 1, proj_uid: 'proj-1', name }],
          bots: [],
          groups: [],
          roles: [],
        },
      };
    });

    // 1) Background hide while trailing rerun is waiting on in-flight external snapshot:
    const pHidden = workspaceStore.loadSnapshot();
    await vi.advanceTimersByTimeAsync(50);
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_PROJ,
      payload: { event: 'updated', proj_id: 1, proj_uid: 'proj-1' },
    });
    await vi.advanceTimersByTimeAsync(850); // T=900ms: runSyncSnapshot awaiting pHidden
    expect(snapshotCalls).toBe(1);

    workspaceStore.setDocumentHidden(true);
    await vi.advanceTimersByTimeAsync(5000); // pHidden settles while hidden -> MUST fire 0 trailing RPC
    await pHidden.catch(() => undefined);
    expect(snapshotCalls).toBe(1);

    // Foreground resume flushes latched dirty state and lands latest name.
    workspaceStore.setDocumentHidden(false);
    await vi.advanceTimersByTimeAsync(4100);
    expect(snapshotCalls).toBe(2);
    expect(workspaceStore.projects[0]?.name).toBe('Resumed-Latest');

    // 2) resetSyncState() while trailing rerun is waiting on in-flight external snapshot:
    await vi.advanceTimersByTimeAsync(4100);
    const pReset = workspaceStore.loadSnapshot();
    await vi.advanceTimersByTimeAsync(50);
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_PROJ,
      payload: { event: 'updated', proj_id: 1, proj_uid: 'proj-1' },
    });
    await vi.advanceTimersByTimeAsync(850); // T=900ms: runSyncSnapshot awaiting pReset
    expect(snapshotCalls).toBe(3);

    workspaceStore.resetSyncState();
    await vi.advanceTimersByTimeAsync(10000);
    await pReset.catch(() => undefined);
    expect(snapshotCalls).toBe(3);
  });
});
