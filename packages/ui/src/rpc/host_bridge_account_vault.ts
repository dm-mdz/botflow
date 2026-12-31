/**
 * BF-836 L0 RPC & host-bridge account vault helpers (0 Svelte, 0 L1 state imports).
 * Covers BE 4624/6441..6444 LinkIDs, Mobile bf_accounts_vault_v2 + v1 compat mirror,
 * and Electron desktop account partition IPC wrappers.
 */
import { FRAME_FLAGS } from '@botflow/core/protocol';
import {
  ACCOUNTS_VAULT_V2_KEY, PAIRED_PRIMARY_V1_KEY, pruneInactiveAccountVaultV2Entries,
  readAccountsVaultV2, removeAccountVaultV2Entry, selectActiveAccountVaultV2,
  serializeAccountsVaultV2, upsertAccountVaultV2Entry,
  type AccountVaultV2, type AccountVaultV2Entry, type HostAccountPartitionWipeResult, type HostOpResult,
} from '@botflow/core/transport';
import { rpcClient } from './client';
import {
  buildRpcHttpRequest, clearSensitiveObject, executeHttpRpcTransport, RpcError,
  STALE_SESSION_EPOCH_ERR, wipeBytes, type AnyRpcMethodName, type RpcCallOptions,
} from './http_transport';
import type { BfHostApi } from './host_bridge_types';

export const ACCOUNT_RPC_LINK_IDS = {
  'sec.vault.unlock': 4624,
  'dev.account.list': 6441,
  'dev.account.add': 6442,
  'dev.account.switch': 6443,
  'dev.account.remove': 6444,
} as const;

export type AccountRpcMethod = keyof typeof ACCOUNT_RPC_LINK_IDS;

const SENSITIVE_ACCOUNT_METHODS: ReadonlySet<AccountRpcMethod> = new Set([
  'sec.vault.unlock', 'dev.account.add', 'dev.account.switch', 'dev.account.remove',
]);

let accountRpcSeq = 900_000;

export async function callAccountRpc<T = Record<string, unknown>>(
  method: AccountRpcMethod,
  params: Record<string, unknown> = {},
  opts?: RpcCallOptions & { barrierSignal?: AbortSignal },
): Promise<T> {
  const linkId = ACCOUNT_RPC_LINK_IDS[method];
  const isSensitive = SENSITIVE_ACCOUNT_METHODS.has(method);
  const frameFlags = isSensitive ? FRAME_FLAGS.DM_FRAME_F_SENSITIVE : 0;
  const reqEpoch = rpcClient.getSessionEpoch();
  const payload = isSensitive ? { ...params } : params;
  const req = buildRpcHttpRequest(
    accountRpcSeq++, method as unknown as AnyRpcMethodName, linkId, payload, frameFlags, opts, isSensitive,
  );
  req.sessionEpoch = reqEpoch;
  req.getCurrentSessionEpoch = () => rpcClient.getSessionEpoch();
  req.barrierSignal = opts?.barrierSignal;
  try {
    const resp = await executeHttpRpcTransport(req);
    if (reqEpoch !== rpcClient.getSessionEpoch()) throw new RpcError(method, STALE_SESSION_EPOCH_ERR);
    if (!resp.ok) {
      throw new RpcError(method, resp.error ?? { code: -1, name: 'RPC_FAILED', message: `RPC ${method} failed` });
    }
    return (resp.result ?? {}) as T;
  } finally {
    if (isSensitive) { clearSensitiveObject(payload); wipeBytes(req.bodyBytes); }
  }
}

interface AccountDesktopHostLike {
  nativeSecureStorageGet?(key: string): Promise<string | null>;
  nativeSecureStorageSet?(key: string, value: string): Promise<HostOpResult>;
  setActiveAccount?(accountId: string | null): Promise<HostOpResult>;
  disposeAccountViews?(clearStorage?: boolean): Promise<HostOpResult>;
  disposeAccountBrowserPools?(clearStorage?: boolean): Promise<HostOpResult>;
  wipeAccountPartitions?(accountId: string): Promise<HostAccountPartitionWipeResult>;
}

const AUTH_TOKEN_KEY = 'bf_auth_token';

