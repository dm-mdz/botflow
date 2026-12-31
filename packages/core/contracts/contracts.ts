import type {
  CalmSemanticTone,
  ResponsiveShellMode,
  VaultAutofillSummaryVm,
} from '../viewmodels/index';

export interface BotVaultAutofillSectionContract {
  readonly defaultExpanded: false;
  readonly summary: VaultAutofillSummaryVm;
  readonly onToggleBotField: (
    botId: number,
    field: 'vaultFillTerm' | 'vaultFillBrowser',
    checked: boolean,
  ) => void | Promise<void>;
}

export interface HomeTaskArchivePaginationContract {
  readonly statusGroup: 'active' | 'archived';
  readonly updatedAfterMs: number | null;
  readonly hasMore: boolean;
  readonly loading: boolean;
  readonly tone: CalmSemanticTone;
  readonly onLoadMore: () => void | Promise<void>;
}

export interface ResponsiveShellSurfaceContract {
  readonly mode: ResponsiveShellMode;
  readonly safeAreaTop: number;
  readonly safeAreaBottom: number;
  readonly keyboardHeight: number;
}

export const FE_CORE_L3_REDLINES = Object.freeze({
  zeroEmoji: true,
  zeroAvatarGreenRing: true,
  zeroSleepOrZzz: true,
  linearUiIconOnly: true,
  defaultCollapsedVaultAutofill: true,
} as const);
