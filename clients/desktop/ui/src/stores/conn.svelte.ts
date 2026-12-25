import { clientDiagRing, extractDiagErr } from '../lib/client-diag-ring';
import { rpcClient } from '../rpc/client';
import { formatRpcError } from '../rpc/error-format';
import { hasHostCoreRestart, hostBridge, type CoreRuntimeState } from '../rpc/host_bridge';

export type ConnStatus = 'connected' | 'reconnecting' | 'offline';

class ConnStore {
  status = $state<ConnStatus>('offline');
  coreState = $state<CoreRuntimeState>('running');
  rttMs = $state<number>(0);
  reconnectCount = $state<number>(0);
  bannerMessage = $state<string | null>(null);
  restartingCore = $state<boolean>(false);
  coreRestartError = $state<string | null>(null);
  private unsub: (() => void) | null = null;

  get hasCoreRestart(): boolean {
    return hasHostCoreRestart();
  }

  init(): void {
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

  dismissBanner(): void {
    this.bannerMessage = null;
  }
}

export const connStore = new ConnStore();
