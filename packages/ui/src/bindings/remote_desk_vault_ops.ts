import type { DevRemoteInputPolicyReq, RemoteInputMode } from '@botflow/core/transport';

export const VAULT_CLIPBOARD_GUARD_REASON = 'vault_sensitive_active' as const;

export interface AfarClipboardSyncContext {
  readonly requestedClipboardSync: boolean; readonly vaultSensitiveActive: boolean; readonly skipClipboardSync?: boolean;
}

export interface AfarClipboardSyncResolution {
  readonly clipboardSync: boolean; readonly skipClipboardSync: boolean; readonly guardedByVault: boolean; readonly reason?: string;
}

export interface VaultUiSensitivityState {
  readonly secureStoreTodoId?: string | number | null; readonly settingsOpen?: boolean; readonly settingsTab?: string | null;
}

export interface ClipboardGuardedInputPolicyInput extends AfarClipboardSyncContext {
  readonly targetDeviceId: string; readonly sessionId: string; readonly inputMode: RemoteInputMode;
  readonly audioDown: boolean; readonly audioUp: boolean; readonly releaseModifiers?: boolean;
}

/** M4 Vault guard: forces clipboard sync off while sensitive vault UI is active. */
export function isVaultSensitiveUiActive(ui: VaultUiSensitivityState): boolean {
  if (ui.secureStoreTodoId != null && String(ui.secureStoreTodoId).trim() !== '') return true;
  return Boolean(ui.settingsOpen) && ui.settingsTab === 'vault';
}

export function resolveEffectiveClipboardSync(ctx: AfarClipboardSyncContext): AfarClipboardSyncResolution {
  if (ctx.vaultSensitiveActive) {
    return { clipboardSync: false, skipClipboardSync: true, guardedByVault: true, reason: VAULT_CLIPBOARD_GUARD_REASON };
  }
  const enabled = ctx.skipClipboardSync === true ? false : Boolean(ctx.requestedClipboardSync);
  return { clipboardSync: enabled, skipClipboardSync: !enabled, guardedByVault: false };
}

export function buildClipboardGuardedInputPolicy(input: ClipboardGuardedInputPolicyInput): {
  readonly req: DevRemoteInputPolicyReq; readonly skipClipboardSync: boolean; readonly guardedByVault: boolean;
} {
  const { clipboardSync, skipClipboardSync, guardedByVault } = resolveEffectiveClipboardSync(input);
  return {
    req: {
      target_device_id: input.targetDeviceId, session_id: input.sessionId, input_mode: input.inputMode,
      audio_down: input.audioDown, audio_up: input.audioUp,
      release_modifiers: input.inputMode === 'view_only' ? true : Boolean(input.releaseModifiers),
      clipboard_sync: clipboardSync,
    },
    skipClipboardSync, guardedByVault,
  };
}
