import {
  buildEndpointKey, buildWsUrlFromScheme, createFollowerPollController, isFollowerClusterAttached,
  mergeRedirectCandidates, normalizeBaseUrl, type RedirectLanPeer, type RedirectProbeCandidate,
} from '@botflow/core/state/cluster';
import { clientDiagRing } from '../lib/client_diag_ring';
import { rpcClient } from '../rpc/client';
import { pushRouter } from '../rpc/push_router';
import { parseLanEndpoint, probeClusterStatusOnEndpoint } from '../rpc/control_primary_probe';
import { getCoreEndpoints, hostBridge, isControlOnlyHost, persistControlPrimaryCredentials } from '../rpc/host_bridge';
import { purgeAccountStores } from './account_switch_purge';
import { chatStore, isStrictDmHumanConv } from './chat.svelte';
import { clusterStore } from './cluster.svelte';
import { draftsStore, type ConvDraft } from './drafts.svelte';
import { routerStore } from './router.svelte';
import { streamStore } from './stream.svelte';
import { workspaceStore } from './workspace.svelte';

export interface RedirectCoordinatorHooks { bootstrapCoreData(): Promise<void>; startCoreConnections?: () => void }
export interface SwitchControlHostCredentials {
  apiBaseUrl: string; wsUrl: string; authToken: string;
  primaryDeviceId?: string; primaryDeviceName?: string; spkiFingerprint?: string;
}
export interface SwitchControlHostOptions {
  source?: 'auto' | 'manual_pair' | 'repair'; forceHostSwitch?: boolean; fromDeviceId?: string; mode?: string;
}
interface HostSwitchSnapshot {
  projUid: string; projName: string; botUid: string; botName: string;
  convUid: string; convTitle: string; isGroup: boolean; draft: ConvDraft | null;
}

const PROBE_COOLDOWN_MS = 15_000;
const isDocumentHidden = (): boolean => (typeof document !== 'undefined' ? document.hidden : false);

class ControlPrimaryRedirector {
  redirecting = $state(false);
  redirectNotice = $state<string | null>(null);
  private coordinator: RedirectCoordinatorHooks | null = null;
  private activeApiBaseUrl = '';
  private probeInFlight: Promise<boolean> | null = null;
  private lastProbeAtMs = 0;
  private unsubRefresh: (() => void) | null = null;
  private unsubRoleChanged: (() => void) | null = null;
  private started = false;
  private documentHidden = false;
  private readonly followerPoll = createFollowerPollController({
    isEligible: () => this.isFollowerAttached,
    isHidden: () => this.documentHidden || isDocumentHidden(),
    onPollTick: () => this.probeAndRedirect('follower_poll', false).then(() => undefined),
  });

  get isFollowerAttached(): boolean {
    const st = clusterStore.status;
    return isFollowerClusterAttached(isControlOnlyHost(), st.role, st.primaryDeviceId, st.localDeviceId);
  }
  attachCoordinator(coordinator: RedirectCoordinatorHooks | null): void { this.coordinator = coordinator; }
  syncActiveEndpoint(apiBaseUrl?: string): void {
    const resolved = (apiBaseUrl ?? getCoreEndpoints().apiBaseUrl).trim();
    if (resolved) this.activeApiBaseUrl = resolved;
  }
  clearNotice(): void { this.redirectNotice = null; }
  syncFollowerPollTimer(): void { this.followerPoll.sync(); }
  triggerUrgentRedirect(reason: string): Promise<boolean> { return isControlOnlyHost() ? this.probeAndRedirect(reason, true) : Promise.resolve(false); }

  start(): void {
    this.syncActiveEndpoint();
    if (this.started) return;
    this.started = true;
    this.unsubRefresh = clusterStore.onRefresh(() => {
      this.syncFollowerPollTimer();
      if (this.isFollowerAttached) void this.probeAndRedirect('cluster_refresh', false);
    });
    this.unsubRoleChanged = clusterStore.onRoleChanged(() => {
      this.syncFollowerPollTimer();
      if (isControlOnlyHost()) void this.probeAndRedirect('topic_dev_role_changed', true);
    });
    this.followerPoll.start();
  }
  stop(): void {
    this.started = false;
    this.unsubRefresh?.();
    this.unsubRefresh = null;
    this.unsubRoleChanged?.();
    this.unsubRoleChanged = null;
    this.followerPoll.stop();
  }
  reset(): void {
    this.stop();
    this.coordinator = null;
    this.activeApiBaseUrl = '';
    this.probeInFlight = null;
    this.lastProbeAtMs = 0;
    this.documentHidden = false;
    this.followerPoll.setHidden(false);
    this.redirecting = false;
    this.redirectNotice = null;
  }
  setDocumentHidden(hidden: boolean): void {
    this.documentHidden = hidden;
    this.followerPoll.setHidden(hidden);
  }
  onForegroundResume(): void {
    this.documentHidden = false;
    this.followerPoll.setHidden(false);
    if (!isControlOnlyHost()) return;
    this.syncFollowerPollTimer();
    if (this.isFollowerAttached) void this.probeAndRedirect('foreground_resume', false);
  }

