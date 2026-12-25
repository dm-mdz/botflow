import {
  AbilityAware,
  AbilityPluginBinding,
  FlutterPlugin,
  FlutterPluginBinding,
  MethodCall,
  MethodCallHandler,
  MethodChannel,
  MethodResult,
} from '@ohos/flutter_ohos';
import { abilityAccessCtrl, bundleManager, common, Permissions } from '@kit.AbilityKit';
import { scanBarcode, scanCore } from '@kit.ScanKit';
import { BusinessError } from '@kit.BasicServicesKit';

const CHANNEL_NAME: string = 'botflow.native/qr_scanner';
const CAMERA_PERMISSION: Permissions = 'ohos.permission.CAMERA';
const ERR_PERM_DENIED: string = 'ERR_PERM_DENIED';
const ERR_SCAN_FAILED: string = 'ERR_SCAN_FAILED';
const ERR_NO_ABILITY: string = 'ERR_NO_ABILITY';
const SCAN_CANCELED_CODE: number = 1000500002;

/**
 * HarmonyOS NEXT QR scanner bridge (`botflow.native/qr_scanner`).
 *
 * Pure controller endpoint (`role_tier = 1`): acquires `ohos.permission.CAMERA`
 * via `abilityAccessCtrl`, invokes `@kit.ScanKit` `scanBarcode.startScanForResult`,
 * and returns the raw QR payload string to Dart `QrScannerChannel.parseAndValidate`
 * for unified signature and 300s expiry verification.
 */
export default class QrScannerPlugin implements FlutterPlugin, MethodCallHandler, AbilityAware {
  private channel: MethodChannel | null = null;
  private abilityContext: common.UIAbilityContext | null = null;
  private scanning: boolean = false;

  getUniqueClassName(): string {
    return 'QrScannerPlugin';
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
    this.scanning = false;
  }

  onAttachedToAbility(binding: AbilityPluginBinding): void {
    this.abilityContext = binding.getAbility().context;
  }

  onDetachedFromAbility(): void {
    this.abilityContext = null;
  }

  onMethodCall(call: MethodCall, result: MethodResult): void {
    if (call.method === 'scanQrCode') {
      this.handleScanQrCode(result);
      return;
    }
    result.notImplemented();
  }

  private async handleScanQrCode(result: MethodResult): Promise<void> {
    const context = this.abilityContext;
    if (context === null) {
      result.error(ERR_NO_ABILITY, '当前无可用 UIAbility 上下文', null);
      return;
    }
    if (this.scanning) {
      result.success(null);
      return;
    }
    this.scanning = true;
    try {
      const granted = await this.ensureCameraPermission(context);
      if (!granted) {
        result.error(ERR_PERM_DENIED, '未授予相机权限', null);
        return;
      }

      const options: scanBarcode.ScanOptions = {
        scanTypes: [scanCore.ScanType.QR_CODE],
        enableMultiMode: false,
        enableAlbum: true,
      };

      const scanResult: scanBarcode.ScanResult = await scanBarcode.startScanForResult(context, options);
      const rawValue: string = (scanResult?.originalValue ?? '').trim();
      if (rawValue.length === 0) {
        result.success(null);
        return;
      }
      result.success(rawValue);
    } catch (err) {
      const bizErr = err as BusinessError;
      const code: number = bizErr?.code ?? -1;
      if (code === SCAN_CANCELED_CODE || code === scanCore.ScanErrorCode.SCAN_SERVICE_CANCELED) {
        result.success(null);
        return;
      }
      result.error(ERR_SCAN_FAILED, `扫码失败 (${code}): ${bizErr?.message ?? 'unknown'}`, null);
    } finally {
      this.scanning = false;
    }
  }

  private async ensureCameraPermission(context: common.UIAbilityContext): Promise<boolean> {
    const atManager = abilityAccessCtrl.createAtManager();
    let tokenId: number = 0;
    try {
      const bundleInfo = await bundleManager.getBundleInfoForSelf(
        bundleManager.BundleFlag.GET_BUNDLE_INFO_WITH_APPLICATION
      );
      tokenId = bundleInfo.appInfo.accessTokenId;
    } catch (_err) {
      return false;
    }

    const status = atManager.checkAccessTokenSync(tokenId, CAMERA_PERMISSION);
    if (status === abilityAccessCtrl.GrantStatus.PERMISSION_GRANTED) {
      return true;
    }

    try {
      const reqResult = await atManager.requestPermissionsFromUser(context, [CAMERA_PERMISSION]);
      const grantResults: Array<number> = reqResult?.authResults ?? [];
      return (
        grantResults.length > 0 &&
        grantResults[0] === abilityAccessCtrl.GrantStatus.PERMISSION_GRANTED
      );
    } catch (_err) {
      return false;
    }
  }
}
