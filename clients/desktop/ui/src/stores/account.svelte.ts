import { rpcClient } from '../rpc/client';
import { parsePlushLookJson, type PlushLook } from '../view/common/plush-presets';

export type AccountAvatarMime = 'image/webp' | 'image/jpeg' | 'image/png';
export const TARGET_AVATAR_IMAGE_B64_BYTES = 96 * 1024;

export const DEFAULT_USER_PLUSH_LOOK: PlushLook = {
  shape: 'cloud',
  color: '#4D8DFF',
  eyes: 'sparkle',
  eyewear: null,
  accessories: [],
  accessoryColors: {},
};

export function isAllowedAvatarMime(mime: string): mime is AccountAvatarMime {
  return mime === 'image/webp' || mime === 'image/jpeg' || mime === 'image/png';
}

export function serializeAccountImageAvatar(mime: AccountAvatarMime, dataB64: string): string {
  return JSON.stringify({
    kind: 'image',
    mime,
    dataUrl: `data:${mime};base64,${dataB64}`,
  });
}

export function serializeAccountPlushAvatar(look: PlushLook): string {
  return JSON.stringify({ kind: 'plush', plush: look });
}

export interface AccountAvatarSpec {
  kind: 'image' | 'plush' | 'monogram';
  imageDataUrl?: string;
  plush?: PlushLook;
}

export function parseAccountAvatar(raw?: string | null): AccountAvatarSpec {
  if (!raw || typeof raw !== 'string') return { kind: 'monogram' };
  const trimmed = raw.trim();
  if (!trimmed || trimmed === '{}') return { kind: 'monogram' };
  try {
    const parsed = JSON.parse(trimmed) as Record<string, unknown>;
    if (
      parsed.kind === 'image' &&
      typeof parsed.dataUrl === 'string' &&
      parsed.dataUrl.startsWith('data:image/')
    ) {
      return { kind: 'image', imageDataUrl: parsed.dataUrl };
    }
    const plush = parsePlushLookJson(trimmed);
    if (plush) return { kind: 'plush', plush };
  } catch {
    // fallback monogram
  }
  return { kind: 'monogram' };
}

class AccountStore {
  accountName = $state<string>('本地用户');
  enrolled = $state<boolean>(false);
  avatarJson = $state<string>('{}');
  pairingToken = $state<string>('');
  lastEnrollError = $state<string | null>(null);

  get avatarSpec(): AccountAvatarSpec {
    return parseAccountAvatar(this.avatarJson);
  }

  applyClusterAccount(raw: Record<string, unknown>): void {
    const acct = (raw.account && typeof raw.account === 'object'
      ? raw.account
      : raw) as Record<string, unknown>;
    const nameRaw = acct.account_name ?? acct.accountName ?? raw.account_name ?? raw.accountName;
    if (typeof nameRaw === 'string' && nameRaw.trim()) {
      this.accountName = nameRaw.trim();
    }
    const enrolledRaw = acct.enrolled ?? raw.enrolled;
    if (typeof enrolledRaw === 'boolean') {
      this.enrolled = enrolledRaw;
    }
    const av = acct.avatar_json ?? acct.avatarJson ?? raw.avatar_json ?? raw.avatarJson;
    if (typeof av === 'string') {
      this.avatarJson = av;
    }
    const qrUri = acct.qr_uri ?? acct.pairing_uri ?? raw.qr_uri ?? raw.pairing_uri;
    if (typeof qrUri === 'string' && qrUri.trim()) {
      this.pairingToken = qrUri.trim();
    }
  }

  async refresh(): Promise<void> {
    try {
      const res = await rpcClient.call<Record<string, unknown>>('dev.cluster.status', {});
      this.applyClusterAccount(res);
    } catch {
      // keep existing state when offline
    }
  }

  async setAvatarJson(avatarJson: string): Promise<void> {
    await rpcClient.call('dev.account.avatar_set', { avatar_json: avatarJson });
    this.avatarJson = avatarJson;
  }

  /**
   * Enrolls / signs into cluster account via sensitive frame (0x04).
   * Passphrase must come from an uncontrolled DOM input and be wiped immediately by caller.
   */
  async enrollClusterAccount(accountName: string, passphrase: string, deviceName?: string): Promise<void> {
    this.lastEnrollError = null;
    const trimmed = accountName.trim();
    if (!trimmed) throw new Error('账号名不能为空');
    if (!passphrase) throw new Error('集群口令不能为空');
    try {
      const res = await rpcClient.callSensitive<Record<string, unknown>>('dev.cluster.enroll', {
        action: 'login',
        account_name: trimmed,
        passphrase,
        device_name: deviceName?.trim() || undefined,
      });
      this.accountName = trimmed;
      this.enrolled = true;
      const qrUri = res?.qr_uri ?? res?.pairing_uri;
      if (typeof qrUri === 'string' && qrUri.trim()) {
        this.pairingToken = qrUri.trim();
      }
      if (res && typeof res === 'object') {
        this.applyClusterAccount(res);
      }
    } catch (err) {
      this.lastEnrollError = err instanceof Error ? err.message : '集群登录配对失败';
      throw err;
    }
  }

  async issuePairingQr(): Promise<string> {
    const res = await rpcClient.callSensitive<Record<string, unknown>>('dev.cluster.enroll', {
      action: 'issue_qr',
    });
    const qrUri = String(res?.qr_uri ?? res?.pairing_uri ?? '').trim();
    if (qrUri) {
      this.pairingToken = qrUri;
    }
    return qrUri;
  }

  async logoutAccount(): Promise<void> {
    try {
      await rpcClient.callSensitive('dev.cluster.enroll', { action: 'logout' });
    } catch {
      // Allow local sign-out even if offline or core ignores logout
    }
    this.enrolled = false;
    this.pairingToken = '';
  }

}

export const accountStore = new AccountStore();
