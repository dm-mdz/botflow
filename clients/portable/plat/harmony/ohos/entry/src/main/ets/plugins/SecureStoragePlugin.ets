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
import { common } from '@kit.AbilityKit';
import { huks } from '@kit.UniversalKeystoreKit';
import { cryptoFramework } from '@kit.CryptoArchitectureKit';
import { preferences } from '@kit.ArkData';
import { util } from '@kit.ArkTS';
import { BusinessError } from '@kit.BasicServicesKit';

const CHANNEL_NAME: string = 'botflow.native/secure_storage';
const MASTER_KEY_ALIAS: string = 'botflow_master_aes256';
const PREFS_STORE_NAME: string = 'botflow_secure_vault_v3';
const RECORD_VERSION: number = 0x01;
const NONCE_BYTES: number = 12;
const GCM_TAG_BYTES: number = 16;
const ERR_STORAGE_IO: string = 'ERR_SECURE_STORAGE';
const ERR_INVALID_ARGS: string = 'ERR_INVALID_ARGS';

function zeroizeBuffer(buf: Uint8Array | null | undefined): void {
  if (buf !== null && buf !== undefined) {
    buf.fill(0);
  }
}

function encodeUtf8(text: string): Uint8Array {
  const encoder = new util.TextEncoder();
  return encoder.encodeInto(text);
}

/**
 * HarmonyOS NEXT HUKS hardware-backed secure storage bridge (`botflow.native/secure_storage`).
 *
 * Uses `@kit.UniversalKeystoreKit` (`huks.generateKeyItem`) to provision a non-exportable
 * TEE AES-256-GCM master key (`botflow_master_aes256`). Every `put()` encrypts with a fresh
 * 12-byte hardware CSPRNG nonce + 16-byte GCM authentication tag bound to per-key AAD and
 * persists only ciphertext into private Preferences. Temporary plaintext `Uint8Array`
 * buffers are deterministically zeroed in `finally` blocks.
 */
export default class SecureStoragePlugin implements FlutterPlugin, MethodCallHandler, AbilityAware {
  private channel: MethodChannel | null = null;
  private context: common.Context | null = null;
  private prefs: preferences.Preferences | null = null;
  private base64Helper: util.Base64Helper = new util.Base64Helper();
  private keyReady: boolean = false;

  getUniqueClassName(): string {
    return 'SecureStoragePlugin';
  }

  onAttachedToEngine(binding: FlutterPluginBinding): void {
    this.context = binding.getApplicationContext();
    this.channel = new MethodChannel(binding.getBinaryMessenger(), CHANNEL_NAME);
    this.channel.setMethodCallHandler(this);
  }

  onDetachedFromEngine(_binding: FlutterPluginBinding): void {
    if (this.channel !== null) {
      this.channel.setMethodCallHandler(null);
      this.channel = null;
    }
    this.prefs = null;
    this.context = null;
  }

  onAttachedToAbility(binding: AbilityPluginBinding): void {
    this.context = binding.getAbility().context;
  }

  onDetachedFromAbility(): void {
    // Keep application context if still attached to engine.
  }

  onMethodCall(call: MethodCall, result: MethodResult): void {
    switch (call.method) {
      case 'put':
        this.handlePut(call, result);
        break;
      case 'get':
        this.handleGet(call, result);
        break;
      case 'delete':
        this.handleDelete(call, result);
        break;
      case 'contains':
        this.handleContains(call, result);
        break;
      default:
        result.notImplemented();
        break;
    }
  }

  private async getStore(): Promise<preferences.Preferences> {
    if (this.prefs !== null) {
      return this.prefs;
    }
    if (this.context === null) {
      throw new Error('Context unavailable for secure storage');
    }
    const opts: preferences.Options = { name: PREFS_STORE_NAME };
    this.prefs = await preferences.getPreferences(this.context, opts);
    return this.prefs;
  }

  private async ensureMasterKey(): Promise<void> {
    if (this.keyReady) {
      return;
    }
    const checkOptions: huks.HuksOptions = { properties: [] };
    let exists: boolean = false;
    try {
      exists = await huks.isKeyItemExist(MASTER_KEY_ALIAS, checkOptions);
    } catch (_err) {
      exists = false;
    }

    if (!exists) {
      const genProperties: Array<huks.HuksParam> = [
        {
          tag: huks.HuksTag.HUKS_TAG_ALGORITHM,
          value: huks.HuksKeyAlg.HUKS_ALG_AES,
        },
        {
          tag: huks.HuksTag.HUKS_TAG_KEY_SIZE,
          value: huks.HuksKeySize.HUKS_AES_KEY_SIZE_256,
        },
        {
          tag: huks.HuksTag.HUKS_TAG_PURPOSE,
          value:
            huks.HuksKeyPurpose.HUKS_KEY_PURPOSE_ENCRYPT |
            huks.HuksKeyPurpose.HUKS_KEY_PURPOSE_DECRYPT,
        },
        {
          tag: huks.HuksTag.HUKS_TAG_BLOCK_MODE,
          value: huks.HuksCipherMode.HUKS_MODE_GCM,
        },
        {
          tag: huks.HuksTag.HUKS_TAG_PADDING,
          value: huks.HuksKeyPadding.HUKS_PADDING_NONE,
        },
        {
          tag: huks.HuksTag.HUKS_TAG_KEY_GENERATE_TYPE,
          value: huks.HuksKeyGenerateType.HUKS_KEY_GENERATE_TYPE_DEFAULT,
        },
      ];
      const genOptions: huks.HuksOptions = { properties: genProperties };
      await huks.generateKeyItem(MASTER_KEY_ALIAS, genOptions);
    }
    this.keyReady = true;
  }

