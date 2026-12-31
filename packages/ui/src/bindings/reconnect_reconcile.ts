import { clientDiagRing } from '../lib/client_diag_ring';
import { rpcClient } from '../rpc/client';
import { hostBridge, isControlOnlyHost, isTouchTabletHost } from '../rpc/host_bridge';
import { pushRouter } from '../rpc/push_router';
import { accountStore } from './account.svelte';
import { chatStore } from './chat.svelte';
import { fetchConvCatchupTail, getConvHighWaterSeq } from './chat_history';
import { connStore } from './conn.svelte';
import { presenceStore } from './presence.svelte';
import { routerStore } from './router.svelte';
import { streamStore } from './stream.svelte';
import { tasksStore } from './tasks.svelte';
import { todosStore } from './todos.svelte';
import { workspaceStore } from './workspace.svelte';

const RECONCILE_THROTTLE_MS = 1500;

export interface ReconcileOptions {
  readonly force?: boolean;
  readonly bypassStreamCooldown?: boolean;
  readonly strict?: boolean;
  readonly prefetchedSnapshot?: Record<string, unknown>;
}

let inFlightNonStrict: Promise<void> | null = null;
let inFlightStrict: Promise<void> | null = null;
let lastCompletedAt = 0;

export function ensurePushStreamHealthyOnChatEnter(convId?: number, extraConvIds?: readonly number[]): void {
  if (!rpcClient.isPushAuthed() && (connStore.status === 'connected' || isControlOnlyHost())) rpcClient.nudgeOnForeground({ forceProbe: true });
  if (convId && convId > 0) void chatStore.loadHistory(convId).catch(() => undefined);
  if (convId && convId > 0) void streamStore.resumeActiveStreams(convId);
  if (extraConvIds) for (const id of extraConvIds) if (id > 0 && id !== convId) void streamStore.resumeActiveStreams(id);
}

