import { rpcClient } from '../../rpc/client';
import {
  normalizeStdioCommandArgs,
  type McpConnectionItem,
  type PromptMode,
  type PromptTemplateItem,
  type SkillItem,
  type ToolsWorkspaceState,
} from './tools-data';

interface RawAssetRow {
  id?: number | string;
  kind?: string;
  name?: string;
  spec_json?: string;
  content_json?: string;
  description?: string;
  configSummary?: string;
}

function toStringRecord(raw: unknown): Record<string, string> | undefined {
  if (!raw || typeof raw !== 'object' || Array.isArray(raw)) return undefined;
  const out: Record<string, string> = {};
  for (const [k, v] of Object.entries(raw as Record<string, unknown>)) {
    if (k.trim()) out[k] = String(v ?? '');
  }
  return Object.keys(out).length > 0 ? out : undefined;
}

export function buildMcpSpecJson(item: McpConnectionItem): Record<string, unknown> {
  const base: Record<string, unknown> = { ...(item.rawSpec ?? {}) };
  delete base.scope;
  const transport = item.transport;
  if (transport === 'http' || transport === 'sse') {
    const url = (item.url || item.command || '').trim();
    delete base.command;
    delete base.args;
    return {
      ...base,
      transport,
      enabled: item.enabled,
      url,
      ...(item.headers && Object.keys(item.headers).length > 0 ? { headers: item.headers } : {}),
    };
  }
  const normalized = normalizeStdioCommandArgs(item.command, item.args);
  delete base.url;
  return {
    ...base,
    transport: 'stdio',
    enabled: item.enabled,
    command: normalized.command,
    args: normalized.args,
    ...(item.env && Object.keys(item.env).length > 0 ? { env: item.env } : {}),
  };
}

export function buildSkillSpecJson(item: SkillItem): Record<string, unknown> {
  const base: Record<string, unknown> = { ...(item.rawSpec ?? {}) };
  delete base.scope;
  return {
    ...base,
    enabled: item.enabled,
    summary: item.summary,
    trigger_name: item.triggerName?.trim() || item.name,
    ...(item.contentOrPath ? { content_or_path: item.contentOrPath } : {}),
  };
}

export function buildPromptSpecJson(item: PromptTemplateItem): Record<string, unknown> {
  const base: Record<string, unknown> = { ...(item.rawSpec ?? {}) };
  delete base.scope;
  const mode: PromptMode = item.mode === 'system_append' ? 'system_append' : 'slash_template';
  return {
    ...base,
    enabled: item.enabled !== false,
    category: item.category || '通用',
    content: item.content,
    mode,
  };
}

