/**
 * BF-836 / BF-1113 atomic full-store & registered-cache purge on account switch / host switch.
 * Strict DAG (0 circular imports, BF-ARCH-21 legal): components register cache clearers via
 * `registerAccountPurgeHook` so bindings never import l3_shared components.
 */
import { scopeKeyForAccount, type AccountScopeKey } from '@botflow/core/transport';
import { resetHostServerClock } from '../lib/server_clock';
import { acctUsageStore } from './acct_usage.svelte';
import { botTaskPlanStore } from './bot_task_plan_cache.svelte';
import { browserStore } from './browser_store.svelte';
import { catalogStore } from './catalog.svelte';
import { chatStore } from './chat.svelte';
import { clusterStore } from './cluster.svelte';
import { cuaSidecarStore } from './cua_sidecar.svelte';
import { draftsStore } from './drafts.svelte';
import { filesStore } from './files.svelte';
import { mcpNoticeStore } from './mcp_notice.svelte';
import { mediaPreviewStore } from './media_preview.svelte';
import { pluginsStore } from './plugins.svelte';
import { prefsStore } from './prefs.svelte';
import { presenceStore } from './presence.svelte';
import { projectGroupsStore } from './project_groups.svelte';
import { remoteDeskStore } from './remote_desk.svelte';
import { routerStore } from './router.svelte';
import { sidebarTreeStore } from './sidebar_tree.svelte';
import { streamStore } from './stream.svelte';
import { tasksStore } from './tasks.svelte';
import { terminalSessionsStore } from './terminal_sessions.svelte';
import { todosStore } from './todos.svelte';
import { vaultStore } from './vault.svelte';
import { voiceAsrConfigStore } from './voice_asr_config.svelte';
import { workspaceStore } from './workspace.svelte';

export interface AccountPurgeOptions {
  nextAccountId?: string | null;
  wipeAccountId?: string | null;
  preserveClusterStatus?: boolean;
  preserveDraftsAndPrefsScope?: boolean;
}

export interface AccountPurgeSummary {
  readonly purgedStoreCount: 22;
  readonly purgedHookCount: number;
  readonly nextScopeKey: AccountScopeKey;
}

const purgeHooks = new Map<string, () => void>();

export function registerAccountPurgeHook(name: string, fn: () => void): () => void {
  purgeHooks.set(name, fn);
  return () => {
    if (purgeHooks.get(name) === fn) purgeHooks.delete(name);
  };
}

export function purgeAccountStores(opts?: AccountPurgeOptions): AccountPurgeSummary {
  const nextScopeKey = opts?.preserveDraftsAndPrefsScope
    ? draftsStore.getAccountScope()
    : scopeKeyForAccount(opts?.nextAccountId);

  Object.assign(routerStore, { projId: 0, selectedBotId: 0, convId: 0 });
  resetHostServerClock();

  chatStore.resetForHostSwitch();
  streamStore.resetForHostSwitch();
  if (opts?.wipeAccountId) draftsStore.clearScopeStorage(opts.wipeAccountId);
  if (!opts?.preserveDraftsAndPrefsScope) draftsStore.setAccountScope(opts?.nextAccountId);

  workspaceStore.resetSyncState();
  Object.assign(workspaceStore, {
    projects: [], groups: [], roles: [], bots: [], retiredByParentUid: {}, retiredById: {},
    remoteWorkspaces: [], bootId: '', lastPushSeq: 0,
  });
  tasksStore.resetForHostSwitch();
  todosStore.resetForHostSwitch();
  Object.assign(clusterStore, {
    nodes: [], managedByBot: {},
    cuaLease: { holderDeviceId: null, holderName: null, active: false, expiresAtMs: 0 },
    cuaAudit: [], switchingDeviceId: null, pendingHandoverTargetId: null,
    lastSwitchNotice: null, lastSwitchError: null,
  });
  if (!opts?.preserveClusterStatus) {
    clusterStore.status = {
      ...clusterStore.status, role: 'STANDALONE', primaryDeviceId: '', primaryDeviceName: '', epoch: 0,
    };
  }
  presenceStore.clearLocalClearedOnReconnect();
  presenceStore.byBot = {};
  Object.assign(acctUsageStore, {
    providers: [], probesByProvider: {}, quotaByProvider: {}, selectedQuotaDeviceId: '',
    quotaByDevice: {}, quotaOfflineByDevice: {}, usageRecords: [], proxyUpstreams: [],
    outboundProxyUrl: '', envConflicts: [], assets: [], proxyLoaded: false, proxyError: null,
  });
  browserStore.reset();
  remoteDeskStore.reset();
  catalogStore.reset();

  // BF-1113: purge all remaining account-scoped stores
  vaultStore.reset();
  voiceAsrConfigStore.reset();
  pluginsStore.reset();
  filesStore.reset();
  terminalSessionsStore.resetAll();
  mediaPreviewStore.reset();
  sidebarTreeStore.reset();
  botTaskPlanStore.reset();
  cuaSidecarStore.reset();
  mcpNoticeStore.dismiss();

  let purgedHookCount = 0;
  for (const fn of purgeHooks.values()) {
    try {
      fn();
      purgedHookCount += 1;
    } catch (err) {
      void err;
    }
  }

  if (opts?.wipeAccountId) {
    prefsStore.clearAccountScopePrefs(opts.wipeAccountId);
    projectGroupsStore.clearAccountScope(opts.wipeAccountId);
  }
  if (!opts?.preserveDraftsAndPrefsScope) {
    prefsStore.setAccountScope(opts?.nextAccountId);
    projectGroupsStore.setAccountScope(opts?.nextAccountId);
  }

  return { purgedStoreCount: 22, purgedHookCount, nextScopeKey };
}
