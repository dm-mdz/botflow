import { callWorkbenchRpc } from '../../../bindings/actions/workbench_rpc_actions';
import {
  normalizeStdioCommandArgs, resolveMcpTransport, toStringRecord,
  type McpConnectionItem, type PromptMode, type PromptTemplateItem, type SkillItem, type ToolsWorkspaceState,
} from './tools_data';

interface RawAssetRow {
  id?: number | string; kind?: string; name?: string; spec_json?: string;
  content_json?: string; description?: string; configSummary?: string;
}

export const normalizeMcpNameKey = (name: string): string => name.trim().toLowerCase();

export function normalizeMcpEndpointSignature(
  item: { transport?: string; command?: string; url?: string; args?: readonly string[] },
): string {
  const tr = String(item.transport ?? 'stdio').trim().toLowerCase() || 'stdio';
  if (tr === 'http' || tr === 'sse') {
    const ep = String(item.url || item.command || '').trim().replace(/\/+$/, '').toLowerCase();
    return ep ? `${tr}|${ep}` : '';
  }
  const norm = normalizeStdioCommandArgs(String(item.command ?? ''), item.args ? [...item.args] : undefined);
  const cmd = norm.command.trim();
  const args = norm.args.map((a) => a.trim()).filter(Boolean).join(' ');
  return cmd ? `stdio|${cmd}${args ? ` ${args}` : ''}` : '';
}

function baseSpec(rawSpec?: Record<string, unknown>): Record<string, unknown> {
  const base: Record<string, unknown> = { ...(rawSpec ?? {}) };
  delete base.scope;
  return base;
}

export function buildMcpSpecJson(item: McpConnectionItem): Record<string, unknown> {
  const base = baseSpec(item.rawSpec);
  if (item.transport === 'http' || item.transport === 'sse') {
    delete base.command;
    delete base.args;
    return {
      ...base, transport: item.transport, enabled: item.enabled, url: (item.url || item.command || '').trim(),
      ...(item.headers && Object.keys(item.headers).length > 0 ? { headers: item.headers } : {}),
    };
  }
  const norm = normalizeStdioCommandArgs(item.command, item.args);
  delete base.url;
  return {
    ...base, transport: 'stdio', enabled: item.enabled, command: norm.command, args: norm.args,
    ...(item.env && Object.keys(item.env).length > 0 ? { env: item.env } : {}),
  };
}

export const buildSkillSpecJson = (item: SkillItem): Record<string, unknown> => ({
  ...baseSpec(item.rawSpec), enabled: item.enabled, summary: item.summary,
  trigger_name: item.triggerName?.trim() || item.name,
  ...(item.contentOrPath ? { content_or_path: item.contentOrPath } : {}),
});

export const buildPromptSpecJson = (item: PromptTemplateItem): Record<string, unknown> => ({
  ...baseSpec(item.rawSpec), enabled: item.enabled !== false, category: item.category || '通用',
  content: item.content, mode: (item.mode === 'system_append' ? 'system_append' : 'slash_template') as PromptMode,
});

function parseRawSpec(rawJsonText: unknown): { spec: Record<string, unknown>; rawSpecInvalid: boolean } {
  if (typeof rawJsonText !== 'string' || !rawJsonText.trim()) return { spec: {}, rawSpecInvalid: false };
  try {
    const parsed: unknown = JSON.parse(rawJsonText);
    if (parsed && typeof parsed === 'object' && !Array.isArray(parsed)) return { spec: parsed as Record<string, unknown>, rawSpecInvalid: false };
  } catch (err) { void err; }
  return { spec: {}, rawSpecInvalid: true };
}

function mergeRowIntoList<T>(list: T[], idx: number, item: T): void {
  if (idx >= 0) list[idx] = { ...list[idx]!, ...item };
  else list.push(item);
}

export function dedupeMcpList(list: readonly McpConnectionItem[]): McpConnectionItem[] {
  const seenNames = new Set<string>();
  const seenEndpoints = new Set<string>();
  return list.filter((item) => {
    const key = normalizeMcpNameKey(item.name);
    const sig = normalizeMcpEndpointSignature(item);
    if ((key && seenNames.has(key)) || (sig && seenEndpoints.has(sig))) return false;
    if (key) seenNames.add(key);
    if (sig) seenEndpoints.add(sig);
    return true;
  });
}

