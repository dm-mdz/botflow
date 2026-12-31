import { abilityAccessCtrl, bundleManager, common, Permissions } from '@kit.AbilityKit';
import { scanBarcode, scanCore } from '@kit.ScanKit';
import { BusinessError } from '@kit.BasicServicesKit';

const CAMERA_PERMISSION: Permissions = 'ohos.permission.CAMERA';
const SCAN_CANCELED_CODE: number = 1000500002;
const SIG128_HEX_RE: RegExp = /^[0-9a-fA-F]{128}$/;
const MAX_QR_TTL_MS: number = 300000;

export interface OhosQrScanResult {
  ok: boolean;
  payload?: string;
  expiresAtMs?: number;
  accountHint?: string;
  error?: string;
  fallback?: string;
  message?: string;
}

/**
 * Strict fail-closed pairing QR validator (`qr.scan` B1):
 * validates `botflow://account-pair` or `enroll/v1`, 128-hex Ed25519 signature, and <=300s expiry.
 */
export function validateOhosQrPayload(rawQr: string, nowMs: number = Date.now()): OhosQrScanResult {
  const trimmed = String(rawQr ?? '').trim();
  const qIdx = trimmed.indexOf('?');
  if (qIdx <= 0 || qIdx >= trimmed.length - 1) {
    return { ok: false, error: 'qr_invalid_format' };
  }
  const head = trimmed.substring(0, qIdx).toLowerCase();
  if (head !== 'botflow://account-pair' && head !== 'botflow://enroll/v1' && head !== 'enroll/v1') {
    return { ok: false, error: 'qr_invalid_format' };
  }
  const query: Record<string, string> = {};
  const pairs = trimmed.substring(qIdx + 1).split('&');
  for (let i = 0; i < pairs.length; i += 1) {
    const eq = pairs[i].indexOf('=');
    if (eq <= 0) continue;
    try {
      query[decodeURIComponent(pairs[i].substring(0, eq))] = decodeURIComponent(pairs[i].substring(eq + 1));
    } catch (_err) {}
  }
  const sig = String(query['sig'] ?? '').trim();
  if (!SIG128_HEX_RE.test(sig)) {
    return { ok: false, error: 'qr_invalid_signature' };
  }
  const parseEpoch = (raw: string | undefined): number => {
    const v = Number(String(raw ?? '').trim());
    if (!Number.isFinite(v) || v <= 0) return 0;
    return v < 100000000000 ? v * 1000 : v;
  };
  const expMs = parseEpoch(query['exp']);
  const tsMs = parseEpoch(query['ts'] ?? query['iat']);
  const effectiveExp = expMs > 0 ? expMs : (tsMs > 0 ? tsMs + MAX_QR_TTL_MS : 0);
  if (effectiveExp <= 0 || nowMs > effectiveExp || effectiveExp - nowMs > MAX_QR_TTL_MS) {
    return { ok: false, error: 'qr_expired' };
  }
  return {
    ok: true,
    payload: trimmed,
    expiresAtMs: effectiveExp,
    accountHint: String(query['account'] ?? query['acct'] ?? query['account_id'] ?? '').trim(),
  };
}

/**
 * HarmonyOS NEXT ScanKit QR scanner bridge
 * (reused directly from `clients/portable/plat/harmony/ohos/QrScannerPlugin.ets`,
 * stripped of Flutter MethodChannel dependencies).
 */
export class OhosQrScannerBridge {
  private abilityContext: common.UIAbilityContext;
  private scanning: boolean = false;

  constructor(context: common.UIAbilityContext) {
    this.abilityContext = context;
  }

  async scanQrDetailed(params?: Record<string, Object>): Promise<OhosQrScanResult> {
    const provided = String(params?.['qrPayload'] ?? '').trim();
    if (provided.length > 0) {
      return validateOhosQrPayload(provided);
    }
    if (this.scanning) {
      return { ok: false, error: 'scan_in_progress' };
    }
    this.scanning = true;
    try {
      const granted = await this.ensureCameraPermission();
      if (!granted) {
        return {
          ok: false,
          error: 'permission_denied',
          fallback: 'manual_pair_code',
          message: 'Camera permission denied',
        };
      }
      const options: scanBarcode.ScanOptions = {
        scanTypes: [scanCore.ScanType.QR_CODE],
        enableMultiMode: false,
        enableAlbum: true,
      };
      const scanResult: scanBarcode.ScanResult = await scanBarcode.startScanForResult(
        this.abilityContext,
        options,
      );
      const rawValue: string = (scanResult?.originalValue ?? '').trim();
      if (rawValue.length === 0) {
        return { ok: false, error: 'cancelled' };
      }
      return validateOhosQrPayload(rawValue);
    } catch (err) {
      const bizErr = err as BusinessError;
      const code: number = bizErr?.code ?? -1;
      if (code === SCAN_CANCELED_CODE || code === scanCore.ScanErrorCode.SCAN_SERVICE_CANCELED) {
        return { ok: false, error: 'cancelled' };
      }
      return {
        ok: false,
        error: 'unsupported_on_host',
        fallback: 'manual_pair_code',
        message: `QR scan unavailable (${code}): ${bizErr?.message ?? 'unknown'}`,
      };
    } finally {
      this.scanning = false;
    }
  }

  async scanQrCode(): Promise<string | null> {
    if (this.scanning) {
      return null;
    }
    this.scanning = true;
    try {
      const granted = await this.ensureCameraPermission();
      if (!granted) {
        return null;
      }
      const options: scanBarcode.ScanOptions = {
        scanTypes: [scanCore.ScanType.QR_CODE],
        enableMultiMode: false,
        enableAlbum: true,
      };
      const scanResult: scanBarcode.ScanResult = await scanBarcode.startScanForResult(
        this.abilityContext,
        options,
      );
      const rawValue: string = (scanResult?.originalValue ?? '').trim();
      return rawValue.length > 0 ? rawValue : null;
    } catch (err) {
      const bizErr = err as BusinessError;
      const code: number = bizErr?.code ?? -1;
      if (code === SCAN_CANCELED_CODE || code === scanCore.ScanErrorCode.SCAN_SERVICE_CANCELED) {
        return null;
      }
      throw new Error(`QR scan failed (${code}): ${bizErr?.message ?? 'unknown'}`);
    } finally {
      this.scanning = false;
    }
  }

  private async ensureCameraPermission(): Promise<boolean> {
    const atManager = abilityAccessCtrl.createAtManager();
    let tokenId: number = 0;
    try {
      const bundleInfo = await bundleManager.getBundleInfoForSelf(
        bundleManager.BundleFlag.GET_BUNDLE_INFO_WITH_APPLICATION,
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
      const reqResult = await atManager.requestPermissionsFromUser(this.abilityContext, [CAMERA_PERMISSION]);
      const grantResults: Array<number> = reqResult?.authResults ?? [];
      return grantResults.length > 0 && grantResults[0] === abilityAccessCtrl.GrantStatus.PERMISSION_GRANTED;
    } catch (_err) {
      return false;
    }
  }
}
