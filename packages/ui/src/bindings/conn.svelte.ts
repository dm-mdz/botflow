import { onRuntimeCoreCredentialsChange } from '@botflow/core/transport';
import { clientDiagRing, extractDiagErr } from '../lib/client_diag_ring';
import { rpcClient } from '../rpc/client';
import { formatRpcError } from '../rpc/error_format';
import { hasHostCoreRestart, hostBridge, type CoreRuntimeState } from '../rpc/host_bridge';

export type ConnStatus = 'connected' | 'reconnecting' | 'offline';
export const CONN_OFFLINE_STALE_MS = 30_000;

class ConnStore {
  private _status = $state<ConnStatus>('offline');
  offlineStale = $state<boolean>(false);
  connectedTransitions = $state<number>(0);
  coreState = $state<CoreRuntimeState>('running');
  rttMs = $state<number>(0);
  reconnectCount = $state<number>(0);
  bannerMessage = $state<string | null>(null);
  restartingCore = $state<boolean>(false);
  coreRestartError = $state<string | null>(null);
  credentialsRevision = $state<number>(0);
  private unsub: (() => void) | null = null;
  private offlineStaleTimer: ReturnType<typeof setTimeout> | null = null;

  constructor() {
    onRuntimeCoreCredentialsChange(() => {
      this.credentialsRevision += 1;
    });
  }

  get status(): ConnStatus { return this._status; }

  private setOfflineStaleDom(stale: boolean): void {
    this.offlineStale = stale;
    if (typeof document !== 'undefined') document.documentElement.classList.toggle('bf-conn-offline-stale', stale);
    if (typeof window !== 'undefined') window.dispatchEvent(new Event('bf-conn-offline-stale-change'));
  }

  private syncOfflineStale(status: ConnStatus): void {
    if (status === 'connected') {
      if (this.offlineStaleTimer !== null) clearTimeout(this.offlineStaleTimer);
      this.offlineStaleTimer = null;
      return this.setOfflineStaleDom(false);
    }
    if (this.offlineStale || this.offlineStaleTimer !== null) return;
    this.offlineStaleTimer = setTimeout(() => {
      this.offlineStaleTimer = null;
      if (this._status !== 'connected') this.setOfflineStaleDom(true);
    }, CONN_OFFLINE_STALE_MS);
  }

  set status(next: ConnStatus) {
    const prev = this._status;
    this._status = next;
    this.syncOfflineStale(next);
    if (next === 'connected' && prev !== 'connected') this.connectedTransitions += 1;
  }

  notifyCredentialsChanged(): void { this.credentialsRevision += 1; }
  get hasCoreRestart(): boolean { return hasHostCoreRestart(); }

  init(): void {
    this.syncOfflineStale(this._status);
    if (this.unsub) return;
    this.unsub = rpcClient.onConnState((next, rtt) => {
      this.status = next;
      if (typeof rtt === 'number') this.rttMs = rtt;
      if (next === 'reconnecting') {
        this.reconnectCount += 1;
        if (this.coreState !== 'restarting' && this.coreState !== 'tripped') {
          this.bannerMessage = `核心服务重连中（第 ${this.reconnectCount} 次）…`;
        }
      } else if (next === 'connected') {
        this.reconnectCount = 0;
        this.coreRestartError = null;
        if (this.coreState === 'running' || this.coreState === 'starting') {
          this.bannerMessage = null;
        }
      } else if (this.coreState !== 'restarting' && this.coreState !== 'tripped') {
        this.bannerMessage = '与本地核心服务断开连接';
      }
    });
  }

  setCoreState(next: CoreRuntimeState): void {
    this.coreState = next;
    if (next === 'restarting') {
      this.coreRestartError = null;
      this.bannerMessage = '核心服务自动重启中…';
    } else if (next === 'tripped') {
      this.bannerMessage = '核心服务异常熔断';
    } else if (next === 'running') {
      this.coreRestartError = null;
      if (this.status === 'connected') {
        this.bannerMessage = null;
      }
    } else if (next === 'stopped') {
      this.bannerMessage = '与本地核心服务断开连接';
    }
  }

  reconnectNow(): void {
    this.coreRestartError = null;
    rpcClient.reconnectNow();
  }

  async restartCore(): Promise<boolean> {
    if (this.restartingCore) return false;
    this.restartingCore = true;
    this.coreRestartError = null;
    try {
      const res = await hostBridge.coreRestart?.();
      if (!res || !res.ok) {
        clientDiagRing.record('CLI_IPC', 3, 'CORE_RESTART', { hit: 0, err_name: 'RESTART_FAILED' });
        this.coreRestartError = formatRpcError(
          res?.error ?? '重启核心服务失败，请稍后重试',
          '重启核心服务失败，请稍后重试',
        );
        return false;
      }
      clientDiagRing.record('CLI_IPC', 6, 'CORE_RESTART', { hit: 1 });
      return true;
    } catch (err) {
      const { err_name } = extractDiagErr(err, 'RESTART_ERR');
      clientDiagRing.record('CLI_IPC', 3, 'CORE_RESTART', { hit: 0, err_name });
      this.coreRestartError = formatRpcError(err, '重启核心服务失败，请稍后重试');
      return false;
    } finally {
      this.restartingCore = false;
    }
  }

  async checkPing(): Promise<number> {
    try {
      const rtt = await rpcClient.ping();
      this.rttMs = rtt;
      this.status = 'connected';
      this.bannerMessage = null;
      return rtt;
    } catch {
      this.status = 'reconnecting';
      return -1;
    }
  }

  dismissBanner(): void { this.bannerMessage = null; }

  dispose(): void {
    this.unsub?.();
    this.unsub = null;
    this.syncOfflineStale('connected');
  }
}

export const connStore = new ConnStore();