export function dedupeSkillList(list: readonly SkillItem[]): SkillItem[] {
  const seen = new Set<string>();
  return list.filter((item) => {
    const key = item.name.trim().toLowerCase();
    if (!key || seen.has(key)) return false;
    seen.add(key);
    return true;
  });
}

export async function mergeAssetsFromC(current: ToolsWorkspaceState): Promise<ToolsWorkspaceState | null> {
  const res = await callWorkbenchRpc<{ assets?: RawAssetRow[]; items?: RawAssetRow[] }>('acct.asset.list', {});
  const rows = Array.isArray(res?.assets) ? res.assets : Array.isArray(res?.items) ? res.items : [];
  if (rows.length === 0) return null;
  const mcpList: McpConnectionItem[] = dedupeMcpList(current.mcpList);
  const skills: SkillItem[] = dedupeSkillList(current.skills);
  const prompts: PromptTemplateItem[] = [...current.prompts];

  for (const a of rows) {
    if (!a.name || !a.kind) continue;
    const { spec, rawSpecInvalid } = parseRawSpec(typeof a.spec_json === 'string' ? a.spec_json : a.content_json);
    const idNum = Number(a.id);
    const common = {
      ...(Number.isFinite(idNum) && idNum > 0 ? { coreAssetId: idNum } : {}),
      projId: 'all' as const, scope: 'all', enabled: spec.enabled !== false,
      ...(!rawSpecInvalid && Object.keys(spec).length > 0 ? { rawSpec: spec } : {}),
      ...(rawSpecInvalid ? { rawSpecInvalid: true } : {}),
    };
    if (a.kind === 'mcp') {
      const url = typeof spec.url === 'string' ? spec.url : '';
      const transport = resolveMcpTransport(spec.transport ?? spec.type, url);
      const cmdPart = typeof spec.command === 'string' ? spec.command : typeof a.configSummary === 'string' ? a.configSummary : '';
      const args = Array.isArray(spec.args) ? spec.args.map(String) : undefined;
      const env = toStringRecord(spec.env);
      const headers = toStringRecord(spec.headers ?? spec.http_headers);
      const norm = transport === 'stdio' ? normalizeStdioCommandArgs(cmdPart, args) : null;
      const command = transport === 'stdio' ? norm!.command : url || cmdPart;
      const finalArgs = transport === 'stdio' ? norm!.args : args;
      const nameKey = normalizeMcpNameKey(a.name);
      const sig = normalizeMcpEndpointSignature({ transport, command, url, args: finalArgs });
      const idx = mcpList.findIndex((m) => normalizeMcpNameKey(m.name) === nameKey || (sig !== '' && normalizeMcpEndpointSignature(m) === sig));
      mergeRowIntoList(mcpList, idx, {
        ...common, id: idx >= 0 ? mcpList[idx]!.id : `c-mcp-${a.name}`, name: a.name, command, transport, source: 'local',
        ...(finalArgs ? { args: finalArgs } : {}), ...(url ? { url } : {}), ...(env ? { env } : {}), ...(headers ? { headers } : {}),
      });
    } else if (a.kind === 'skill') {
      const skillKey = a.name.trim().toLowerCase();
      const idx = skills.findIndex((s) => s.name.trim().toLowerCase() === skillKey);
      mergeRowIntoList(skills, idx, {
        ...common, id: idx >= 0 ? skills[idx]!.id : `c-skill-${a.name}`, name: a.name, kind: 'imported',
        summary: typeof spec.summary === 'string' ? spec.summary : typeof a.description === 'string' && a.description ? a.description : a.name,
        ...(typeof spec.trigger_name === 'string' ? { triggerName: spec.trigger_name } : {}),
        ...(typeof spec.content_or_path === 'string' ? { contentOrPath: spec.content_or_path } : {}),
      });
    } else if (a.kind === 'prompt') {
      const idx = prompts.findIndex((p) => p.title === a.name);
      mergeRowIntoList(prompts, idx, {
        ...common, id: idx >= 0 ? prompts[idx]!.id : `c-prompt-${a.name}`, title: a.name,
        category: typeof spec.category === 'string' ? spec.category : '通用',
        content: typeof spec.content === 'string' ? spec.content : typeof a.description === 'string' ? a.description : '',
        mode: spec.mode === 'system_append' ? 'system_append' : 'slash_template',
      });
    }
  }
  return { ...current, mcpList: dedupeMcpList(mcpList), skills: dedupeSkillList(skills), prompts };
}