export async function mergeAssetsFromC(
  current: ToolsWorkspaceState,
): Promise<ToolsWorkspaceState | null> {
  const res = await rpcClient.call<{ assets?: RawAssetRow[]; items?: RawAssetRow[] }>(
    'acct.asset.list',
    {},
  );
  const rows = Array.isArray(res?.assets)
    ? res.assets
    : Array.isArray(res?.items)
      ? res.items
      : [];
  if (rows.length === 0) return null;

  const mcpList: McpConnectionItem[] = [...current.mcpList];
  const skills: SkillItem[] = [...current.skills];
  const prompts: PromptTemplateItem[] = [...current.prompts];

  for (const a of rows) {
    if (!a.name || !a.kind) continue;
    const rawJsonText = typeof a.spec_json === 'string' ? a.spec_json : a.content_json;
    let spec: Record<string, unknown> = {};
    let rawSpecInvalid = false;
    if (rawJsonText && rawJsonText.trim()) {
      try {
        const parsed: unknown = JSON.parse(rawJsonText);
        if (parsed && typeof parsed === 'object' && !Array.isArray(parsed)) {
          spec = parsed as Record<string, unknown>;
        } else {
          rawSpecInvalid = true;
        }
      } catch {
        rawSpecInvalid = true;
      }
    }
    const coreIdNum = Number(a.id);
    const coreAssetId = Number.isFinite(coreIdNum) && coreIdNum > 0 ? coreIdNum : undefined;
    if (a.kind === 'mcp') {
      const existingIdx = mcpList.findIndex((m) => m.name === a.name);
      const rawTr = String(spec.transport ?? spec.type ?? '').toLowerCase();
      const url = typeof spec.url === 'string' ? spec.url : '';
      const transport: 'stdio' | 'sse' | 'http' =
        rawTr === 'http' ? 'http' : rawTr === 'sse' ? 'sse' : url ? 'sse' : 'stdio';
      const cmdPart =
        typeof spec.command === 'string'
          ? spec.command
          : typeof a.configSummary === 'string'
            ? a.configSummary
            : '';
      const args = Array.isArray(spec.args) ? spec.args.map(String) : undefined;
      const env = toStringRecord(spec.env);
      const headers = toStringRecord(spec.headers ?? spec.http_headers);
      const stdioNorm =
        transport === 'stdio' ? normalizeStdioCommandArgs(cmdPart, args) : null;
      const nextItem: McpConnectionItem = {
        id: existingIdx >= 0 ? mcpList[existingIdx]!.id : `c-mcp-${a.name}`,
        ...(coreAssetId ? { coreAssetId } : {}),
        name: a.name,
        command: transport === 'stdio' ? stdioNorm!.command : url || cmdPart,
        ...(transport === 'stdio'
          ? { args: stdioNorm!.args }
          : args
            ? { args }
            : {}),
        ...(url ? { url } : {}),
        ...(env ? { env } : {}),
        ...(headers ? { headers } : {}),
        transport,
        projId: 'all',
        scope: 'all',
        enabled: spec.enabled !== false,
        source: 'local',
        ...(!rawSpecInvalid && Object.keys(spec).length > 0 ? { rawSpec: spec } : {}),
        ...(rawSpecInvalid ? { rawSpecInvalid: true } : {}),
      };
      if (existingIdx >= 0) mcpList[existingIdx] = { ...mcpList[existingIdx]!, ...nextItem };
      else mcpList.push(nextItem);
    } else if (a.kind === 'skill') {
      const existingIdx = skills.findIndex((s) => s.name === a.name);
      const nextItem: SkillItem = {
        id: existingIdx >= 0 ? skills[existingIdx]!.id : `c-skill-${a.name}`,
        ...(coreAssetId ? { coreAssetId } : {}),
        name: a.name,
        kind: 'imported',
        summary:
          typeof spec.summary === 'string'
            ? spec.summary
            : typeof a.description === 'string' && a.description
              ? a.description
              : a.name,
        ...(typeof spec.trigger_name === 'string' ? { triggerName: spec.trigger_name } : {}),
        ...(typeof spec.content_or_path === 'string'
          ? { contentOrPath: spec.content_or_path }
          : {}),
        projId: 'all',
        scope: 'all',
        enabled: spec.enabled !== false,
        ...(!rawSpecInvalid && Object.keys(spec).length > 0 ? { rawSpec: spec } : {}),
        ...(rawSpecInvalid ? { rawSpecInvalid: true } : {}),
      };
      if (existingIdx >= 0) skills[existingIdx] = { ...skills[existingIdx]!, ...nextItem };
      else skills.push(nextItem);
    } else if (a.kind === 'prompt') {
      const existingIdx = prompts.findIndex((p) => p.title === a.name);
      const mode: PromptMode = spec.mode === 'system_append' ? 'system_append' : 'slash_template';
      const nextItem: PromptTemplateItem = {
        id: existingIdx >= 0 ? prompts[existingIdx]!.id : `c-prompt-${a.name}`,
        ...(coreAssetId ? { coreAssetId } : {}),
        title: a.name,
        category: typeof spec.category === 'string' ? spec.category : '通用',
        content:
          typeof spec.content === 'string'
            ? spec.content
            : typeof a.description === 'string'
              ? a.description
              : '',
        mode,
        enabled: spec.enabled !== false,
        projId: 'all',
        scope: 'all',
        ...(!rawSpecInvalid && Object.keys(spec).length > 0 ? { rawSpec: spec } : {}),
        ...(rawSpecInvalid ? { rawSpecInvalid: true } : {}),
      };
      if (existingIdx >= 0) prompts[existingIdx] = { ...prompts[existingIdx]!, ...nextItem };
      else prompts.push(nextItem);
    }
  }
  return { ...current, mcpList, skills, prompts };
}

