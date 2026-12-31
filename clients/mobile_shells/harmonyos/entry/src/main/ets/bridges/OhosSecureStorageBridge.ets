import { common } from '@kit.AbilityKit';
import { huks } from '@kit.UniversalKeystoreKit';
import { cryptoFramework } from '@kit.CryptoArchitectureKit';
import { preferences } from '@kit.ArkData';
import { fileIo } from '@kit.CoreFileKit';
import { util } from '@kit.ArkTS';

const MASTER_KEY_ALIAS: string = 'botflow_master_aes256';
const PREFS_STORE_NAME: string = 'botflow_secure_vault_v3';
const SW_MASTER_KEY_FILE: string = '.bf_sec_k1';
const RECORD_VERSION_HUKS: number = 0x01;
const RECORD_VERSION_SW_GCM: number = 0x02;
const SW_KEY_BYTES: number = 32;
const NONCE_BYTES: number = 12;
const GCM_TAG_BYTES: number = 16;

const ALLOWED_KEYS: Set<string> = new Set<string>([
  'bf_paired_primary_v1',
  'bf_tablet_device_id',
  'bf_auth_token',
  'bf_accounts_vault_v2',
]);

function zeroizeBuffer(buf: Uint8Array | null | undefined): void {
  if (buf !== null && buf !== undefined) {
    buf.fill(0);
  }
}

function buffersEqual(a: Uint8Array, b: Uint8Array): boolean {
  if (a.byteLength !== b.byteLength) {
    return false;
  }
  let diff = 0;
  for (let i = 0; i < a.byteLength; i += 1) {
    diff |= a[i] ^ b[i];
  }
  return diff === 0;
}

function encodeUtf8(text: string): Uint8Array {
  const encoder = new util.TextEncoder();
  return encoder.encodeInto(text);
}

function decodeUtf8(bytes: Uint8Array): string {
  const decoder = util.TextDecoder.create('utf-8');
  return decoder.decodeToString(bytes);
}

/**
 * HarmonyOS NEXT AES-256-GCM secure storage bridge bound to strict 3-key whitelist:
 * - Primary (`0x01`): Hardware HUKS AES-256-GCM (tries CE storage level first, then default).
 * - Fallback (`0x02`): App-sandbox `@kit.CryptoArchitectureKit` AES-256-GCM with a random 32B
 *   master key in private `filesDir/.bf_sec_k1` when HUKS HAL is unavailable (e.g. API-26 emulator).
 * Zero plaintext credentials are ever written to disk.
 */
export class OhosSecureStorageBridge {
  private context: common.Context;
  private prefs: preferences.Preferences | null = null;
  private base64Helper: util.Base64Helper = new util.Base64Helper();
  private keyReady: boolean = false;
  private huksUseCeLevel: boolean = false;
  private huksUnavailable: boolean = false;

  constructor(context: common.Context) {
    this.context = context;
  }

  isAllowedKey(key: string): boolean {
    return ALLOWED_KEYS.has(key);
  }

  async writeString(key: string, value: string): Promise<boolean> {
    if (!this.isAllowedKey(key)) {
      return false;
    }
    const plaintext = encodeUtf8(value);
    let envelope: Uint8Array | null = null;
    try {
      if (!this.huksUnavailable) {
        try {
          envelope = await this.encryptHuksAesGcm(key, plaintext);
          let verifiedPlain: Uint8Array | null = null;
          try {
            verifiedPlain = await this.decryptHuksAesGcm(key, envelope);
            if (!buffersEqual(verifiedPlain, plaintext)) {
              throw new Error('HUKS round-trip plaintext mismatch');
            }
          } finally {
            zeroizeBuffer(verifiedPlain);
          }
        } catch (_huksErr) {
          zeroizeBuffer(envelope);
          envelope = null;
          this.huksUnavailable = true;
          envelope = await this.encryptSwAesGcm(key, plaintext);
        }
      } else {
        envelope = await this.encryptSwAesGcm(key, plaintext);
      }
      const encoded = this.base64Helper.encodeToStringSync(envelope);
      const store = await this.getStore();
      await store.put(key, encoded);
      await store.flush();
      return true;
    } catch (_err) {
      return false;
    } finally {
      zeroizeBuffer(plaintext);
      zeroizeBuffer(envelope);
    }
  }

