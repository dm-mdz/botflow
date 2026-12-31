import { PROXY_TEMPLATES, PROXY_TEMPLATE_BY_ID, type ProxyTemplateItem, type VendorId } from '@botflow/core/protocol';
import {
  normalizeProxyAuthMode, normalizeProxyProtocol, toWireProxyProtocol,
  type ProxyAuthMode, type ProxyProtocol, type ProxyUpstreamItem, type ProxyUpstreamTestResult,
} from '../../../bindings/acct_usage.svelte';
import { isLanOrLocalUrl } from '../../../bindings/acct_usage_helpers';
import { parseModelMapJson } from './provider_helpers';

export const PROXY_VENDOR_OPTIONS: ReadonlyArray<{ id: VendorId; label: string }> = [
  { id: 'claude', label: 'Claude' }, { id: 'codex', label: 'Codex' }, { id: 'deepseek', label: 'DeepSeek' },
  { id: 'gemini', label: 'Gemini' }, { id: 'agy', label: 'AGY' }, { id: 'opencode', label: 'OpenCode' },
  { id: 'qwen', label: 'Qwen Code' }, { id: 'kimi', label: 'Kimi Code' },
];

export const PROXY_ALL_VENDORS: readonly VendorId[] = PROXY_VENDOR_OPTIONS.map((v) => v.id);

export const PROXY_PROTOCOL_OPTIONS: ReadonlyArray<{
  id: 'anthropic_compat' | 'openai_compat' | 'gemini_compat'; labelZh: string; labelEn: string;
}> = [
  { id: 'anthropic_compat', labelZh: 'Anthropic 兼容', labelEn: 'Anthropic Compat' },
  { id: 'openai_compat', labelZh: 'OpenAI 兼容', labelEn: 'OpenAI Compat' },
  { id: 'gemini_compat', labelZh: 'Gemini 兼容', labelEn: 'Gemini Compat' },
];

const GROUP_ORDER = ['zhipu', 'minimax', 'doubao', 'xai', 'dashscope', 'kimi', 'openrouter', 'newapi'] as const;
const GROUP_LABELS: Readonly<Record<string, readonly [string, string]>> = {
  zhipu: ['智谱 GLM', 'Zhipu GLM'], minimax: ['MiniMax', 'MiniMax'],
  doubao: ['字节豆包 / 火山方舟', 'ByteDance Doubao / Ark'], xai: ['xAI Grok', 'xAI Grok'],
  dashscope: ['阿里云百炼 / DashScope Qwen', 'Alibaba DashScope Qwen'], kimi: ['月之暗面 Moonshot / Kimi', 'Moonshot / Kimi'],
  openrouter: ['OpenRouter', 'OpenRouter'], newapi: ['NewAPI / OneAPI 聚合网关', 'NewAPI / OneAPI Gateway'],
  deepseek: ['DeepSeek', 'DeepSeek'], custom: ['自定义', 'Custom'],
};

export interface ProxyTemplateGroup {
  readonly group: string; readonly labelZh: string; readonly labelEn: string; readonly items: readonly ProxyTemplateItem[];
}

export interface ProxyTemplateFormPatch {
  readonly templateId: string; readonly protocol: 'anthropic_compat' | 'openai_compat' | 'gemini_compat';
  readonly vendor: VendorId; readonly name: string; readonly baseUrl: string;
  readonly authMode: 'bearer' | 'x-api-key' | 'query'; readonly modelMapText: string; readonly allowSelfSigned: boolean;
}

export interface ProxyFormInitialValues extends Omit<ProxyTemplateFormPatch, 'authMode'> {
  readonly authMode: ProxyAuthMode; readonly priority: number; readonly weight: number;
  readonly enabled: boolean; readonly cbFailThreshold: number; readonly cbCooldownMs: number;
}

export function buildProxyTemplateGroups(): readonly ProxyTemplateGroup[] {
  const byGroup = new Map<string, ProxyTemplateItem[]>();
  for (const item of PROXY_TEMPLATES) {
    const list = byGroup.get(item.group) ?? [];
    list.push(item);
    byGroup.set(item.group, list);
  }
  const ordered = [
    ...GROUP_ORDER.filter((g) => byGroup.has(g)),
    ...[...byGroup.keys()].filter((g) => !(GROUP_ORDER as readonly string[]).includes(g)),
  ];
  return ordered.map((group) => {
    const [labelZh, labelEn] = GROUP_LABELS[group] ?? [group, group];
    return { group, labelZh, labelEn, items: byGroup.get(group) ?? [] };
  });
}

export const getProxyTemplateById = (id: string | undefined | null): ProxyTemplateItem | null => {
  const key = String(id ?? '').trim();
  return key ? (PROXY_TEMPLATE_BY_ID[key] ?? null) : null;
};

