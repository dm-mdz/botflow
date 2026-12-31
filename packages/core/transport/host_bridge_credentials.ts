/**
 * Pure L0 transport runtime core endpoint & credential override registry (0 DOM globals).
 */

import {
  buildV1CompatMirrorFromVaultV2,
  migrateV1ToAccountsVaultV2,
  parseAccountsVaultV2,
  serializeAccountsVaultV2,
  type AccountVaultV2,
  type AccountVaultV2Entry,
} from './account_session_isolation';

export * from './account_session_isolation';

export interface CoreEndpointsSnapshot {
  apiBaseUrl: string;
  wsUrl: string;
  authToken: string;
}

export interface RuntimeCoreCredentialsPatch {
  apiBaseUrl?: string;
  wsUrl?: string;
  authToken?: string;
  primaryDeviceName?: string;
}

export interface PersistPrimaryCredentialsInput {
  apiBaseUrl: string;
  wsUrl: string;
  authToken: string;
  primaryDeviceId?: string;
  primaryDeviceName?: string;
  spkiFingerprint?: string;
}

const DEFAULT_API_BASE_URL = 'http://127.0.0.1:41680';
const DEFAULT_WS_URL = 'ws://127.0.0.1:41680/ws';

let runtimeEndpointsOverride: RuntimeCoreCredentialsPatch | null = null;
const runtimeCredentialsListeners = new Set<() => void>();

function notifyRuntimeCredentialsListeners(): void {
  for (const cb of runtimeCredentialsListeners) {
    try {
      cb();
    } catch (err) {
      // Isolate listener errors
      void err;
    }
  }
}

export function onRuntimeCoreCredentialsChange(cb: () => void): () => void {
  runtimeCredentialsListeners.add(cb);
  return () => {
    runtimeCredentialsListeners.delete(cb);
  };
}

export function setRuntimeCoreCredentials(creds: RuntimeCoreCredentialsPatch): void {
  runtimeEndpointsOverride = {
    ...(runtimeEndpointsOverride ?? {}),
    ...(creds.apiBaseUrl ? { apiBaseUrl: creds.apiBaseUrl } : {}),
    ...(creds.wsUrl ? { wsUrl: creds.wsUrl } : {}),
    ...(typeof creds.authToken === 'string' && creds.authToken.length > 0
      ? { authToken: creds.authToken }
      : {}),
    ...(typeof creds.primaryDeviceName === 'string' && creds.primaryDeviceName.trim().length > 0
      ? { primaryDeviceName: creds.primaryDeviceName.trim() }
      : {}),
  };
  notifyRuntimeCredentialsListeners();
}

export function resetRuntimeCoreCredentials(): void {
  runtimeEndpointsOverride = null;
  notifyRuntimeCredentialsListeners();
}

export function clearRuntimeCoreCredentials(): void {
  runtimeEndpointsOverride = { apiBaseUrl: '', wsUrl: '', authToken: '', primaryDeviceName: '' };
  notifyRuntimeCredentialsListeners();
}

export function getRuntimePrimaryDeviceName(hostPrimaryDeviceName?: string): string {
  const name = runtimeEndpointsOverride?.primaryDeviceName ?? hostPrimaryDeviceName;
  return typeof name === 'string' && name.trim().length > 0 ? name.trim() : '';
}

export function resolveCoreEndpoints(
  hostEndpoints?: Partial<CoreEndpointsSnapshot>,
  envFallback?: Partial<CoreEndpointsSnapshot>,
): CoreEndpointsSnapshot {
  const base: CoreEndpointsSnapshot = hostEndpoints
    ? {
        apiBaseUrl: hostEndpoints.apiBaseUrl ?? DEFAULT_API_BASE_URL,
        wsUrl: hostEndpoints.wsUrl ?? DEFAULT_WS_URL,
        authToken: hostEndpoints.authToken ?? '',
      }
    : {
        apiBaseUrl: envFallback?.apiBaseUrl ?? DEFAULT_API_BASE_URL,
        wsUrl: envFallback?.wsUrl ?? DEFAULT_WS_URL,
        authToken: envFallback?.authToken ?? '',
      };
  if (!runtimeEndpointsOverride) {
    return base;
  }
  return {
    apiBaseUrl: runtimeEndpointsOverride.apiBaseUrl ?? base.apiBaseUrl,
    wsUrl: runtimeEndpointsOverride.wsUrl ?? base.wsUrl,
    authToken: runtimeEndpointsOverride.authToken ?? base.authToken,
  };
}