export async function upsertAssetToC(
  kind: 'mcp' | 'skill' | 'prompt',
  name: string,
  spec: unknown,
  coreAssetId?: number,
): Promise<number | null> {
  const safeName = name.replace(/[\\/:]/g, '_').trim();
  if (!safeName) return null;
  try {
    const res = await rpcClient.call<{ ok?: boolean; id?: number }>('acct.asset.upsert', {
      ...(coreAssetId && coreAssetId > 0 ? { id: coreAssetId } : {}),
      kind,
      name: safeName,
      source: 'user',
      spec_json: JSON.stringify(spec),
    });
    const id = Number(res?.id ?? coreAssetId ?? 0);
    return Number.isFinite(id) && id > 0 ? id : 0;
  } catch {
    return null;
  }
}

type AssetItemByKind = {
  mcp: McpConnectionItem;
  skill: SkillItem;
  prompt: PromptTemplateItem;
};

export async function upsertSingleAssetToC<K extends keyof AssetItemByKind>(
  kind: K,
  item: AssetItemByKind[K],
): Promise<number | null> {
  if (kind === 'mcp') {
    const m = item as McpConnectionItem;
    return upsertAssetToC('mcp', m.name, buildMcpSpecJson(m), m.coreAssetId);
  }
  if (kind === 'skill') {
    const s = item as SkillItem;
    return upsertAssetToC('skill', s.name, buildSkillSpecJson(s), s.coreAssetId);
  }
  const p = item as PromptTemplateItem;
  return upsertAssetToC('prompt', p.title, buildPromptSpecJson(p), p.coreAssetId);
}

export async function syncAssetAssignmentToC(
  coreAssetId: number,
  projId: string | 'all',
  scope: string,
): Promise<void> {
  if (!Number.isFinite(coreAssetId) || coreAssetId <= 0) return;
  const pid = projId === 'all' ? 0 : Number(projId) || 0;
  const bid = scope === 'all' ? 0 : Number(scope) || 0;
  try {
    await rpcClient.call('acct.asset.assign', {
      asset_id: coreAssetId,
      proj_id: pid,
      bot_id: bid,
      enabled: true,
    });
  } catch {
    // Non-fatal if offline or backend skips
  }
}

export async function deleteAssetFromC(coreAssetId: number): Promise<boolean> {
  if (!Number.isFinite(coreAssetId) || coreAssetId <= 0) return false;
  try {
    await rpcClient.call('acct.asset.delete', { asset_id: coreAssetId, id: coreAssetId });
    return true;
  } catch {
    return false;
  }
}

export async function importMcpEntriesToC(
  entries: readonly McpConnectionItem[],
  existingList: readonly McpConnectionItem[],
): Promise<{
  addedItems: McpConnectionItem[];
  skippedNames: string[];
  failedNames: string[];
}> {
  const existingNames = new Set(existingList.map((m) => m.name.trim().toLowerCase()));
  const addedItems: McpConnectionItem[] = [];
  const skippedNames: string[] = [];
  const failedNames: string[] = [];

  for (const item of entries) {
    const key = item.name.trim().toLowerCase();
    if (!key || existingNames.has(key)) {
      if (item.name.trim()) skippedNames.push(item.name.trim());
      continue;
    }
    const cid = await upsertSingleAssetToC('mcp', item);
    if (cid === null) {
      failedNames.push(item.name);
      continue;
    }
    existingNames.add(key);
    addedItems.push(cid > 0 ? { ...item, coreAssetId: cid } : item);
  }
  return { addedItems, skippedNames, failedNames };
}

export function createLocalGitMcpItem(
  projId: McpConnectionItem['projId'],
  scope: string,
): McpConnectionItem {
  return {
    id: `mcp-local-${Date.now()}`,
    name: 'local-git',
    command: 'npx',
    args: ['-y', '@modelcontextprotocol/server-git'],
    transport: 'stdio',
    projId,
    scope,
    enabled: true,
    source: 'local',
  };
}
