import { clientDiagRing } from '../lib/client-diag-ring';
import { resetHostServerClock } from '../lib/server-clock';
import { rpcClient } from '../rpc/client';
import {
  parseLanEndpoint,
  probeClusterStatusOnEndpoint,
} from '../rpc/control_primary_probe';
import {
  getCoreEndpoints,
  hostBridge,
  isControlOnlyHost,
  persistControlPrimaryCredentials,
} from '../rpc/host_bridge';
import { chatStore } from './chat.svelte';
import { isStrictDmHumanConv } from './chat_conv_ops';
import { clusterStore } from './cluster.svelte';
import { draftsStore, type ConvDraft } from './drafts.svelte';
import { presenceStore } from './presence.svelte';
import { routerStore } from './router.svelte';
import { streamStore } from './stream.svelte';
import { tasksStore } from './tasks.svelte';
import { todosStore } from './todos.svelte';
import { workspaceStore } from './workspace.svelte';

export interface RedirectCoordinatorHooks {
  bootstrapCoreData(): Promise<void>;
  startCoreConnections?: () => void;
}

export interface SwitchControlHostCredentials {
  apiBaseUrl: string;
  wsUrl: string;
  authToken: string;
  primaryDeviceId?: string;
  primaryDeviceName?: string;
  spkiFingerprint?: string;
}

export interface SwitchControlHostOptions {
  source?: 'auto' | 'manual_pair' | 'repair';
  forceHostSwitch?: boolean;
  fromDeviceId?: string;
  mode?: string;
}

interface HostSwitchSnapshot {
  projUid: string;
  projName: string;
  botUid: string;
  botName: string;
  convUid: string;
  convTitle: string;
  isGroup: boolean;
  draft: ConvDraft | null;
}

interface ProbeCandidate {
  host: string;
  port: number;
  scheme: 'http' | 'https';
  deviceId: string;
  deviceName: string;
}

const PROBE_COOLDOWN_MS = 15_000;
const FOLLOWER_POLL_MS = 20_000;

function normalizeBaseUrl(raw?: string): string {
  return (raw ?? '').trim().replace(/\/+$/, '').toLowerCase();
}

function endpointKey(host: string, port: number): string {
  return `${host.trim().toLowerCase()}:${port}`;
}

function isDocumentHidden(): boolean {
  return typeof document !== 'undefined' ? document.hidden : false;
}

function buildWsUrl(scheme: 'http' | 'https', host: string, port: number): string {
  const wsScheme = scheme === 'https' ? 'wss' : 'ws';
  return `${wsScheme}://${host}:${port}/ws`;
}

class ControlPrimaryRedirector {
  redirecting = $state(false);
  redirectNotice = $state<string | null>(null);
  private coordinator: RedirectCoordinatorHooks | null = null;
  private activeApiBaseUrl = '';
  private probeInFlight: Promise<boolean> | null = null;
  private lastProbeAtMs = 0;
  private pollTimer: ReturnType<typeof setInterval> | null = null;
  private unsubRefresh: (() => void) | null = null;
  private unsubRoleChanged: (() => void) | null = null;
  private started = false;
  private documentHidden = false;

  get isFollowerAttached(): boolean {
    if (!isControlOnlyHost()) return false;
    const st = clusterStore.status;
    return (
      st.role !== 'PRIMARY' &&
      st.role !== 'STANDALONE' &&
      st.primaryDeviceId !== '' &&
      st.localDeviceId !== '' &&
      st.primaryDeviceId !== st.localDeviceId
    );
  }

  attachCoordinator(coordinator: RedirectCoordinatorHooks | null): void {
    this.coordinator = coordinator;
  }

  syncActiveEndpoint(apiBaseUrl?: string): void {
    const resolved = (apiBaseUrl ?? getCoreEndpoints().apiBaseUrl).trim();
    if (resolved) this.activeApiBaseUrl = resolved;
  }

  clearNotice(): void {
    this.redirectNotice = null;
  }

  start(): void {
    this.syncActiveEndpoint();
    if (this.started) return;
    this.started = true;
    this.unsubRefresh = clusterStore.onRefresh(() => {
      this.syncFollowerPollTimer();
      if (this.isFollowerAttached) {
        void this.probeAndRedirect('cluster_refresh', false);
      }
    });
    this.unsubRoleChanged = clusterStore.onRoleChanged(() => {
      this.syncFollowerPollTimer();
      if (isControlOnlyHost()) {
        void this.probeAndRedirect('topic_dev_role_changed', true);
      }
    });
    this.syncFollowerPollTimer();
  }