  async readString(key: string): Promise<string | null> {
    if (!this.isAllowedKey(key)) {
      return null;
    }
    let envelope: Uint8Array | null = null;
    let plaintext: Uint8Array | null = null;
    try {
      const store = await this.getStore();
      const hasKey = await store.has(key);
      if (!hasKey) {
        return null;
      }
      const stored = await store.get(key, '');
      if (typeof stored !== 'string' || stored.length === 0) {
        return null;
      }
      envelope = this.base64Helper.decodeSync(stored);
      if (envelope.byteLength < 1 + NONCE_BYTES + GCM_TAG_BYTES) {
        return null;
      }
      if (envelope[0] === RECORD_VERSION_HUKS) {
        plaintext = await this.decryptHuksAesGcm(key, envelope);
      } else if (envelope[0] === RECORD_VERSION_SW_GCM) {
        plaintext = await this.decryptSwAesGcm(key, envelope);
      } else {
        return null;
      }
      return decodeUtf8(plaintext);
    } catch (_err) {
      return null;
    } finally {
      zeroizeBuffer(envelope);
      zeroizeBuffer(plaintext);
    }
  }

  private async getStore(): Promise<preferences.Preferences> {
    if (this.prefs !== null) {
      return this.prefs;
    }
    const opts: preferences.Options = { name: PREFS_STORE_NAME };
    this.prefs = await preferences.getPreferences(this.context, opts);
    return this.prefs;
  }

  private async ensureMasterKey(): Promise<void> {
    if (this.keyReady) {
      return;
    }
    const ceParam: huks.HuksParam = {
      tag: huks.HuksTag.HUKS_TAG_AUTH_STORAGE_LEVEL,
      value: huks.HuksAuthStorageLevel.HUKS_AUTH_STORAGE_LEVEL_CE,
    };
    let exists: boolean = false;
    try {
      exists = await huks.isKeyItemExist(MASTER_KEY_ALIAS, { properties: [ceParam] });
      if (exists) {
        this.huksUseCeLevel = true;
      }
    } catch (_ceCheckErr) {
      exists = false;
    }
    if (!exists) {
      try {
        exists = await huks.isKeyItemExist(MASTER_KEY_ALIAS, { properties: [] });
        if (exists) {
          this.huksUseCeLevel = false;
        }
      } catch (_defCheckErr) {
        exists = false;
      }
    }
    if (!exists) {
      const baseProps: Array<huks.HuksParam> = [
        { tag: huks.HuksTag.HUKS_TAG_ALGORITHM, value: huks.HuksKeyAlg.HUKS_ALG_AES },
        { tag: huks.HuksTag.HUKS_TAG_KEY_SIZE, value: huks.HuksKeySize.HUKS_AES_KEY_SIZE_256 },
        {
          tag: huks.HuksTag.HUKS_TAG_PURPOSE,
          value: huks.HuksKeyPurpose.HUKS_KEY_PURPOSE_ENCRYPT | huks.HuksKeyPurpose.HUKS_KEY_PURPOSE_DECRYPT,
        },
        { tag: huks.HuksTag.HUKS_TAG_BLOCK_MODE, value: huks.HuksCipherMode.HUKS_MODE_GCM },
        { tag: huks.HuksTag.HUKS_TAG_PADDING, value: huks.HuksKeyPadding.HUKS_PADDING_NONE },
        { tag: huks.HuksTag.HUKS_TAG_KEY_GENERATE_TYPE, value: huks.HuksKeyGenerateType.HUKS_KEY_GENERATE_TYPE_DEFAULT },
      ];
      const ceProps: Array<huks.HuksParam> = [...baseProps, ceParam];
      try {
        await huks.generateKeyItem(MASTER_KEY_ALIAS, { properties: ceProps });
        this.huksUseCeLevel = true;
      } catch (_ceGenErr) {
        await huks.generateKeyItem(MASTER_KEY_ALIAS, { properties: baseProps });
        this.huksUseCeLevel = false;
      }
    }
    this.keyReady = true;
  }

  private async generateNonce(): Promise<Uint8Array> {
    const rand = cryptoFramework.createRandom();
    const blob = await rand.generateRandom(NONCE_BYTES);
    return new Uint8Array(blob.data);
  }

  private buildHuksAad(key: string): Uint8Array {
    return encodeUtf8(`botflow.huks.v3:${key}`);
  }

  private buildSwAad(key: string): Uint8Array {
    return encodeUtf8(`botflow.swgcm.v3:${key}`);
  }