  private async generateNonce(): Promise<Uint8Array> {
    const rand = cryptoFramework.createRandom();
    const blob = await rand.generateRandom(NONCE_BYTES);
    return new Uint8Array(blob.data);
  }

  private buildAad(key: string): Uint8Array {
    return encodeUtf8(`botflow.huks.v3:${key}`);
  }

  private async encryptAesGcm(key: string, plaintext: Uint8Array): Promise<Uint8Array> {
    await this.ensureMasterKey();
    const nonce = await this.generateNonce();
    const aad = this.buildAad(key);

    const encProperties: Array<huks.HuksParam> = [
      { tag: huks.HuksTag.HUKS_TAG_ALGORITHM, value: huks.HuksKeyAlg.HUKS_ALG_AES },
      { tag: huks.HuksTag.HUKS_TAG_KEY_SIZE, value: huks.HuksKeySize.HUKS_AES_KEY_SIZE_256 },
      { tag: huks.HuksTag.HUKS_TAG_PURPOSE, value: huks.HuksKeyPurpose.HUKS_KEY_PURPOSE_ENCRYPT },
      { tag: huks.HuksTag.HUKS_TAG_BLOCK_MODE, value: huks.HuksCipherMode.HUKS_MODE_GCM },
      { tag: huks.HuksTag.HUKS_TAG_PADDING, value: huks.HuksKeyPadding.HUKS_PADDING_NONE },
      { tag: huks.HuksTag.HUKS_TAG_NONCE, value: nonce },
      { tag: huks.HuksTag.HUKS_TAG_ASSOCIATED_DATA, value: aad },
    ];

    let sessionHandle: number = -1;
    try {
      const initResult = await huks.initSession(MASTER_KEY_ALIAS, { properties: encProperties });
      sessionHandle = initResult.handle;

      const finishResult = await huks.finishSession(sessionHandle, {
        properties: encProperties,
        inData: plaintext,
      });
      sessionHandle = -1;

      const cipherAndTag: Uint8Array = finishResult.outData ?? new Uint8Array(0);
      if (cipherAndTag.byteLength < GCM_TAG_BYTES) {
        throw new Error('HUKS AES-GCM ciphertext shorter than 16B tag');
      }

      // Wire envelope: [version(1B) || nonce(12B) || ciphertext || tag(16B)]
      const envelope = new Uint8Array(1 + NONCE_BYTES + cipherAndTag.byteLength);
      envelope[0] = RECORD_VERSION;
      envelope.set(nonce, 1);
      envelope.set(cipherAndTag, 1 + NONCE_BYTES);
      return envelope;
    } catch (err) {
      if (sessionHandle >= 0) {
        try {
          await huks.abortSession(sessionHandle, { properties: encProperties });
        } catch (_abortErr) {
          // Ignore abort cleanup error.
        }
      }
      throw err;
    } finally {
      zeroizeBuffer(nonce);
      zeroizeBuffer(aad);
    }
  }

