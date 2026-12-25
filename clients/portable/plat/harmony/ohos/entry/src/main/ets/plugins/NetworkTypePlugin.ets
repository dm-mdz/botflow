import {
  FlutterPlugin,
  FlutterPluginBinding,
  MethodCall,
  MethodCallHandler,
  MethodChannel,
  MethodResult,
} from '@ohos/flutter_ohos';
import { connection } from '@kit.NetworkKit';

const CHANNEL_NAME: string = 'botflow.native/network_type';

/**
 * HarmonyOS NEXT network bearer detection bridge (`botflow.native/network_type`).
 *
 * Queries `@kit.NetworkKit` `connection.getDefaultNet` + `connection.getNetCapabilities`
 * and maps bearer types to `'wifi' | 'ethernet' | 'cellular' | 'none'` so Dart enforces
 * the `>5 MiB` cellular download confirmation guard.
 */
export default class NetworkTypePlugin implements FlutterPlugin, MethodCallHandler {
  private channel: MethodChannel | null = null;

  getUniqueClassName(): string {
    return 'NetworkTypePlugin';
  }

  onAttachedToEngine(binding: FlutterPluginBinding): void {
    this.channel = new MethodChannel(binding.getBinaryMessenger(), CHANNEL_NAME);
    this.channel.setMethodCallHandler(this);
  }

  onDetachedFromEngine(_binding: FlutterPluginBinding): void {
    if (this.channel !== null) {
      this.channel.setMethodCallHandler(null);
      this.channel = null;
    }
  }

  onMethodCall(call: MethodCall, result: MethodResult): void {
    if (call.method === 'getNetworkType') {
      this.detectNetworkType().then((netType: string) => {
        result.success(netType);
      }).catch(() => {
        result.success('none');
      });
      return;
    }
    result.notImplemented();
  }

  private async detectNetworkType(): Promise<string> {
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
      if (bearers.length === 0) {
        return 'none';
      }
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
}