  private async discoverCandidates(): Promise<RedirectProbeCandidate[]> {
    const curParsed = parseLanEndpoint(this.activeApiBaseUrl || getCoreEndpoints().apiBaseUrl);
    const curKey = curParsed ? buildEndpointKey(curParsed.host, curParsed.port) : '';
    let lanPeers: RedirectLanPeer[] = [];
    try {
      const lan = await hostBridge.nativeDiscoverLan?.();
      lanPeers = Array.isArray(lan?.peers) ? lan.peers : [];
    } catch { lanPeers = []; }
    const st = clusterStore.status;
    return mergeRedirectCandidates(curKey, st.primaryDeviceId, st.primaryDeviceName, clusterStore.nodes, lanPeers, parseLanEndpoint);
  }

  private async tryProbeCandidate(
    cand: RedirectProbeCandidate, authToken: string, fromDev: string, minEpoch: number, reason: string,
  ): Promise<'switched' | 'unauthorized' | 'skip'> {
    const probeStart = Date.now();
    const res = await probeClusterStatusOnEndpoint({ host: cand.host, port: cand.port, scheme: cand.scheme, authToken, timeoutMs: 2500 });
    if (res.unauthorized) {
      clientDiagRing.record('CLI_WS', 3, 'PRIMARY_REDIRECT_FAIL', { from_dev: fromDev, to_dev: cand.deviceId, rc: res.status || 401, err_name: 'HTTP_401', control_only: 1 }, { coalesceKey: `${cand.deviceId}:401` });
      routerStore.openPairGuide({ host: cand.host, port: cand.port, deviceName: cand.deviceName });
      return 'unauthorized';
    }
    if (!res.ok || res.role !== 'PRIMARY' || res.clusterEpoch < minEpoch) {
      const skipRc = !res.ok ? res.errorCode || -1 : res.role !== 'PRIMARY' ? -209101 : -209004;
      const skipName = !res.ok ? res.errorName || 'PROBE_FAIL' : res.role !== 'PRIMARY' ? 'NOT_PRIMARY' : 'STALE_EPOCH';
      clientDiagRing.record('CLI_WS', 4, 'PRIMARY_REDIRECT_SKIP', { from_dev: fromDev, to_dev: cand.deviceId, rc: skipRc, err_name: skipName, control_only: 1 }, { coalesceKey: `${cand.deviceId}:${skipRc}` });
      return 'skip';
    }
    const switched = await this.switchControlHostEndpoint({
      apiBaseUrl: `${cand.scheme}://${cand.host}:${cand.port}`,
      wsUrl: buildWsUrlFromScheme(cand.scheme, cand.host, cand.port),
      authToken, primaryDeviceId: res.primaryDeviceId || res.localDeviceId || cand.deviceId, primaryDeviceName: cand.deviceName,
    }, { source: 'auto', forceHostSwitch: true, fromDeviceId: fromDev, mode: reason });
    if (!switched) return 'skip';
    clientDiagRing.record('CLI_WS', 6, 'PROXY_FAILOVER', { from_dev: fromDev, to_dev: res.primaryDeviceId || cand.deviceId, mode: reason, ms: Math.max(0, Date.now() - probeStart), control_only: 1, failover: 1 });
    return 'switched';
  }

  async probeAndRedirect(reason: string, urgent: boolean): Promise<boolean> {
    if (!isControlOnlyHost()) return false;
    if (this.probeInFlight) return this.probeInFlight;
    const now = Date.now();
    if (!urgent && now - this.lastProbeAtMs < PROBE_COOLDOWN_MS) return false;
    this.lastProbeAtMs = now;
    const task = (async (): Promise<boolean> => {
      const authToken = getCoreEndpoints().authToken;
      if (!authToken) return false;
      const fromDev = clusterStore.status.localDeviceId || 'follower';
      const minEpoch = clusterStore.status.epoch;
      for (const cand of await this.discoverCandidates()) {
        const outcome = await this.tryProbeCandidate(cand, authToken, fromDev, minEpoch, reason);
        if (outcome === 'switched') return true;
        if (outcome === 'unauthorized') return false;
      }
      return false;
    })();
    this.probeInFlight = task;
    try { return await task; } finally { if (this.probeInFlight === task) this.probeInFlight = null; }
  }

