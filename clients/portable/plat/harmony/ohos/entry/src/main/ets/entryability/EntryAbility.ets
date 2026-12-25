import { FlutterAbility, FlutterEngine } from '@ohos/flutter_ohos';
import { window } from '@kit.ArkUI';
import QrScannerPlugin from '../plugins/QrScannerPlugin';
import H264DecoderPlugin from '../plugins/H264DecoderPlugin';
import LifecyclePrivacyPlugin from '../plugins/LifecyclePrivacyPlugin';
import SecureStoragePlugin from '../plugins/SecureStoragePlugin';
import NetworkTypePlugin from '../plugins/NetworkTypePlugin';

/**
 * BotFlow HarmonyOS NEXT entry ability (supports both phone and tablet form factors).
 *
 * Strictly operates as a pure portable controller (`role_tier = 1`):
 * registers all 5 unified native bridge plugins and wires `windowStageEvent`
 * directly into `LifecyclePrivacyPlugin` for privacy blur and `<100ms` background kill grace.
 */
export default class EntryAbility extends FlutterAbility {
  private readonly qrScannerPlugin: QrScannerPlugin = new QrScannerPlugin();
  private readonly h264DecoderPlugin: H264DecoderPlugin = new H264DecoderPlugin();
  private readonly lifecyclePrivacyPlugin: LifecyclePrivacyPlugin = new LifecyclePrivacyPlugin();
  private readonly secureStoragePlugin: SecureStoragePlugin = new SecureStoragePlugin();
  private readonly networkTypePlugin: NetworkTypePlugin = new NetworkTypePlugin();

  configureFlutterEngine(flutterEngine: FlutterEngine): void {
    super.configureFlutterEngine(flutterEngine);
    this.addPlugin(this.qrScannerPlugin);
    this.addPlugin(this.h264DecoderPlugin);
    this.addPlugin(this.lifecyclePrivacyPlugin);
    this.addPlugin(this.secureStoragePlugin);
    this.addPlugin(this.networkTypePlugin);
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    super.onWindowStageCreate(windowStage);
    this.lifecyclePrivacyPlugin.attachWindowStage(windowStage);
  }

  onWindowStageDestroy(): void {
    this.lifecyclePrivacyPlugin.detachWindowStage();
    super.onWindowStageDestroy();
  }
}