export async function reconcileAll(reason = 'ws_reconnect', opts?: ReconcileOptions): Promise<void> {
  const isStrict = opts?.strict === true;
  if (isStrict) {
    // NEVER join a non-strict foreground job that swallows errors; share only an active strict job
    // when no fresher prefetched snapshot is being delivered.
    if (inFlightStrict && !opts?.prefetchedSnapshot) return inFlightStrict;
  } else {
    if (inFlightStrict) return inFlightStrict.catch(() => undefined);
    if (inFlightNonStrict) return inFlightNonStrict;
  }
  const now = Date.now();
  if (!isStrict && !opts?.force && lastCompletedAt > 0 && now - lastCompletedAt < RECONCILE_THROTTLE_MS) return;
  const t0 = now;
  let job: Promise<void> | null = null;
  job = (async () => {
    let activeConvId = 0;
    try {
      presenceStore.clearLocalClearedOnReconnect();
      if (opts?.prefetchedSnapshot) {
        workspaceStore.clearPendingSyncReload();
        workspaceStore.invalidateFullSnapshot();
        workspaceStore.applySnapshot(opts.prefetchedSnapshot);
      } else if (isStrict) {
        await workspaceStore.loadSnapshot();
      } else {
        await workspaceStore.loadSnapshot().catch(() => undefined);
      }

      activeConvId = routerStore.convId > 0 ? routerStore.convId : 0;
      const activeProjId =
        routerStore.projId > 0
          ? routerStore.projId
          : (workspaceStore.projects.find((p) => !p.archived)?.id ?? workspaceStore.projects[0]?.id ?? 0);

      const streamResumeJob =
        routerStore.activePane === 'home'
          ? streamStore.resumeActiveStreams(
              undefined,
              opts?.bypassStreamCooldown ? { backgroundOnly: true, bypassCooldown: true } : { backgroundOnly: true },
            )
          : opts?.bypassStreamCooldown
            ? streamStore.resumeActiveStreams(activeConvId > 0 ? activeConvId : undefined, { bypassCooldown: true })
            : streamStore.resumeActiveStreams(activeConvId > 0 ? activeConvId : undefined);

      const criticalJobs: Array<Promise<unknown>> = [];
      const auxJobs: Array<Promise<unknown>> = [streamResumeJob, todosStore.refresh()];
      if (activeProjId > 0) criticalJobs.push(chatStore.loadConversations(activeProjId));
      if (activeConvId > 0) {
        const prevHighWater = getConvHighWaterSeq(activeConvId);
        criticalJobs.push(
          chatStore.loadHistory(activeConvId, 100).then(async (loaded) => {
            if (prevHighWater <= 0 || !Array.isArray(loaded) || loaded.length === 0) return loaded;
            const gapItems = await fetchConvCatchupTail(activeConvId, prevHighWater, loaded);
            for (const msg of gapItems) chatStore.upsertMessage(msg);
            return loaded;
          }),
        );
      }

      if (routerStore.activePane === 'home' && routerStore.homeScopeAll) {
        const activeProjIds = workspaceStore.projects.filter((p) => !p.archived).map((p) => p.id);
        const decisionProjIds = Array.from(
          new Set([
            ...activeProjIds,
            ...tasksStore.decisions.filter((d) => d.status === 'OPEN').map((d) => d.projId).filter((id) => id > 0),
          ]),
        );
        if (activeProjIds.length > 0) auxJobs.push(tasksStore.refreshAll(activeProjIds));
        if (decisionProjIds.length > 0) auxJobs.push(tasksStore.refreshDecisions(decisionProjIds));
      } else if (activeProjId > 0) {
        auxJobs.push(tasksStore.refresh(activeProjId));
      }

      const settled = await Promise.allSettled([...criticalJobs, ...auxJobs]);
      if (isStrict) {
        const failed = settled.slice(0, criticalJobs.length).find((r): r is PromiseRejectedResult => r.status === 'rejected');
        if (failed) throw failed.reason;
      }
    } finally {
      lastCompletedAt = Date.now();
      clientDiagRing.record('CLI_IPC', 6, 'RECONCILE_DONE', {
        reason, ms: Math.max(0, lastCompletedAt - t0), conv: activeConvId,
      });
      if (isStrict) {
        if (inFlightStrict === job) inFlightStrict = null;
      } else if (inFlightNonStrict === job) {
        inFlightNonStrict = null;
      }
    }
  })();
  if (isStrict) inFlightStrict = job;
  else inFlightNonStrict = job;
  return job;
}