function mergeV1FallbackAuthToken(v1Raw: string | null, tokenRaw: string | null): string | null {
  if (!v1Raw || !v1Raw.trim()) return v1Raw;
  const tok = typeof tokenRaw === 'string' ? tokenRaw.trim() : '';
  if (!tok) return v1Raw;
  try {
    const parsed = JSON.parse(v1Raw) as Record<string, unknown>;
    if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) return v1Raw;
    if (typeof parsed.authToken === 'string' && parsed.authToken.trim()) return v1Raw;
    return JSON.stringify({ ...parsed, authToken: tok });
  } catch {
    return v1Raw;
  }
}

export function createAccountVaultHostMethods(resolveHost: () => Partial<BfHostApi> | undefined) {
  const host = (): AccountDesktopHostLike | undefined => resolveHost() as AccountDesktopHostLike | undefined;
  const readRaw = async (key: string): Promise<string | null> => {
    const fn = host()?.nativeSecureStorageGet;
    return typeof fn === 'function' ? fn(key).catch(() => null) : null;
  };
  const readVault = async (): Promise<AccountVaultV2 | null> => {
    const [v2Raw, v1Raw, tokenRaw] = await Promise.all([
      readRaw(ACCOUNTS_VAULT_V2_KEY),
      readRaw(PAIRED_PRIMARY_V1_KEY),
      readRaw(AUTH_TOKEN_KEY),
    ]);
    return readAccountsVaultV2(v2Raw, mergeV1FallbackAuthToken(v1Raw, tokenRaw));
  };
  const readVaultJson = async (): Promise<string | null> => {
    const cur = await readVault();
    return cur ? serializeAccountsVaultV2(cur) : null;
  };
  const writeVaultAndMirror = async (vault: AccountVaultV2, vaultJson: string, compatV1Json: string | null): Promise<void> => {
    const setFn = host()?.nativeSecureStorageSet;
    if (typeof setFn !== 'function') return;
    const active = vault.accounts.find((a) => a.accountId === vault.activeAccountId) ?? vault.accounts[0];
    await setFn(ACCOUNTS_VAULT_V2_KEY, vaultJson);
    await setFn(PAIRED_PRIMARY_V1_KEY, compatV1Json ?? '');
    await setFn(AUTH_TOKEN_KEY, active?.authToken ?? '');
  };
  return {
    readAccountsVaultV2: (): Promise<AccountVaultV2 | null> => readVault(),
    async upsertAccountVaultV2(entry: AccountVaultV2Entry, setActive = true): Promise<AccountVaultV2> {
      const res = upsertAccountVaultV2Entry(await readVaultJson(), entry, setActive);
      await writeVaultAndMirror(res.vault, res.vaultJson, res.compatV1Json);
      return res.vault;
    },
    async selectActiveAccountVaultV2(accountId: string): Promise<AccountVaultV2 | null> {
      const res = selectActiveAccountVaultV2(await readVaultJson(), accountId);
      if (!res) return null;
      await writeVaultAndMirror(res.vault, res.vaultJson, res.compatV1Json);
      return res.vault;
    },
    async deleteAccountVaultV2Entry(accountId: string): Promise<AccountVaultV2> {
      const res = removeAccountVaultV2Entry(await readVaultJson(), accountId);
      await writeVaultAndMirror(res.vault, res.vaultJson, res.compatV1Json);
      return res.vault;
    },
    async pruneInactiveMobileVaultAccounts(keepAccountId?: string | null): Promise<AccountVaultV2> {
      const res = pruneInactiveAccountVaultV2Entries(await readVaultJson(), keepAccountId);
      await writeVaultAndMirror(res.vault, res.vaultJson, res.compatV1Json);
      return res.vault;
    },
    setDesktopActiveAccount: (accountId: string | null): Promise<HostOpResult> => host()?.setActiveAccount?.(accountId) ?? Promise.resolve({ ok: true }),
    disposeDesktopAccountViews: (clearStorage = false): Promise<HostOpResult> => (host()?.disposeAccountViews ?? host()?.disposeAccountBrowserPools)?.(clearStorage) ?? Promise.resolve({ ok: true }),
    wipeDesktopAccountPartitions: (accountId: string): Promise<HostAccountPartitionWipeResult> => host()?.wipeAccountPartitions?.(accountId) ?? Promise.resolve({ ok: true, wipedPartitions: [] }),
  };
}
