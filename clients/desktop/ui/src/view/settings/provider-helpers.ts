import type { VendorId } from '../../gen/vendors.gen';
import { t } from '../../lib/i18n/index.svelte';
import { rpcClient } from '../../rpc/client';
import { acctUsageStore, type ProviderAccount } from '../../stores/acct_usage.svelte';
import { catalogStore } from '../../stores/catalog.svelte';

export interface EnvCheckReply {
  conflicts?: Array<{ key?: string; vendor?: string; message?: string }>;
  detected?: string[];
  ok?: boolean;
}

export function parseModelMapJson(raw: string): { map: Record<string, string>; error?: string } {
  const trimmed = raw.trim();
  if (!trimmed) return { map: {} };
  try {
    const parsed: unknown = JSON.parse(trimmed);
    if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) {
      return { map: {}, error: t('模型别名映射必须是 JSON 对象') };
    }
    const out: Record<string, string> = {};
    for (const [k, v] of Object.entries(parsed as Record<string, unknown>)) {
      if (typeof v !== 'string') {
        return { map: {}, error: t('模型映射值必须为字符串') };
      }
      if (k.trim() && v.trim()) out[k.trim()] = v.trim();
    }
    return { map: out };
  } catch {
    return { map: {}, error: t('模型映射 JSON 格式无效') };
  }
}

/**
 * Maps legacy v2 `acct.provider.switch` directly to P3 `acct.provider.activate`.
 */
export async function switchProviderAccount(providerId: number, vendor: VendorId): Promise<void> {
  await acctUsageStore.activateProvider(providerId, vendor);
}

/**
 * Maps legacy v2 `acct.provider.probe` directly to P3 `acct.quota.probe` + `tool.diag.harness`.
 */
export async function probeProviderAccount(prov: ProviderAccount): Promise<string> {
  const t0 = typeof performance !== 'undefined' ? performance.now() : Date.now();
  const [quotaRes, diagRes] = await Promise.allSettled([
    rpcClient.call<{ buckets?: Array<{ used?: number; limit?: number }> }>('acct.quota.probe', {
      provider_id: prov.id,
      vendor: prov.vendor,
    }),
    rpcClient.call<Record<string, unknown>>('tool.diag.harness', { vendor: prov.vendor }),
  ]);
  const ttfbMs = Math.max(
    0,
    Math.round((typeof performance !== 'undefined' ? performance.now() : Date.now()) - t0),
  );
  const ok = quotaRes.status === 'fulfilled' || diagRes.status === 'fulfilled';
  acctUsageStore.setProbe({
    providerId: prov.id,
    ttfbMs,
    ok,
    checkedAt: Date.now(),
  });
  if (ok) {
    return t('测速可达：{code}{ms} ms', { code: '', ms: ttfbMs });
  }
  return t('测速失败：节点不可达');
}

export async function checkVendorEnvironment(vendor: VendorId): Promise<string> {
  const [envRes] = await Promise.allSettled([
    rpcClient.call<EnvCheckReply>('acct.env.check', { vendor }),
    catalogStore.refreshCatalog(true),
  ]);
  if (envRes.status === 'rejected') {
    throw envRes.reason;
  }
  const res = envRes.value;
  const conflicts = Array.isArray(res?.conflicts) ? res.conflicts : [];
  if (conflicts.length > 0) {
    const names = conflicts
      .map((c) => c.key ?? c.message ?? '')
      .filter((s) => s.length > 0)
      .join(', ');
    return names
      ? t('环境检测发现 {count} 项变量冲突：{names}', { count: conflicts.length, names })
      : t('环境检测发现 {count} 项变量冲突', { count: conflicts.length });
  }
  const detected = Array.isArray(res?.detected) ? res.detected.length : 0;
  return detected > 0
    ? t('环境检测正常：已发现 {count} 项本机凭据配置', { count: detected })
    : t('环境检测通过：未发现冲突环境变量');
}