  stop(): void {
    this.started = false;
    this.unsubRefresh?.();
    this.unsubRefresh = null;
    this.unsubRoleChanged?.();
    this.unsubRoleChanged = null;
    this.clearFollowerPollTimer();
  }

  reset(): void {
    this.stop();
    this.coordinator = null;
    this.activeApiBaseUrl = '';
    this.probeInFlight = null;
    this.lastProbeAtMs = 0;
    this.documentHidden = false;
    this.redirecting = false;
    this.redirectNotice = null;
  }

  setDocumentHidden(hidden: boolean): void {
    this.documentHidden = hidden;
    if (hidden) {
      this.clearFollowerPollTimer();
      return;
    }
    this.syncFollowerPollTimer();
  }

  onForegroundResume(): void {
    this.documentHidden = false;
    if (!isControlOnlyHost()) return;
    this.syncFollowerPollTimer();
    if (this.isFollowerAttached) {
      void this.probeAndRedirect('foreground_resume', false);
    }
  }

  syncFollowerPollTimer(): void {
    const shouldPoll = this.started && this.isFollowerAttached && !this.documentHidden && !isDocumentHidden();
    if (!shouldPoll) {
      this.clearFollowerPollTimer();
      return;
    }
    if (this.pollTimer !== null) return;
    this.pollTimer = setInterval(() => {
      if (!this.isFollowerAttached || this.documentHidden || isDocumentHidden()) {
        this.clearFollowerPollTimer();
        return;
      }
      void this.probeAndRedirect('follower_poll', false);
    }, FOLLOWER_POLL_MS);
  }

  private clearFollowerPollTimer(): void {
    if (this.pollTimer !== null) {
      clearInterval(this.pollTimer);
      this.pollTimer = null;
    }
  }

  triggerUrgentRedirect(reason: string): Promise<boolean> {
    if (!isControlOnlyHost()) return Promise.resolve(false);
    return this.probeAndRedirect(reason, true);
  }