export function mergeStoredPrimaryCredentials(
  existingRaw: string | null | undefined,
  creds: PersistPrimaryCredentialsInput,
): string {
  let existing: Record<string, unknown> = {};
  if (typeof existingRaw === 'string' && existingRaw.trim()) {
    try {
      const parsed = JSON.parse(existingRaw) as unknown;
      if (parsed && typeof parsed === 'object' && !Array.isArray(parsed)) {
        existing = parsed as Record<string, unknown>;
      }
    } catch {
      existing = {};
    }
  }
  const isPlainHttp = /^http:\/\//i.test(creds.apiBaseUrl);
  const merged: Record<string, unknown> = {
    ...existing,
    apiBaseUrl: creds.apiBaseUrl,
    wsUrl: creds.wsUrl,
    authToken: creds.authToken,
    ...(creds.primaryDeviceId ? { primaryDeviceId: creds.primaryDeviceId } : {}),
    ...(creds.primaryDeviceName ? { primaryDeviceName: creds.primaryDeviceName } : {}),
    spkiFingerprint: isPlainHttp ? '' : (creds.spkiFingerprint ?? existing.spkiFingerprint ?? ''),
  };
  return JSON.stringify(merged);
}

export interface AccountsVaultV2WriteResult {
  readonly vault: AccountVaultV2;
  readonly vaultJson: string;
  readonly compatV1Json: string | null;
}

export function readAccountsVaultV2(
  vaultRaw: string | null | undefined,
  v1FallbackRaw?: string | null | undefined,
): AccountVaultV2 | null {
  return parseAccountsVaultV2(vaultRaw) ?? migrateV1ToAccountsVaultV2(v1FallbackRaw);
}

function normalizeVaultApiUrl(url: string): string {
  return url.trim().replace(/\/+$/, '').toLowerCase();
}

export function upsertAccountVaultV2Entry(
  existingRaw: string | null | undefined,
  entry: AccountVaultV2Entry,
  setActive = true,
): AccountsVaultV2WriteResult {
  const current = parseAccountsVaultV2(existingRaw);
  const existingAccounts = current?.accounts ?? [];
  const entryUrl = normalizeVaultApiUrl(entry.apiBaseUrl);
  const entryTag = (entry.groupTagPrefix ?? '').trim();
  const entryLabelNorm = entry.label.trim().toLowerCase();
  const entryDevNameNorm = (entry.primaryDeviceName ?? '').trim().toLowerCase();
  const sameUrlAccounts = existingAccounts.filter((item) => normalizeVaultApiUrl(item.apiBaseUrl) === entryUrl);
  const isSameSlot = (item: AccountVaultV2Entry): boolean => {
    if (item.accountId === entry.accountId) return true;
    const itemTag = (item.groupTagPrefix ?? '').trim();
    if (entryTag && itemTag && itemTag === entryTag) return true;
    if (normalizeVaultApiUrl(item.apiBaseUrl) !== entryUrl) return false;
    const itemLabelNorm = item.label.trim().toLowerCase();
    if (!itemTag) {
      if (!entryTag) return !entryLabelNorm || !itemLabelNorm || itemLabelNorm === entryLabelNorm;
      const itemDevNameNorm = (item.primaryDeviceName ?? '').trim().toLowerCase();
      const untaggedSameUrl = sameUrlAccounts.filter((a) => !(a.groupTagPrefix ?? '').trim()).length;
      return (
        untaggedSameUrl === 1 ||
        !itemLabelNorm ||
        itemLabelNorm === entryLabelNorm ||
        (Boolean(itemDevNameNorm) && itemLabelNorm === itemDevNameNorm)
      );
    }
    if (!entryTag) {
      if (entryLabelNorm && itemLabelNorm && entryLabelNorm === itemLabelNorm) return true;
      const isGenericFallbackLabel =
        !entryLabelNorm ||
        (Boolean(entryDevNameNorm) && entryLabelNorm === entryDevNameNorm) ||
        entryLabelNorm === entry.accountId.trim().toLowerCase() ||
        entryLabelNorm === entryUrl;
      return sameUrlAccounts.length === 1 && isGenericFallbackLabel;
    }
    return false;
  };
  const replaced = existingAccounts.find(isSameSlot);
  const preferReplacedIdentity = !entryTag && Boolean(replaced?.groupTagPrefix);
  const merged: AccountVaultV2Entry = replaced
    ? {
        ...replaced,
        ...entry,
        accountId: preferReplacedIdentity ? replaced.accountId : entry.accountId,
        label: preferReplacedIdentity ? (replaced.label || entry.label) : (entry.label || replaced.label),
        ...(entry.primaryDeviceId || replaced.primaryDeviceId
          ? { primaryDeviceId: entry.primaryDeviceId || replaced.primaryDeviceId }
          : {}),
        ...(entry.primaryDeviceName || replaced.primaryDeviceName
          ? { primaryDeviceName: entry.primaryDeviceName || replaced.primaryDeviceName }
          : {}),
        ...(entry.emailOrHandle || replaced.emailOrHandle
          ? { emailOrHandle: entry.emailOrHandle || replaced.emailOrHandle }
          : {}),
        spkiFingerprint: /^http:\/\//i.test(entry.apiBaseUrl) ? '' : (entry.spkiFingerprint || replaced.spkiFingerprint || ''),
        ...(entryTag || replaced.groupTagPrefix ? { groupTagPrefix: entryTag || replaced.groupTagPrefix } : {}),
      }
    : entry;
  const filtered = (current?.accounts ?? []).filter((item) => !isSameSlot(item));
  const nextAccounts = [merged, ...filtered];
  const activeAccountId = setActive ? merged.accountId : (current?.activeAccountId || merged.accountId);
  const vault: AccountVaultV2 = { version: 2, activeAccountId, accounts: nextAccounts };
  return { vault, vaultJson: serializeAccountsVaultV2(vault), compatV1Json: buildV1CompatMirrorFromVaultV2(vault) };
}

