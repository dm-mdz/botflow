import { clientDiagRing } from '../lib/client-diag-ring';
import { rpcClient } from '../rpc/client';
import { hostBridge, isControlOnlyHost } from '../rpc/host_bridge';
import { chatStore } from './chat.svelte';
import { connStore } from './conn.svelte';
import { presenceStore } from './presence.svelte';
import { routerStore } from './router.svelte';
import { streamStore } from './stream.svelte';
import { tasksStore } from './tasks.svelte';
import { todosStore } from './todos.svelte';
import { workspaceStore } from './workspace.svelte';

const RECONCILE_THROTTLE_MS = 1500;

let inFlightPromise: Promise<void> | null = null;
let lastCompletedAt = 0;

export async function reconcileAll(reason = 'ws_reconnect', opts?: { force?: boolean }): Promise<void> {
  if (inFlightPromise) {
    return inFlightPromise;
  }
  const now = Date.now();
  if (!opts?.force && lastCompletedAt > 0 && now - lastCompletedAt < RECONCILE_THROTTLE_MS) {
    return;
  }
  const t0 = now;
  inFlightPromise = (async () => {
    let activeConvId = 0;
    try {
      presenceStore.clearLocalClearedOnReconnect();
      await workspaceStore.loadSnapshot().catch(() => undefined);

      activeConvId = routerStore.convId > 0 ? routerStore.convId : 0;
      const activeProjId =
        routerStore.projId > 0
          ? routerStore.projId
          : (workspaceStore.projects.find((p) => !p.archived)?.id ?? workspaceStore.projects[0]?.id ?? 0);

      const streamResumeJob =
        routerStore.activePane === 'home'
          ? streamStore.resumeActiveStreams(undefined, { backgroundOnly: true })
          : streamStore.resumeActiveStreams(activeConvId > 0 ? activeConvId : undefined);
      const jobs: Array<Promise<unknown>> = [
        streamResumeJob,
        todosStore.refresh(),
      ];

      if (activeConvId > 0) {
        jobs.push(chatStore.loadHistory(activeConvId, 100));
      }

      if (routerStore.activePane === 'home' && routerStore.homeScopeAll) {
        const activeProjIds = workspaceStore.projects.filter((p) => !p.archived).map((p) => p.id);
        const decisionProjIds = Array.from(
          new Set([
            ...activeProjIds,
            ...tasksStore.decisions.filter((d) => d.status === 'OPEN').map((d) => d.projId).filter((id) => id > 0),
          ]),
        );
        if (activeProjIds.length > 0) {
          jobs.push(tasksStore.refreshAll(activeProjIds));
        }
        if (decisionProjIds.length > 0) {
          jobs.push(tasksStore.refreshDecisions(decisionProjIds));
        }
      } else if (activeProjId > 0) {
        jobs.push(tasksStore.refresh(activeProjId));
      }

      await Promise.allSettled(jobs);
    } finally {
      lastCompletedAt = Date.now();
      clientDiagRing.record('CLI_IPC', 6, 'RECONCILE_DONE', {
        reason,
        ms: Math.max(0, lastCompletedAt - t0),
        conv: activeConvId,
      });
      inFlightPromise = null;
    }
  })();
  return inFlightPromise;
}

export function startReconnectReconcile(): () => void {
  const unsubCoreState =
    hostBridge.onCoreState?.((ev) => {
      connStore.setCoreState(ev.state);
      const lvl = ev.state === 'tripped' ? 3 : ev.state === 'running' ? 6 : 4;
      clientDiagRing.record('CLI_IPC', lvl, 'CORE_STATE', { state: ev.state });
      if (ev.state === 'running' && ev.authToken) {
        rpcClient.reconnectNow({
          apiBaseUrl: ev.apiBaseUrl,
          wsUrl: ev.wsUrl,
          authToken: ev.authToken,
        });
      }
    }) ?? (() => {});

  let bgSuspended = false;
  const isHiddenOrSuspended = (): boolean =>
    bgSuspended || (typeof document !== 'undefined' && document.hidden);

  const unsubWsOpen = rpcClient.onWsOpen((isReconnect) => {
    if (isHiddenOrSuspended()) return;
    if (isReconnect) {
      void reconcileAll('ws_reconnect');
    }
  });

  const handleForegroundResume = (reason: string, force: boolean): void => {
    rpcClient.nudgeOnForeground({ forceProbe: true });
    void reconcileAll(reason, { force });
  };
  let wasHidden = typeof document !== 'undefined' ? document.hidden : false;
  const onVisibility = (): void => {
    if (typeof document === 'undefined') return;
    const hidden = document.hidden;
    if (!hidden) {
      const shouldResume = wasHidden || bgSuspended;
      bgSuspended = false;
      if (shouldResume) {
        handleForegroundResume('visibility_resume', isControlOnlyHost());
      }
    }
    wasHidden = hidden;
  };
  const onTabletBackground = (): void => {
    bgSuspended = true;
    wasHidden = true;
  };
  const onTabletResume = (): void => {
    bgSuspended = false;
    wasHidden = false;
    handleForegroundResume('tablet_resume', true);
  };
  const onOnline = (): void => {
    if (isHiddenOrSuspended()) return;
    handleForegroundResume('network_online', false);
  };
  if (typeof document !== 'undefined') {
    document.addEventListener('visibilitychange', onVisibility);
  }
  if (typeof window !== 'undefined') {
    window.addEventListener('bf-tablet-background', onTabletBackground);
    window.addEventListener('bf-tablet-resume', onTabletResume);
    window.addEventListener('online', onOnline);
  }

  return () => {
    unsubCoreState();
    unsubWsOpen();
    if (typeof document !== 'undefined') {
      document.removeEventListener('visibilitychange', onVisibility);
    }
    if (typeof window !== 'undefined') {
      window.removeEventListener('bf-tablet-background', onTabletBackground);
      window.removeEventListener('bf-tablet-resume', onTabletResume);
      window.removeEventListener('online', onOnline);
    }
  };
}