  private async decryptAesGcm(key: string, envelope: Uint8Array): Promise<Uint8Array> {
    if (envelope.byteLength < 1 + NONCE_BYTES + GCM_TAG_BYTES) {
      throw new Error('Corrupted secure storage envelope');
    }
    if (envelope[0] !== RECORD_VERSION) {
      throw new Error(`Unsupported secure storage version: ${envelope[0]}`);
    }

    await this.ensureMasterKey();
    const nonce = envelope.slice(1, 1 + NONCE_BYTES);
    const body = envelope.slice(1 + NONCE_BYTES);
    const cipherLen = body.byteLength - GCM_TAG_BYTES;
    const ciphertext = body.slice(0, cipherLen);
    const aeTag = body.slice(cipherLen);
    const aad = this.buildAad(key);

    const decProperties: Array<huks.HuksParam> = [
      { tag: huks.HuksTag.HUKS_TAG_ALGORITHM, value: huks.HuksKeyAlg.HUKS_ALG_AES },
      { tag: huks.HuksTag.HUKS_TAG_KEY_SIZE, value: huks.HuksKeySize.HUKS_AES_KEY_SIZE_256 },
      { tag: huks.HuksTag.HUKS_TAG_PURPOSE, value: huks.HuksKeyPurpose.HUKS_KEY_PURPOSE_DECRYPT },
      { tag: huks.HuksTag.HUKS_TAG_BLOCK_MODE, value: huks.HuksCipherMode.HUKS_MODE_GCM },
      { tag: huks.HuksTag.HUKS_TAG_PADDING, value: huks.HuksKeyPadding.HUKS_PADDING_NONE },
      { tag: huks.HuksTag.HUKS_TAG_NONCE, value: nonce },
      { tag: huks.HuksTag.HUKS_TAG_ASSOCIATED_DATA, value: aad },
      { tag: huks.HuksTag.HUKS_TAG_AE_TAG, value: aeTag },
    ];

    let sessionHandle: number = -1;
    let rawPlainOut: Uint8Array | undefined = undefined;
    try {
      const initResult = await huks.initSession(MASTER_KEY_ALIAS, { properties: decProperties });
      sessionHandle = initResult.handle;

      const finishResult = await huks.finishSession(sessionHandle, {
        properties: decProperties,
        inData: ciphertext,
      });
      sessionHandle = -1;

      rawPlainOut = finishResult.outData;
      return rawPlainOut !== undefined ? new Uint8Array(rawPlainOut) : new Uint8Array(0);
    } catch (err) {
      if (sessionHandle >= 0) {
        try {
          await huks.abortSession(sessionHandle, { properties: decProperties });
        } catch (_abortErr) {
          // Ignore abort cleanup error.
        }
      }
      throw err;
    } finally {
      zeroizeBuffer(rawPlainOut);
      zeroizeBuffer(nonce);
      zeroizeBuffer(body);
      zeroizeBuffer(ciphertext);
      zeroizeBuffer(aeTag);
      zeroizeBuffer(aad);
    }
  }

  private async handlePut(call: MethodCall, result: MethodResult): Promise<void> {
    const key = this.extractKey(call);
    const rawValue = this.asUint8Array(call.argument('value'));
    if (key === null || rawValue === null) {
      zeroizeBuffer(rawValue);
      result.error(ERR_INVALID_ARGS, '无效的 key 或 value 参数', null);
      return;
    }

    const plaintextCopy = new Uint8Array(rawValue);
    try {
      const envelope = await this.encryptAesGcm(key, plaintextCopy);
      const encoded = this.base64Helper.encodeToStringSync(envelope);
      zeroizeBuffer(envelope);

      const store = await this.getStore();
      await store.put(key, encoded);
      await store.flush();
      result.success(null);
    } catch (err) {
      const bizErr = err as BusinessError;
      result.error(ERR_STORAGE_IO, `HUKS 写入失败: ${bizErr?.message ?? String(err)}`, null);
    } finally {
      zeroizeBuffer(plaintextCopy);
      zeroizeBuffer(rawValue);
    }
  }

  private async handleGet(call: MethodCall, result: MethodResult): Promise<void> {
    const key = this.extractKey(call);
    if (key === null) {
      result.error(ERR_INVALID_ARGS, '无效的 key 参数', null);
      return;
    }

    let envelope: Uint8Array | null = null;
    let plaintext: Uint8Array | null = null;
    try {
      const store = await this.getStore();
      const hasKey = await store.has(key);
      if (!hasKey) {
        result.success(null);
        return;
      }
      const stored = await store.get(key, '');
      if (typeof stored !== 'string' || stored.length === 0) {
        result.success(null);
        return;
      }

      envelope = this.base64Helper.decodeSync(stored);
      plaintext = await this.decryptAesGcm(key, envelope);
      // MethodResult.success synchronously encodes `plaintext` into the Flutter reply buffer;
      // zeroize our local Uint8Array immediately in `finally`.
      result.success(plaintext);
    } catch (err) {
      const bizErr = err as BusinessError;
      result.error(ERR_STORAGE_IO, `HUKS 读取失败: ${bizErr?.message ?? String(err)}`, null);
    } finally {
      zeroizeBuffer(envelope);
      zeroizeBuffer(plaintext);
    }
  }

  private async handleDelete(call: MethodCall, result: MethodResult): Promise<void> {
    const key = this.extractKey(call);
    if (key === null) {
      result.error(ERR_INVALID_ARGS, '无效的 key 参数', null);
      return;
    }
    try {
      const store = await this.getStore();
      await store.delete(key);
      await store.flush();
      result.success(null);
    } catch (err) {
      const bizErr = err as BusinessError;
      result.error(ERR_STORAGE_IO, `安全存储删除失败: ${bizErr?.message ?? String(err)}`, null);
    }
  }

  private async handleContains(call: MethodCall, result: MethodResult): Promise<void> {
    const key = this.extractKey(call);
    if (key === null) {
      result.success(false);
      return;
    }
    try {
      const store = await this.getStore();
      const exists = await store.has(key);
      result.success(exists);
    } catch (_err) {
      result.success(false);
    }
  }

  private extractKey(call: MethodCall): string | null {
    const raw = call.argument('key');
    if (typeof raw !== 'string') {
      return null;
    }
    const trimmed = raw.trim();
    return trimmed.length > 0 ? trimmed : null;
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