export async function upsertAssetToC(kind: 'mcp' | 'skill' | 'prompt', name: string, spec: unknown, coreAssetId?: number): Promise<number | null> {
  const safeName = name.replace(/[\\/:]/g, '_').trim();
  if (!safeName) return null;
  try {
    const res = await callWorkbenchRpc<{ ok?: boolean; id?: number }>('acct.asset.upsert', {
      ...(coreAssetId && coreAssetId > 0 ? { id: coreAssetId } : {}), kind, name: safeName, source: 'user', spec_json: JSON.stringify(spec),
    });
    const id = Number(res?.id ?? coreAssetId ?? 0);
    return Number.isFinite(id) && id > 0 ? id : 0;
  } catch { return null; }
}

type AssetItemByKind = { mcp: McpConnectionItem; skill: SkillItem; prompt: PromptTemplateItem };

export async function upsertSingleAssetToC<K extends keyof AssetItemByKind>(kind: K, item: AssetItemByKind[K]): Promise<number | null> {
  if (kind === 'mcp') return upsertAssetToC('mcp', (item as McpConnectionItem).name, buildMcpSpecJson(item as McpConnectionItem), item.coreAssetId);
  if (kind === 'skill') return upsertAssetToC('skill', (item as SkillItem).name, buildSkillSpecJson(item as SkillItem), item.coreAssetId);
  const p = item as PromptTemplateItem;
  return upsertAssetToC('prompt', p.title, buildPromptSpecJson(p), p.coreAssetId);
}

export async function syncAssetAssignmentToC(coreAssetId: number, projId: string | 'all', scope: string): Promise<void> {
  if (!Number.isFinite(coreAssetId) || coreAssetId <= 0) return;
  try {
    await callWorkbenchRpc('acct.asset.assign', {
      asset_id: coreAssetId, proj_id: projId === 'all' ? 0 : Number(projId) || 0, bot_id: scope === 'all' ? 0 : Number(scope) || 0, enabled: true,
    });
  } catch (err) { void err; }
}

export async function deleteAssetFromC(coreAssetId: number): Promise<boolean> {
  if (!Number.isFinite(coreAssetId) || coreAssetId <= 0) return false;
  try {
    await callWorkbenchRpc('acct.asset.delete', { asset_id: coreAssetId, id: coreAssetId });
    return true;
  } catch { return false; }
}

export async function importMcpEntriesToC(
  entries: readonly McpConnectionItem[], existingList: readonly McpConnectionItem[],
): Promise<{ addedItems: McpConnectionItem[]; skippedNames: string[]; failedNames: string[] }> {
  const existingNames = new Set(existingList.map((m) => normalizeMcpNameKey(m.name)).filter(Boolean));
  const existingEndpoints = new Set(existingList.map((m) => normalizeMcpEndpointSignature(m)).filter(Boolean));
  const addedItems: McpConnectionItem[] = [];
  const skippedNames: string[] = [];
  const failedNames: string[] = [];
  for (const item of entries) {
    const trimmedName = item.name.trim();
    const key = normalizeMcpNameKey(trimmedName);
    const sig = normalizeMcpEndpointSignature(item);
    if (!key || existingNames.has(key) || (sig !== '' && existingEndpoints.has(sig))) {
      if (trimmedName) skippedNames.push(trimmedName);
      continue;
    }
    const cid = await upsertSingleAssetToC('mcp', item);
    if (cid === null) {
      failedNames.push(item.name);
      continue;
    }
    existingNames.add(key);
    if (sig) existingEndpoints.add(sig);
    addedItems.push(cid > 0 ? { ...item, coreAssetId: cid } : item);
  }
  return { addedItems, skippedNames, failedNames };
}
