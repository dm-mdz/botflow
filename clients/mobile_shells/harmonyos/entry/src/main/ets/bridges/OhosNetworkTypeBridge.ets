import { connection } from '@kit.NetworkKit';

/**
 * HarmonyOS NEXT network bearer detection & live change monitoring bridge (`system.networkType`).
 */
export class OhosNetworkTypeBridge {
  private netConn: connection.NetConnection | null = null;

  async detectNetworkType(): Promise<string> {
    try {
      const hasDefault = await connection.hasDefaultNet();
      if (!hasDefault) {
        return 'none';
      }
      const netHandle: connection.NetHandle = await connection.getDefaultNet();
      if (netHandle.netId === 0) {
        return 'none';
      }
      const capabilities: connection.NetCapabilities = await connection.getNetCapabilities(netHandle);
      const bearers: Array<connection.NetBearType> = capabilities.bearerTypes ?? [];
      if (bearers.includes(connection.NetBearType.BEARER_WIFI)) {
        return 'wifi';
      }
      if (bearers.includes(connection.NetBearType.BEARER_ETHERNET)) {
        return 'ethernet';
      }
      if (bearers.includes(connection.NetBearType.BEARER_CELLULAR)) {
        return 'cellular';
      }
      return 'none';
    } catch (_err) {
      return 'none';
    }
  }

  startMonitoring(onChange: (netType: string) => void): void {
    this.stopMonitoring();
    try {
      const conn = connection.createNetConnection();
      const push = () => {
        void this.detectNetworkType().then((t: string) => onChange(t));
      };
      conn.on('netAvailable', () => push());
      conn.on('netLost', () => push());
      conn.on('netCapabilitiesChange', () => push());
      conn.register(() => {});
      this.netConn = conn;
    } catch (_err) {
      this.netConn = null;
    }
  }

  stopMonitoring(): void {
    if (this.netConn !== null) {
      try {
        this.netConn.unregister(() => {});
      } catch (_err) {}
      this.netConn = null;
    }
  }
}