  private async encryptHuksAesGcm(key: string, plaintext: Uint8Array): Promise<Uint8Array> {
    await this.ensureMasterKey();
    const nonce = await this.generateNonce();
    const aad = this.buildHuksAad(key);
    const encProperties: Array<huks.HuksParam> = [
      { tag: huks.HuksTag.HUKS_TAG_ALGORITHM, value: huks.HuksKeyAlg.HUKS_ALG_AES },
      { tag: huks.HuksTag.HUKS_TAG_KEY_SIZE, value: huks.HuksKeySize.HUKS_AES_KEY_SIZE_256 },
      { tag: huks.HuksTag.HUKS_TAG_PURPOSE, value: huks.HuksKeyPurpose.HUKS_KEY_PURPOSE_ENCRYPT },
      { tag: huks.HuksTag.HUKS_TAG_BLOCK_MODE, value: huks.HuksCipherMode.HUKS_MODE_GCM },
      { tag: huks.HuksTag.HUKS_TAG_PADDING, value: huks.HuksKeyPadding.HUKS_PADDING_NONE },
      { tag: huks.HuksTag.HUKS_TAG_NONCE, value: nonce },
      { tag: huks.HuksTag.HUKS_TAG_ASSOCIATED_DATA, value: aad },
    ];
    if (this.huksUseCeLevel) {
      encProperties.push({
        tag: huks.HuksTag.HUKS_TAG_AUTH_STORAGE_LEVEL,
        value: huks.HuksAuthStorageLevel.HUKS_AUTH_STORAGE_LEVEL_CE,
      });
    }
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
      const envelope = new Uint8Array(1 + NONCE_BYTES + cipherAndTag.byteLength);
      envelope[0] = RECORD_VERSION_HUKS;
      envelope.set(nonce, 1);
      envelope.set(cipherAndTag, 1 + NONCE_BYTES);
      return envelope;
    } catch (err) {
      if (sessionHandle >= 0) {
        try {
          await huks.abortSession(sessionHandle, { properties: encProperties });
        } catch (_abortErr) {}
      }
      throw new Error(String(err));
    } finally {
      zeroizeBuffer(nonce);
      zeroizeBuffer(aad);
    }
  }

  private async decryptHuksAesGcm(key: string, envelope: Uint8Array): Promise<Uint8Array> {
    if (envelope.byteLength < 1 + NONCE_BYTES + GCM_TAG_BYTES || envelope[0] !== RECORD_VERSION_HUKS) {
      throw new Error('Corrupted HUKS secure storage envelope');
    }
    await this.ensureMasterKey();
    const nonce = envelope.slice(1, 1 + NONCE_BYTES);
    const body = envelope.slice(1 + NONCE_BYTES);
    const cipherLen = body.byteLength - GCM_TAG_BYTES;
    const ciphertext = body.slice(0, cipherLen);
    const aeTag = body.slice(cipherLen);
    const aad = this.buildHuksAad(key);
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
    if (this.huksUseCeLevel) {
      decProperties.push({
        tag: huks.HuksTag.HUKS_TAG_AUTH_STORAGE_LEVEL,
        value: huks.HuksAuthStorageLevel.HUKS_AUTH_STORAGE_LEVEL_CE,
      });
    }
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
        } catch (_abortErr) {}
      }
      throw new Error(String(err));
    } finally {
      zeroizeBuffer(rawPlainOut);
      zeroizeBuffer(nonce);
      zeroizeBuffer(body);
      zeroizeBuffer(ciphertext);
      zeroizeBuffer(aeTag);
      zeroizeBuffer(aad);
    }
  }

  private async loadOrCreateSwMasterKey(): Promise<Uint8Array> {
    const keyPath = `${this.context.filesDir}/${SW_MASTER_KEY_FILE}`;
    try {
      if (fileIo.accessSync(keyPath)) {
        const rf = fileIo.openSync(keyPath, fileIo.OpenMode.READ_ONLY);
        try {
          const buf = new ArrayBuffer(SW_KEY_BYTES);
          const n = fileIo.readSync(rf.fd, buf);
          if (n === SW_KEY_BYTES) {
            return new Uint8Array(buf);
          }
        } finally {
          fileIo.closeSync(rf);
        }
      }
    } catch (_readErr) {}

    const rand = cryptoFramework.createRandom();
    const keyBlob = await rand.generateRandom(SW_KEY_BYTES);
    const freshKey = new Uint8Array(keyBlob.data);
    const wf = fileIo.openSync(
      keyPath,
      fileIo.OpenMode.READ_WRITE | fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC,
    );
    try {
      fileIo.writeSync(wf.fd, freshKey.buffer.slice(freshKey.byteOffset, freshKey.byteOffset + freshKey.byteLength));
      fileIo.fsyncSync(wf.fd);
    } finally {
      fileIo.closeSync(wf);
    }
    return freshKey;
  }

  private async encryptSwAesGcm(key: string, plaintext: Uint8Array): Promise<Uint8Array> {
    const rawKey = await this.loadOrCreateSwMasterKey();
    const nonce = await this.generateNonce();
    const aad = this.buildSwAad(key);
    let cipherChunk: Uint8Array = new Uint8Array(0);
    let tagBytes: Uint8Array = new Uint8Array(0);
    try {
      const symKeyGen = cryptoFramework.createSymKeyGenerator('AES256');
      const symKey = await symKeyGen.convertKey({ data: rawKey });
      const cipher = cryptoFramework.createCipher('AES256|GCM|NoPadding');
      const gcmSpec: cryptoFramework.GcmParamsSpec = {
        algName: 'GcmParamsSpec',
        iv: { data: nonce },
        aad: { data: aad },
        authTag: { data: new Uint8Array(GCM_TAG_BYTES) },
      };
      await cipher.init(cryptoFramework.CryptoMode.ENCRYPT_MODE, symKey, gcmSpec);
      if (plaintext.byteLength > 0) {
        const up = await cipher.update({ data: plaintext });
        if (up !== null && up !== undefined && up.data !== undefined) {
          cipherChunk = new Uint8Array(up.data);
        }
      }
      const fin = await cipher.doFinal(null);
      if (fin !== null && fin !== undefined && fin.data !== undefined) {
        tagBytes = new Uint8Array(fin.data);
      }
      if (tagBytes.byteLength < GCM_TAG_BYTES) {
        throw new Error('SW AES-GCM tag shorter than 16B');
      }
      const envelope = new Uint8Array(1 + NONCE_BYTES + cipherChunk.byteLength + tagBytes.byteLength);
      envelope[0] = RECORD_VERSION_SW_GCM;
      envelope.set(nonce, 1);
      envelope.set(cipherChunk, 1 + NONCE_BYTES);
      envelope.set(tagBytes, 1 + NONCE_BYTES + cipherChunk.byteLength);
      return envelope;
    } finally {
      zeroizeBuffer(rawKey);
      zeroizeBuffer(nonce);
      zeroizeBuffer(aad);
      zeroizeBuffer(cipherChunk);
      zeroizeBuffer(tagBytes);
    }
  }

  private async decryptSwAesGcm(key: string, envelope: Uint8Array): Promise<Uint8Array> {
    if (envelope.byteLength < 1 + NONCE_BYTES + GCM_TAG_BYTES || envelope[0] !== RECORD_VERSION_SW_GCM) {
      throw new Error('Corrupted SW-GCM secure storage envelope');
    }
    const rawKey = await this.loadOrCreateSwMasterKey();
    const nonce = envelope.slice(1, 1 + NONCE_BYTES);
    const body = envelope.slice(1 + NONCE_BYTES);
    const cipherLen = body.byteLength - GCM_TAG_BYTES;
    const ciphertext = body.slice(0, cipherLen);
    const aeTag = body.slice(cipherLen);
    const aad = this.buildSwAad(key);
    let firstPart: Uint8Array = new Uint8Array(0);
    let finalPart: Uint8Array = new Uint8Array(0);
    try {
      const symKeyGen = cryptoFramework.createSymKeyGenerator('AES256');
      const symKey = await symKeyGen.convertKey({ data: rawKey });
      const cipher = cryptoFramework.createCipher('AES256|GCM|NoPadding');
      const gcmSpec: cryptoFramework.GcmParamsSpec = {
        algName: 'GcmParamsSpec',
        iv: { data: nonce },
        aad: { data: aad },
        authTag: { data: aeTag },
      };
      await cipher.init(cryptoFramework.CryptoMode.DECRYPT_MODE, symKey, gcmSpec);
      if (ciphertext.byteLength > 0) {
        const up = await cipher.update({ data: ciphertext });
        if (up !== null && up !== undefined && up.data !== undefined) {
          firstPart = new Uint8Array(up.data);
        }
      }
      const fin = await cipher.doFinal(null);
      if (fin !== null && fin !== undefined && fin.data !== undefined) {
        finalPart = new Uint8Array(fin.data);
      }
      const out = new Uint8Array(firstPart.byteLength + finalPart.byteLength);
      out.set(firstPart, 0);
      out.set(finalPart, firstPart.byteLength);
      return out;
    } finally {
      zeroizeBuffer(rawKey);
      zeroizeBuffer(nonce);
      zeroizeBuffer(body);
      zeroizeBuffer(ciphertext);
      zeroizeBuffer(aeTag);
      zeroizeBuffer(aad);
      zeroizeBuffer(firstPart);
      zeroizeBuffer(finalPart);
    }
  }
}