  private captureSwitchSnapshot(): HostSwitchSnapshot {
    const prevProj = routerStore.projId > 0 ? workspaceStore.getProject(routerStore.projId) : undefined;
    const prevBot = routerStore.selectedBotId > 0 ? workspaceStore.getBot(routerStore.selectedBotId) : undefined;
    const prevConv = routerStore.convId > 0 ? chatStore.conversations.find((c) => c.id === routerStore.convId) : undefined;
    const prevDraft = routerStore.convId > 0 ? draftsStore.get(routerStore.convId) : null;
    const hasDraft = Boolean(prevDraft && (prevDraft.text || prevDraft.attachments.length > 0 || prevDraft.replyTo || (prevDraft.quotes && prevDraft.quotes.length > 0)));
    if (routerStore.convId > 0 && hasDraft) draftsStore.clear(routerStore.convId);
    return {
      projUid: prevProj?.projUid ?? '', projName: prevProj?.name ?? '', botUid: prevBot?.botUid ?? '', botName: prevBot?.name ?? '',
      convUid: prevConv?.convUid ?? '', convTitle: prevConv?.title ?? '', isGroup: prevConv?.isGroup === true, draft: hasDraft ? prevDraft : null,
    };
  }
  private clearLocalHostCaches(): void { purgeAccountStores({ preserveClusterStatus: true, preserveDraftsAndPrefsScope: true }); }

  private async remapAfterSwitch(snap: HostSwitchSnapshot): Promise<void> {
    const projects = workspaceStore.projects;
    const newProj = (snap.projUid ? projects.find((p) => p.projUid === snap.projUid) : undefined)
      ?? (snap.projName ? projects.find((p) => p.name === snap.projName) : undefined) ?? projects.find((p) => !p.archived) ?? projects[0];
    if (!newProj) return;
    routerStore.projId = newProj.id;
    const convs = await chatStore.loadConversations(newProj.id).catch(() => []);
    const projBots = workspaceStore.botsByProject(newProj.id, true);
    const newBot = (snap.botUid ? projBots.find((b) => b.botUid === snap.botUid) : undefined)
      ?? (snap.botName ? projBots.find((b) => b.name === snap.botName) : undefined) ?? projBots[0];
    if (newBot) routerStore.selectedBotId = newBot.id;
    let newConv = snap.convUid ? convs.find((c) => c.convUid === snap.convUid) : undefined;
    if (!newConv) {
      if (snap.isGroup && snap.convTitle) newConv = convs.find((c) => c.isGroup && c.title === snap.convTitle);
      else if (newBot) {
        newConv = (newBot.dmConvId ? convs.find((c) => c.id === newBot.dmConvId && isStrictDmHumanConv(c, newProj.id, newBot.id)) : undefined)
          ?? convs.find((c) => isStrictDmHumanConv(c, newProj.id, newBot.id));
      }
      if (!newConv) newConv = convs.find((c) => !c.dissolved) ?? convs[0];
    }
    if (newConv && newConv.id > 0) {
      routerStore.convId = newConv.id;
      if (snap.draft) draftsStore.restoreMigratedDraft(newConv.id, snap.draft);
      void chatStore.loadHistory(newConv.id).catch(() => undefined);
    }
    void streamStore.resumeActiveStreams(routerStore.activePane === 'home' ? undefined : newConv?.id, { backgroundOnly: routerStore.activePane !== 'chat' }).catch(() => undefined);
  }

  async switchControlHostEndpoint(nextCreds: SwitchControlHostCredentials, opts?: SwitchControlHostOptions): Promise<boolean> {
    if (!nextCreds.apiBaseUrl || !nextCreds.authToken) return false;
    const prevBase = this.activeApiBaseUrl || getCoreEndpoints().apiBaseUrl;
    const hostChanged = opts?.forceHostSwitch === true || (prevBase !== '' && normalizeBaseUrl(prevBase) !== normalizeBaseUrl(nextCreds.apiBaseUrl));
    this.redirecting = true;
    try {
      const snap = hostChanged ? this.captureSwitchSnapshot() : null;
      if (hostChanged) this.clearLocalHostCaches();
      await persistControlPrimaryCredentials(nextCreds);
      this.activeApiBaseUrl = nextCreds.apiBaseUrl;
      pushRouter.start();
      rpcClient.reconnectNow({ apiBaseUrl: nextCreds.apiBaseUrl, wsUrl: nextCreds.wsUrl, authToken: nextCreds.authToken });
      if (this.coordinator) await this.coordinator.bootstrapCoreData();
      if (snap) await this.remapAfterSwitch(snap);
      const name = nextCreds.primaryDeviceName || clusterStore.status.primaryDeviceName || '主设备';
      this.redirectNotice = opts?.source === 'auto' ? (routerStore.activePane === 'chat' ? `已自动切回主设备 ${name}，请重新发送` : `已自动切回主设备 ${name}`) : null;
      this.syncFollowerPollTimer();
      return true;
    } catch {
      clientDiagRing.record('CLI_WS', 3, 'PRIMARY_REDIRECT_FAIL', {
        from_dev: opts?.fromDeviceId || clusterStore.status.localDeviceId || 'follower',
        to_dev: nextCreds.primaryDeviceId || 'primary', rc: -1, err_name: 'SWITCH_FAILED', control_only: 1,
      }, { coalesceKey: `${nextCreds.primaryDeviceId || 'primary'}:switch` });
      return false;
    } finally { this.redirecting = false; }
  }
}

export const controlPrimaryRedirector = new ControlPrimaryRedirector();
