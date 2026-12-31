import type { VendorId } from '@botflow/core/protocol';
import { t } from '../../../lib/i18n/index.svelte';
import { callSettingsRpc } from '../../../bindings/actions/settings_rpc_actions';
import { catalogStore } from '../../../bindings/catalog.svelte';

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

export async function checkVendorEnvironment(vendor: VendorId): Promise<string> {
  const [envRes] = await Promise.allSettled([
    callSettingsRpc<EnvCheckReply>('acct.env.check', { vendor }),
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
