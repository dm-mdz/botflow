import type { VaultGrantCardPayload, VaultUsageKind } from '../state/index';

const DEFAULT_VAULT_LEASE_TTL_SEC = 1800;

export interface VaultGrantCardVm {
  readonly titleZh: string;
  readonly titleEn: string;
  readonly remainingSec: number;
  readonly expired: boolean;
  readonly isCrossDevice: boolean;
  readonly crossDeviceNoteZh: string | null;
  readonly crossDeviceNoteEn: string | null;
  readonly canSubmit: boolean;
  readonly preRequest: boolean;
  readonly reason: string;
  readonly leaseTtlSec: number;
  readonly roleAgnostic: true;
  readonly leaseBadgeZh: string;
  readonly leaseBadgeEn: string;
}

const USAGE_TITLES: Record<VaultUsageKind, { zh: string; en: string }> = {
  '*': {
    zh: '密码箱凭据 30 分钟租约授权',
    en: 'Vault Credential 30-Min Lease Approval',
  },
  browser_autofill: {
    zh: '浏览器无明文代填授权',
    en: 'Browser Plaintext-Free Autofill Approval',
  },
  term_secret: {
    zh: '终端无明文密钥注入授权',
    en: 'Terminal Plaintext-Free Secret Approval',
  },
  vault_run: {
    zh: '密码箱脱敏执行授权',
    en: 'Vault Scrubbed Execution Approval',
  },
};

export function deriveVaultGrantCardVm(
  card: VaultGrantCardPayload,
  serverNowMs: number,
  submitting: boolean,
): VaultGrantCardVm {
  const titles = USAGE_TITLES[card.usage_kind];
  const expired = card.expires_ms > 0 && serverNowMs >= card.expires_ms;
  const remainingSec =
    card.expires_ms > 0 ? Math.max(0, Math.ceil((card.expires_ms - serverNowMs) / 1000)) : 0;
  const isCrossDevice =
    Boolean(card.owner_device_id) &&
    Boolean(card.target_device_id) &&
    card.owner_device_id !== card.target_device_id;

  return {
    titleZh: titles.zh,
    titleEn: titles.en,
    remainingSec,
    expired,
    isCrossDevice,
    crossDeviceNoteZh: isCrossDevice ? '跨机代理执行，0 明文落盘' : null,
    crossDeviceNoteEn: isCrossDevice ? 'Cross-host proxied execution, zero plaintext on disk' : null,
    canSubmit: !expired && !submitting,
    preRequest: Boolean(card.pre_request),
    reason: String(card.reason ?? '').trim(),
    leaseTtlSec: Number(card.lease_ttl_sec ?? DEFAULT_VAULT_LEASE_TTL_SEC) || DEFAULT_VAULT_LEASE_TTL_SEC,
    roleAgnostic: true,
    leaseBadgeZh: '不区分角色 · 批准后 30 分钟内免重复申请',
    leaseBadgeEn: 'Role-agnostic · 30-min lease (no re-prompt)',
  };
}