export function formatProxyProtocolBadge(protocol: ProxyProtocol | string, en: boolean): string {
  const wire = toWireProxyProtocol(protocol);
  const found = PROXY_PROTOCOL_OPTIONS.find((p) => p.id === wire);
  return found ? (en ? found.labelEn : found.labelZh) : wire;
}

export function buildFormPatchFromTemplate(tpl: ProxyTemplateItem, currentName: string, fallbackVendor: VendorId): ProxyTemplateFormPatch {
  const s = tpl.default_vendor.trim().toLowerCase() as VendorId;
  const mapObj = tpl.default_model_map ?? {};
  return {
    templateId: tpl.id, protocol: toWireProxyProtocol(tpl.protocol),
    vendor: PROXY_ALL_VENDORS.includes(s) ? s : fallbackVendor,
    name: currentName.trim() ? currentName : tpl.label, baseUrl: tpl.base_url || '',
    authMode: normalizeProxyAuthMode(tpl.auth_mode),
    modelMapText: Object.keys(mapObj).length > 0 ? JSON.stringify(mapObj, null, 2) : '{}',
    allowSelfSigned: Boolean(tpl.allow_self_signed),
  };
}

export function applySuggestedModelToMapJson(rawJson: string, modelId: string): string {
  const parsed = parseModelMapJson(rawJson);
  return JSON.stringify({ ...(parsed.error ? {} : parsed.map), '*': modelId }, null, 2);
}

export function formatProxyTestSummary(res: ProxyUpstreamTestResult, tr: (zh: string) => string): { ok: boolean; text: string } {
  const isAuthErr = res.error === 'auth_failed' || res.httpStatus === 401 || res.httpStatus === 403;
  const head = isAuthErr ? `${tr('鉴权失败')} (auth_failed)` : res.reachable ? tr('连通性正常') : tr('连通性失败');
  const parts = [
    head, res.httpStatus ? `HTTP ${res.httpStatus}` : '', res.latencyMs !== undefined ? `${res.latencyMs}ms` : '',
    res.tlsVersion ?? '', !res.reachable && !isAuthErr && res.error ? res.error : '',
  ].filter(Boolean);
  return { ok: res.reachable && !isAuthErr, text: parts.join(' · ') };
}

export function validateProxyUpstreamFields(
  input: { name: string; baseUrl: string; priority: number; weight: number; cbFailThreshold: number; cbCooldownMs: number; modelMapText: string },
  tr: (zh: string) => string,
): { map: Record<string, string> | null; error: string | null } {
  if (!input.name.trim()) return { map: null, error: tr('请输入上游名称') };
  if (!/^https?:\/\/\S+$/i.test(input.baseUrl.trim())) return { map: null, error: tr('Base URL 必须以 http:// 或 https:// 开头') };
  const checks: ReadonlyArray<readonly [number, number, number, string]> = [
    [input.priority, 1, 1000, '优先级必须在 1 到 1000 之间'],
    [input.weight, 1, 1000, '权重必须在 1 到 1000 之间'],
    [input.cbFailThreshold, 1, 20, '熔断失败阈值必须在 1 到 20 之间'],
    [input.cbCooldownMs, 1000, 600000, '熔断冷却时间必须在 1000 到 600000 毫秒之间'],
  ];
  for (const [val, min, max, msg] of checks) {
    if (!Number.isInteger(val) || val < min || val > max) return { map: null, error: tr(msg) };
  }
  const parsed = parseModelMapJson(input.modelMapText);
  return parsed.error ? { map: null, error: tr(parsed.error) } : { map: parsed.map, error: null };
}

export function buildInitialProxyFormValues(editing: ProxyUpstreamItem | null, defaultVendor: VendorId): ProxyFormInitialValues {
  const rawUrl = editing?.baseUrl ?? '';
  return {
    templateId: editing?.templateId ?? '', vendor: editing?.vendor ?? defaultVendor,
    protocol: toWireProxyProtocol(editing?.protocol ?? 'openai_compat'), name: editing?.name ?? '',
    baseUrl: rawUrl, authMode: normalizeProxyAuthMode(editing?.authMode ?? 'bearer'),
    priority: editing?.priority ?? 100, weight: editing?.weight ?? 100, enabled: editing?.enabled ?? true,
    allowSelfSigned: Boolean(editing?.allowSelfSigned && isLanOrLocalUrl(rawUrl)),
    cbFailThreshold: editing?.cbFailThreshold ?? 3, cbCooldownMs: editing?.cbCooldownMs ?? 30000,
    modelMapText: editing ? editing.modelMapRaw || '{}' : '{}',
  };
}

export { normalizeProxyAuthMode, normalizeProxyProtocol, toWireProxyProtocol };
export type { ProxyAuthMode, ProxyProtocol, ProxyTemplateItem };
