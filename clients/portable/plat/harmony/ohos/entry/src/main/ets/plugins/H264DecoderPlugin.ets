import {
  FlutterPlugin,
  FlutterPluginBinding,
  MethodCall,
  MethodCallHandler,
  MethodChannel,
  MethodResult,
  SurfaceTextureEntry,
  TextureRegistry,
} from '@ohos/flutter_ohos';
import h264Napi from 'libh264_ohos_napi.so';

const CHANNEL_NAME: string = 'botflow.native/h264_decoder';
const MAX_CONSECUTIVE_ERRORS: number = 3;
const ERR_INIT_FAILED: string = 'ERR_H264_INIT';
const ERR_INVALID_ARGS: string = 'ERR_INVALID_ARGS';

/**
 * HarmonyOS NEXT hardware H.264 decoder bridge (`botflow.native/h264_decoder`).
 *
 * Registers an external SurfaceTexture via Flutter `TextureRegistry`, hands the
 * `surfaceId` to `libh264_ohos_napi.so` (`@kit.AVCodecKit` `OH_VideoDecoder`),
 * and reports `false` when hardware decode fails (or reaches 3 consecutive errors)
 * so Dart `H264DecoderChannel` seamlessly falls back to JPEG (0x01) frames.
 */
export default class H264DecoderPlugin implements FlutterPlugin, MethodCallHandler {
  private channel: MethodChannel | null = null;
  private textureRegistry: TextureRegistry | null = null;
  private textureEntry: SurfaceTextureEntry | null = null;
  private textureId: number = -1;
  private initialized: boolean = false;
  private consecutiveErrors: number = 0;

  getUniqueClassName(): string {
    return 'H264DecoderPlugin';
  }

  onAttachedToEngine(binding: FlutterPluginBinding): void {
    this.textureRegistry = binding.getTextureRegistry();
    this.channel = new MethodChannel(binding.getBinaryMessenger(), CHANNEL_NAME);
    this.channel.setMethodCallHandler(this);
  }

  onDetachedFromEngine(_binding: FlutterPluginBinding): void {
    this.releaseInternal();
    if (this.channel !== null) {
      this.channel.setMethodCallHandler(null);
      this.channel = null;
    }
    this.textureRegistry = null;
  }

  onMethodCall(call: MethodCall, result: MethodResult): void {
    switch (call.method) {
      case 'init':
        this.handleInit(call, result);
        break;
      case 'decodeFrame':
        this.handleDecodeFrame(call, result);
        break;
      case 'flush':
        this.handleFlush(result);
        break;
      case 'release':
        this.releaseInternal();
        result.success(null);
        break;
      default:
        result.notImplemented();
        break;
    }
  }

  private handleInit(call: MethodCall, result: MethodResult): void {
    const registry = this.textureRegistry;
    if (registry === null) {
      result.error(ERR_INIT_FAILED, 'TextureRegistry 不可用', null);
      return;
    }

    const width = Number(call.argument('width') ?? 0);
    const height = Number(call.argument('height') ?? 0);
    const sps = this.asUint8Array(call.argument('sps'));
    const pps = this.asUint8Array(call.argument('pps'));
    if (width <= 0 || height <= 0 || sps === null || pps === null) {
      result.error(ERR_INVALID_ARGS, '缺少有效的视频宽高或 SPS/PPS 参数', null);
      return;
    }

    this.releaseInternal();

    try {
      const tid: number = registry.getTextureId();
      const entry: SurfaceTextureEntry = registry.registerTexture(tid);
      const surfaceIdBigInt: number | bigint = entry.getSurfaceId();
      const surfaceIdStr: string = surfaceIdBigInt.toString();

      const ok: boolean = h264Napi.init(surfaceIdStr, width, height, sps, pps);
      if (!ok) {
        registry.unregisterTexture(tid);
        result.error(ERR_INIT_FAILED, 'AVCodec H.264 硬件解码器初始化失败', null);
        return;
      }

      this.textureEntry = entry;
      this.textureId = tid;
      this.initialized = true;
      this.consecutiveErrors = 0;
      const payload: Record<string, number> = {
        'textureId': tid,
      };
      result.success(payload);
    } catch (err) {
      this.releaseInternal();
      result.error(ERR_INIT_FAILED, `H.264 解码初始化异常: ${String(err)}`, null);
    }
  }

  private handleDecodeFrame(call: MethodCall, result: MethodResult): void {
    if (!this.initialized) {
      result.success(false);
      return;
    }
    const nalu = this.asUint8Array(call.argument('nalu'));
    const ptsUs = Number(call.argument('ptsUs') ?? 0);
    const seq = Number(call.argument('seq') ?? 0);
    if (nalu === null || nalu.byteLength === 0) {
      this.recordDecodeFailure();
      result.success(false);
      return;
    }

    try {
      const ok: boolean = h264Napi.decodeFrame(nalu, ptsUs, seq);
      if (ok) {
        this.consecutiveErrors = 0;
        result.success(true);
        return;
      }
      this.recordDecodeFailure();
      result.success(false);
    } catch (_err) {
      this.recordDecodeFailure();
      result.success(false);
    }
  }

  private handleFlush(result: MethodResult): void {
    if (this.initialized) {
      try {
        h264Napi.flush();
      } catch (_err) {
        // Ignore flush failure during decoder teardown or reset.
      }
    }
    this.consecutiveErrors = 0;
    result.success(null);
  }

  private recordDecodeFailure(): void {
    this.consecutiveErrors += 1;
    if (this.consecutiveErrors >= MAX_CONSECUTIVE_ERRORS) {
      // Tear down failing hardware decoder so Dart cleanly stays on JPEG fallback.
      this.releaseInternal();
    }
  }

  private releaseInternal(): void {
    if (this.initialized) {
      try {
        h264Napi.release();
      } catch (_err) {
        // Ignore native cleanup errors.
      }
    }
    this.initialized = false;
    this.consecutiveErrors = 0;

    if (this.textureId >= 0 && this.textureRegistry !== null) {
      try {
        this.textureRegistry.unregisterTexture(this.textureId);
      } catch (_err) {
        // Ignore unregister failure during engine shutdown.
      }
    }
    if (this.textureEntry !== null) {
      try {
        this.textureEntry.release();
      } catch (_err) {
        // Ignore entry release errors.
      }
      this.textureEntry = null;
    }
    this.textureId = -1;
  }

  private asUint8Array(raw: Object | null | undefined): Uint8Array | null {
    if (raw instanceof Uint8Array) {
      return raw;
    }
    if (raw instanceof ArrayBuffer) {
      return new Uint8Array(raw);
    }
    if (Array.isArray(raw)) {
      const arr = raw as Array<number>;
      const out = new Uint8Array(arr.length);
      for (let i = 0; i < arr.length; i += 1) {
        out[i] = arr[i] & 0xff;
      }
      return out;
    }
    return null;
  }
}