  private async discoverCandidates(): Promise<ProbeCandidate[]> {
    const curParsed = parseLanEndpoint(this.activeApiBaseUrl || getCoreEndpoints().apiBaseUrl);
    const curKey = curParsed ? endpointKey(curParsed.host, curParsed.port) : '';
    const seen = new Set<string>();
    const out: ProbeCandidate[] = [];
    const pushCand = (c: ProbeCandidate): void => {
      const k = endpointKey(c.host, c.port);
      if (!c.host || k === curKey || seen.has(k)) return;
      seen.add(k);
      out.push(c);
    };

    const st = clusterStore.status;
    // Source A: clusterStore.nodes primary addrLan (intentionally ignoring follower-reported online flag).
    for (const node of clusterStore.nodes) {
      if (node.deviceId !== st.primaryDeviceId && !node.isPrimary) continue;
      if (!node.addrLan) continue;
      const parsed = parseLanEndpoint(node.addrLan);
      if (!parsed) continue;
      pushCand({
        host: parsed.host,
        port: parsed.port,
        scheme: parsed.scheme,
        deviceId: node.deviceId || st.primaryDeviceId || 'primary',
        deviceName: node.name || st.primaryDeviceName || node.deviceId,
      });
    }

    // Source B: LAN /24 direct discovery (prioritize matching primaryDeviceId, then role=primary).
    try {
      const lan = await hostBridge.nativeDiscoverLan?.();
      const peers = Array.isArray(lan?.peers) ? [...lan.peers] : [];
      peers.sort((a, b) => {
        const aExact = st.primaryDeviceId && a.deviceId === st.primaryDeviceId ? 2 : 0;
        const bExact = st.primaryDeviceId && b.deviceId === st.primaryDeviceId ? 2 : 0;
        const aPri = a.role?.toLowerCase() === 'primary' ? 1 : 0;
        const bPri = b.role?.toLowerCase() === 'primary' ? 1 : 0;
        return bExact + bPri - (aExact + aPri);
      });
      for (const peer of peers) {
        const parsed = parseLanEndpoint(`${peer.host}:${peer.port || 41689}`);
        if (!parsed) continue;
        pushCand({
          host: parsed.host,
          port: parsed.port,
          scheme: parsed.scheme,
          deviceId: peer.deviceId || st.primaryDeviceId || 'lan_primary',
          deviceName: peer.deviceName || peer.deviceId || '主设备',
        });
      }
    } catch {
      // Ignore transient LAN discovery failure
    }
    return out;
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
      const candidates = await this.discoverCandidates();
      const fromDev = clusterStore.status.localDeviceId || 'follower';
      const minEpoch = clusterStore.status.epoch;

      for (const cand of candidates) {
        const probeStart = Date.now();
        const res = await probeClusterStatusOnEndpoint({
          host: cand.host,
          port: cand.port,
          scheme: cand.scheme,
          authToken,
          timeoutMs: 2500,
        });
        if (res.unauthorized) {
          clientDiagRing.record(
            'CLI_WS',
            3,
            'PRIMARY_REDIRECT_FAIL',
            {
              from_dev: fromDev,
              to_dev: cand.deviceId,
              rc: res.status || 401,
              err_name: 'HTTP_401',
              control_only: 1,
            },
            { coalesceKey: `${cand.deviceId}:401` },
          );
          routerStore.openPairGuide({
            host: cand.host,
            port: cand.port,
            deviceName: cand.deviceName,
          });
          return false;
        }
        if (!res.ok || res.role !== 'PRIMARY' || res.clusterEpoch < minEpoch) {
          const skipRc = !res.ok
            ? res.errorCode || -1
            : res.role !== 'PRIMARY'
              ? -209101
              : -209004;
          const skipName = !res.ok
            ? res.errorName || 'PROBE_FAIL'
            : res.role !== 'PRIMARY'
              ? 'NOT_PRIMARY'
              : 'STALE_EPOCH';
          clientDiagRing.record(
            'CLI_WS',
            4,
            'PRIMARY_REDIRECT_SKIP',
            {
              from_dev: fromDev,
              to_dev: cand.deviceId,
              rc: skipRc,
              err_name: skipName,
              control_only: 1,
            },
            { coalesceKey: `${cand.deviceId}:${skipRc}` },
          );
          continue;
        }

        const apiBaseUrl = `${cand.scheme}://${cand.host}:${cand.port}`;
        const wsUrl = buildWsUrl(cand.scheme, cand.host, cand.port);
        const switched = await this.switchControlHostEndpoint(
          {
            apiBaseUrl,
            wsUrl,
            authToken,
            primaryDeviceId: res.primaryDeviceId || res.localDeviceId || cand.deviceId,
            primaryDeviceName: cand.deviceName,
          },
          {
            source: 'auto',
            forceHostSwitch: true,
            fromDeviceId: fromDev,
            mode: reason,
          },
        );
        if (switched) {
          const durMs = Math.max(0, Date.now() - probeStart);
          clientDiagRing.record('CLI_WS', 6, 'PROXY_FAILOVER', {
            from_dev: fromDev,
            to_dev: res.primaryDeviceId || cand.deviceId,
            mode: reason,
            ms: durMs,
            control_only: 1,
            failover: 1,
          });
          return true;
        }
      }
      return false;
    })();

    this.probeInFlight = task;
    try {
      return await task;
    } finally {
      if (this.probeInFlight === task) this.probeInFlight = null;
    }
  }

  private captureSwitchSnapshot(): HostSwitchSnapshot {
    const prevProj = routerStore.projId > 0 ? workspaceStore.getProject(routerStore.projId) : undefined;
    const prevBot =
      routerStore.selectedBotId > 0 ? workspaceStore.getBot(routerStore.selectedBotId) : undefined;
    const prevConv =
      routerStore.convId > 0
        ? chatStore.conversations.find((c) => c.id === routerStore.convId)
        : undefined;
    const prevConvId = routerStore.convId;
    const prevDraft = prevConvId > 0 ? draftsStore.get(prevConvId) : null;
    const hasDraft = Boolean(
      prevDraft &&
        (prevDraft.text ||
          prevDraft.attachments.length > 0 ||
          prevDraft.replyTo ||
          (prevDraft.quotes && prevDraft.quotes.length > 0)),
    );
    if (prevConvId > 0 && hasDraft) {
      draftsStore.clear(prevConvId);
    }
    return {
      projUid: prevProj?.projUid ?? '',
      projName: prevProj?.name ?? '',
      botUid: prevBot?.botUid ?? '',
      botName: prevBot?.name ?? '',
      convUid: prevConv?.convUid ?? '',
      convTitle: prevConv?.title ?? '',
      isGroup: prevConv?.isGroup === true,
      draft: hasDraft ? prevDraft : null,
    };
  }

  private clearLocalHostCaches(): void {
    routerStore.projId = 0;
    routerStore.selectedBotId = 0;
    routerStore.convId = 0;
    chatStore.resetForHostSwitch();
    streamStore.resetForHostSwitch();
    presenceStore.clearLocalClearedOnReconnect();
    presenceStore.byBot = {};
    resetHostServerClock();
    workspaceStore.resetSyncState();
    tasksStore.resetForHostSwitch();
    todosStore.resetForHostSwitch();
  }

  private async remapAfterSwitch(snap: HostSwitchSnapshot): Promise<void> {
    const projects = workspaceStore.projects;
    const newProj =
      (snap.projUid ? projects.find((p) => p.projUid === snap.projUid) : undefined) ??
      (snap.projName ? projects.find((p) => p.name === snap.projName) : undefined) ??
      projects.find((p) => !p.archived) ??
      projects[0];
    if (!newProj) return;
    routerStore.projId = newProj.id;

    const convs = await chatStore.loadConversations(newProj.id).catch(() => []);
    const projBots = workspaceStore.botsByProject(newProj.id, true);
    const newBot =
      (snap.botUid ? projBots.find((b) => b.botUid === snap.botUid) : undefined) ??
      (snap.botName ? projBots.find((b) => b.name === snap.botName) : undefined) ??
      projBots[0];
    if (newBot) routerStore.selectedBotId = newBot.id;

    let newConv = snap.convUid ? convs.find((c) => c.convUid === snap.convUid) : undefined;
    if (!newConv) {
      if (snap.isGroup && snap.convTitle) {
        newConv = convs.find((c) => c.isGroup && c.title === snap.convTitle);
      } else if (newBot) {
        newConv =
          (newBot.dmConvId ? convs.find((c) => c.id === newBot.dmConvId && isStrictDmHumanConv(c, newProj.id, newBot.id)) : undefined) ??
          convs.find((c) => isStrictDmHumanConv(c, newProj.id, newBot.id));
      }
      if (!newConv) {
        newConv = convs.find((c) => !c.dissolved) ?? convs[0];
      }
    }

    if (newConv && newConv.id > 0) {
      routerStore.convId = newConv.id;
      if (snap.draft) {
        draftsStore.restoreMigratedDraft(newConv.id, snap.draft);
      }
      void chatStore.loadHistory(newConv.id).catch(() => {});
    }
    const resumeTargetId = routerStore.activePane === 'home' ? undefined : newConv?.id;
    void streamStore
      .resumeActiveStreams(resumeTargetId, { backgroundOnly: routerStore.activePane !== 'chat' })
      .catch(() => {});
  }

  async switchControlHostEndpoint(
    nextCreds: SwitchControlHostCredentials,
    opts?: SwitchControlHostOptions,
  ): Promise<boolean> {
    if (!nextCreds.apiBaseUrl || !nextCreds.authToken) return false;
    const prevBase = this.activeApiBaseUrl || getCoreEndpoints().apiBaseUrl;
    const hostChanged =
      opts?.forceHostSwitch === true ||
      (prevBase !== '' && normalizeBaseUrl(prevBase) !== normalizeBaseUrl(nextCreds.apiBaseUrl));

    this.redirecting = true;
    try {
      const snap = hostChanged ? this.captureSwitchSnapshot() : null;
      if (hostChanged) {
        this.clearLocalHostCaches();
      }
      await persistControlPrimaryCredentials(nextCreds);
      this.activeApiBaseUrl = nextCreds.apiBaseUrl;
      rpcClient.reconnectNow({
        apiBaseUrl: nextCreds.apiBaseUrl,
        wsUrl: nextCreds.wsUrl,
        authToken: nextCreds.authToken,
      });
      if (this.coordinator) {
        await this.coordinator.bootstrapCoreData();
      }
      if (snap) {
        await this.remapAfterSwitch(snap);
      }
      if (opts?.source === 'auto') {
        const name = nextCreds.primaryDeviceName || clusterStore.status.primaryDeviceName || '主设备';
        this.redirectNotice = `已自动切回主设备 ${name}，请点击发送`;
      } else {
        this.redirectNotice = null;
      }
      this.syncFollowerPollTimer();
      return true;
    } catch {
      clientDiagRing.record(
        'CLI_WS',
        3,
        'PRIMARY_REDIRECT_FAIL',
        {
          from_dev: opts?.fromDeviceId || clusterStore.status.localDeviceId || 'follower',
          to_dev: nextCreds.primaryDeviceId || 'primary',
          rc: -1,
          err_name: 'SWITCH_FAILED',
          control_only: 1,
        },
        { coalesceKey: `${nextCreds.primaryDeviceId || 'primary'}:switch` },
      );
      return false;
    } finally {
      this.redirecting = false;
    }
  }
}

export const controlPrimaryRedirector = new ControlPrimaryRedirector();