export function startReconnectReconcile(): () => void {
  let pendingCoreRestartAccountRebind = false;
  const flushCoreRestartAccountRebind = (): Promise<void> => {
    if (!pendingCoreRestartAccountRebind) return Promise.resolve();
    pendingCoreRestartAccountRebind = false;
    accountStore.invalidateDesktopActiveAccountSync();
    return accountStore.refresh();
  };

  const unsubCoreState =
    hostBridge.onCoreState?.((ev) => {
      connStore.setCoreState(ev.state);
      const lvl = ev.state === 'tripped' ? 3 : ev.state === 'running' ? 6 : 4;
      clientDiagRing.record('CLI_IPC', lvl, 'CORE_STATE', { state: ev.state });
      if (ev.state === 'restarting') {
        accountStore.invalidateDesktopActiveAccountSync();
        pendingCoreRestartAccountRebind = true;
      } else if (ev.state === 'running' && ev.authToken) {
        accountStore.invalidateDesktopActiveAccountSync();
        pendingCoreRestartAccountRebind = true;
        rpcClient.reconnectNow({ apiBaseUrl: ev.apiBaseUrl, wsUrl: ev.wsUrl, authToken: ev.authToken });
      }
    }) ?? (() => {});

  let bgSuspended = false;
  let tabletNativeResumed = false;
  let pendingPostAuthReconcile = false;
  const isHiddenOrSuspended = (): boolean =>
    bgSuspended || (!tabletNativeResumed && typeof document !== 'undefined' && document.hidden);

  const unsubNeedSnapshot = rpcClient.setNeedSnapshotHandler(async () => {
    pendingPostAuthReconcile = false;
    const rebindJob = flushCoreRestartAccountRebind().catch(() => undefined);
    await Promise.all([
      reconcileAll('ws_hello_need_snapshot', { force: true, bypassStreamCooldown: true, strict: true }),
      rebindJob,
    ]);
  });
  const unsubReplayGap = pushRouter.setReplayGapReconciler(async (reason, prefetchedSnapshot) => {
    pendingPostAuthReconcile = false;
    await reconcileAll(reason, {
      force: true,
      bypassStreamCooldown: true,
      strict: true,
      ...(prefetchedSnapshot ? { prefetchedSnapshot } : {}),
    });
  });
  const unsubWsOpen = rpcClient.onWsOpen((isReconnect, meta) => {
    if (pendingCoreRestartAccountRebind && !meta?.needSnapshot) {
      void flushCoreRestartAccountRebind();
    }
    if (isHiddenOrSuspended() || meta?.needSnapshot) return;
    if (pendingPostAuthReconcile) {
      pendingPostAuthReconcile = false;
      void reconcileAll('ws_reconnect', { force: true, bypassStreamCooldown: true });
      return;
    }
    if (isReconnect) void reconcileAll('ws_reconnect');
  });

  const handleForegroundResume = (reason: string, force: boolean): void => {
    rpcClient.nudgeOnForeground({ forceProbe: true });
    if (!rpcClient.isPushAuthed()) pendingPostAuthReconcile = true;
    void reconcileAll(reason, { force, bypassStreamCooldown: force });
  };
  let wasHidden = typeof document !== 'undefined' ? document.hidden : false;
  const onVisibility = (): void => {
    if (typeof document === 'undefined') return;
    const hidden = document.hidden;
    if (!hidden) {
      const hadTabletResume = tabletNativeResumed;
      tabletNativeResumed = false;
      const shouldResume = wasHidden || bgSuspended || (isControlOnlyHost() && (hadTabletResume || pendingPostAuthReconcile || !rpcClient.isPushAuthed()));
      bgSuspended = false;
      if (shouldResume) handleForegroundResume('visibility_resume', isControlOnlyHost());
    } else if (!wasHidden) {
      tabletNativeResumed = false;
    }
    wasHidden = hidden;
  };
  const onTabletBackground = (): void => { bgSuspended = true; tabletNativeResumed = false; wasHidden = true; };
  const onTabletResume = (): void => { bgSuspended = false; tabletNativeResumed = true; wasHidden = false; handleForegroundResume('tablet_resume', true); };
  const onPageShow = (ev: Event): void => {
    if (isTouchTabletHost() && (ev as PageTransitionEvent)?.persisted === true) onTabletResume();
  };
  const onOnline = (): void => { if (!isHiddenOrSuspended()) handleForegroundResume('network_online', false); };

  if (typeof document !== 'undefined') document.addEventListener('visibilitychange', onVisibility);
  if (typeof window !== 'undefined') {
    window.addEventListener('bf-tablet-background', onTabletBackground);
    window.addEventListener('bf-tablet-resume', onTabletResume);
    window.addEventListener('pageshow', onPageShow);
    window.addEventListener('online', onOnline);
  }

  return () => {
    unsubCoreState(); unsubNeedSnapshot(); unsubReplayGap(); unsubWsOpen();
    if (typeof document !== 'undefined') document.removeEventListener('visibilitychange', onVisibility);
    if (typeof window !== 'undefined') {
      window.removeEventListener('bf-tablet-background', onTabletBackground);
      window.removeEventListener('bf-tablet-resume', onTabletResume);
      window.removeEventListener('pageshow', onPageShow);
      window.removeEventListener('online', onOnline);
    }
  };
}
