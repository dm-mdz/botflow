import type { NormalizedBotVaultPerm } from '../state/index';

export interface VaultAutofillSummaryVm<T extends NormalizedBotVaultPerm = NormalizedBotVaultPerm> {
  readonly activeBots: readonly T[];
  readonly totalCount: number;
  readonly authorizedCount: number;
  readonly badgeTextZh: string;
  readonly badgeTextEn: string;
}

/**
 * Pure FE-L2 view-model derivation for BF-760 unified default-collapsed Bot vault autofill.
 */
export function deriveVaultAutofillSummary<T extends NormalizedBotVaultPerm>(
  bots: readonly T[],
): VaultAutofillSummaryVm<T> {
  const activeBots = bots.filter((b) => !b.retiredMs);
  const authorizedCount = activeBots.filter(
    (b) => Boolean(b.vaultFillTerm) || Boolean(b.vaultFillBrowser),
  ).length;
  const totalCount = activeBots.length;
  return {
    activeBots,
    totalCount,
    authorizedCount,
    badgeTextZh: `已授权 ${authorizedCount} / ${totalCount} 位`,
    badgeTextEn: `${authorizedCount} / ${totalCount} authorized`,
  };
}
