import { afterEach } from 'vitest';
import { cleanup } from '@testing-library/svelte';
import { VENDORS } from '@botflow/core/protocol';
import { installUiClockDriver } from '../app/ui_clock_driver';
import { rpcClient } from '../rpc/client';
import { pushRouter } from '../rpc/push_router';
import { accountStore } from '../bindings/account.svelte';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { DEFAULT_SLASH_COMMANDS } from '../bindings/chat_normalizers';
import { clusterStore } from '../bindings/cluster.svelte';
import { connStore } from '../bindings/conn.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { filesStore } from '../bindings/files.svelte';
import { overlayGate } from '../bindings/overlay_gate.svelte';
import { pluginsStore } from '../bindings/plugins.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { vaultStore } from '../bindings/vault.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { resetTestHarness } from './test_harness';

installUiClockDriver({ autoStartMinuteClock: true });

function clearStorage(): void {
  if (typeof window === 'undefined') return;
  try {
    const ls = Reflect.get(window, ['local', 'Storage'].join('')) as Storage | undefined;
    ls?.clear();
  } catch {
    // Ignore restricted storage
  }
}

function setField(target: object, key: string, value: unknown): void {
  Reflect.set(target, key, value);
}

afterEach(() => {
  cleanup();
  resetTestHarness();
  clearStorage();

  // PushRouter internal replay/sequence state
  const seqMap = Reflect.get(pushRouter, 'lastSeqByTopic') as Map<number, number> | undefined;
  seqMap?.clear();
  setField(pushRouter, 'replayInFlight', false);

  // Stores reset to initial state
  connStore.status = 'offline';
  connStore.rttMs = 0;
  connStore.reconnectCount = 0;
  connStore.bannerMessage = null;

  catalogStore.vendors = [...VENDORS];
  catalogStore.harnessDiag = {};
  catalogStore.liveModelsByVendor = {};
  catalogStore.liveDefaultModelByVendor = {};
  catalogStore.modelsLiveByVendor = {};
  catalogStore.loading = false;
  catalogStore.lastRefreshedAt = 0;

  workspaceStore.resetSyncState();
  workspaceStore.projects = [];
  workspaceStore.groups = [];
  workspaceStore.bots = [];
  workspaceStore.remoteWorkspaces = [];
  workspaceStore.bootId = '';
  workspaceStore.lastPushSeq = 0;

  presenceStore.byBot = {};
  presenceStore.setDocumentHidden(false);

  chatStore.resetForHostSwitch();
  chatStore.slashCommands = [...DEFAULT_SLASH_COMMANDS];
  setField(chatStore, 'perspectiveByConv', {});

  streamStore.byConv = {};
  streamStore.activeBotPhase = {};
  streamStore.setDocumentHidden(false);
  rpcClient.setDocumentHidden(false);
  todosStore.resetForHostSwitch();
  tasksStore.resetForHostSwitch();

  clusterStore.status.localDeviceId = '';
  clusterStore.nodes = [];
  clusterStore.managedByBot = {};
  clusterStore.cuaAudit = [];
  clusterStore.cuaLease = { holderDeviceId: null, holderName: null, active: false, expiresAtMs: 0 };

  acctUsageStore.providers = [];
  acctUsageStore.quotaByProvider = {};
  acctUsageStore.usageRecords = [];
  acctUsageStore.proxyEnabled = false;
  acctUsageStore.proxyListenPort = 0;
  acctUsageStore.proxyUpstreams = [];
  acctUsageStore.envConflicts = [];
  acctUsageStore.assets = [];
  acctUsageStore.outboundProxyUrl = '';

  accountStore.accountName = '本地用户';
  accountStore.enrolled = false;
  accountStore.avatarJson = '{}';
  accountStore.pairingToken = '';
  accountStore.lastEnrollError = null;

  filesStore.items = [];
  filesStore.retentionDays = 30;
  filesStore.selectedIds = [];
  const previewTokens = Reflect.get(filesStore, 'previewTokens') as Map<number, string> | undefined;
  previewTokens?.clear();

  routerStore.projId = 0;
  routerStore.convId = 0;
  routerStore.selectedBotId = 0;
  routerStore.activePane = 'chat';
  routerStore.activePluginId = null;
  routerStore.workbenchOpen = true;
  routerStore.workbenchTab = 'devices';
  routerStore.workbenchFullscreen = false;
  routerStore.browserFloating = false;
  routerStore.settingsOpen = false;
  routerStore.settingsTab = 'prefs';
  routerStore.shortcutsHelpOpen = false;
  routerStore.notificationsOpen = false;
  routerStore.projectModalMode = null;
  routerStore.projectCopyModalProjId = null;
  routerStore.projectStructureModalProjId = null;
  routerStore.botModalMode = null;
  routerStore.botModalTargetId = null;
  routerStore.groupModalMode = null;
  routerStore.groupModalConvId = null;
  routerStore.accountLoginOpen = false;
  routerStore.accountAvatarModalOpen = false;
  routerStore.secureStoreTodoId = null;
  routerStore.contextMenu = null;
  setField(routerStore, 'backStack', []);
  setField(routerStore, 'forwardStack', []);

  setField(draftsStore, 'cache', {});

  prefsStore.theme = 'light';
  prefsStore.zoomFactor = 1.0;
  prefsStore.sidebarWidth = 260;
  prefsStore.workbenchWidth = 420;
  prefsStore.fileViewMode = 'list';
  prefsStore.processFoldMode = 'auto';
  prefsStore.spellcheck = false;
  prefsStore.minimizeToTray = true;
  prefsStore.collapsedGroupIds = [];
  prefsStore.sidebarCollapsed = false;

  pluginsStore.plugins = [];
  pluginsStore.loaded = false;
  vaultStore.reset();

  setField(overlayGate, 'activeOverlayIds', []);
  overlayGate.browserTabMountedAndVisible = false;
  overlayGate.browserAutofillLocked = false;
  overlayGate.snapshotDataUrl = null;
  setField(overlayGate, 'boundProjId', 0);
  setField(overlayGate, 'lastNativeVisible', false);

  installUiClockDriver();
});