export function removeAccountVaultV2Entry(
  existingRaw: string | null | undefined,
  accountId: string,
): AccountsVaultV2WriteResult {
  const current = parseAccountsVaultV2(existingRaw);
  const nextAccounts = (current?.accounts ?? []).filter((item) => item.accountId !== accountId);
  const activeAccountId =
    current?.activeAccountId === accountId ? (nextAccounts[0]?.accountId ?? '') : (current?.activeAccountId ?? '');
  const vault: AccountVaultV2 = { version: 2, activeAccountId, accounts: nextAccounts };
  return { vault, vaultJson: serializeAccountsVaultV2(vault), compatV1Json: buildV1CompatMirrorFromVaultV2(vault) };
}

export function pruneInactiveAccountVaultV2Entries(
  existingRaw: string | null | undefined,
  keepAccountId?: string | null,
): AccountsVaultV2WriteResult {
  const current = parseAccountsVaultV2(existingRaw);
  const accounts = current?.accounts ?? [];
  const requested = (keepAccountId ?? '').trim();
  const fallbackId = current?.activeAccountId ?? '';
  const keeper =
    (requested ? accounts.find((item) => item.accountId === requested) : undefined) ??
    (fallbackId ? accounts.find((item) => item.accountId === fallbackId) : undefined) ??
    accounts[0];
  const nextAccounts = keeper ? [keeper] : [];
  const activeAccountId = keeper?.accountId ?? '';
  const vault: AccountVaultV2 = { version: 2, activeAccountId, accounts: nextAccounts };
  return { vault, vaultJson: serializeAccountsVaultV2(vault), compatV1Json: buildV1CompatMirrorFromVaultV2(vault) };
}

export function selectActiveAccountVaultV2(
  existingRaw: string | null | undefined,
  accountId: string,
): AccountsVaultV2WriteResult | null {
  const current = parseAccountsVaultV2(existingRaw);
  if (!current || !current.accounts.some((item) => item.accountId === accountId)) return null;
  const vault: AccountVaultV2 = { version: 2, activeAccountId: accountId, accounts: current.accounts };
  return { vault, vaultJson: serializeAccountsVaultV2(vault), compatV1Json: buildV1CompatMirrorFromVaultV2(vault) };
}
