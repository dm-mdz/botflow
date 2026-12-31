import { clientDiagRing, extractDiagErr } from '../../../lib/client_diag_ring';
import { t } from '../../../lib/i18n/index.svelte';
import { callWorkbenchRpc } from '../../../bindings/actions/workbench_rpc_actions';
import {
  dedupeMcpList, dedupeSkillList, deleteAssetFromC, importMcpEntriesToC, normalizeMcpEndpointSignature,
  normalizeMcpNameKey, syncAssetAssignmentToC, upsertSingleAssetToC,
} from './tools_c_sync';
import {
  createDefaultToolsState, parseClaudeDesktopMcpJson, resolveMcpTransport,
  type McpConnectionItem, type PromptTemplateItem, type SkillItem,
} from './tools_data';

export type ToolsStateSnapshot = ReturnType<typeof createDefaultToolsState>;
export type HostAssetsScanKind = 'all' | 'mcp' | 'skill';

interface HostScanResp {
  mcp?: Array<{ name?: string; source?: string; transport?: string; command?: string; url?: string; args?: string[]; redacted_keys?: string[] }>;
  skills?: Array<{ name?: string; source?: string; description?: string; path?: string }>;
}

export function assetSignature(kind: 'mcp' | 'skill' | 'prompt', item: McpConnectionItem | SkillItem | PromptTemplateItem): string {
  if (kind === 'mcp') {
    const m = item as McpConnectionItem;
    return JSON.stringify([m.name, m.command, m.transport, m.url ?? '', m.enabled, m.args ?? [], m.env ?? null, m.headers ?? null]);
  }
  if (kind === 'skill') {
    const s = item as SkillItem;
    return JSON.stringify([s.name, s.summary, s.enabled, s.triggerName ?? '', s.contentOrPath ?? '']);
  }
  const p = item as PromptTemplateItem;
  return JSON.stringify([p.title, p.category, p.content, p.mode ?? 'slash_template', p.enabled !== false]);
}

export async function persistChangedToolsAssets<T extends McpConnectionItem | SkillItem | PromptTemplateItem>(
  kind: 'mcp' | 'skill' | 'prompt',
  prevItems: readonly T[],
  nextItems: readonly T[],
): Promise<Record<string, number>> {
  const prevById = new Map(prevItems.map((i) => [i.id, i]));
  const nextIds = new Set(nextItems.map((i) => i.id));
  await Promise.all(prevItems.filter((p) => !nextIds.has(p.id) && p.coreAssetId).map((p) => deleteAssetFromC(p.coreAssetId!)));

  const idMap: Record<string, number> = {};
  for (const item of nextItems) {
    const prev = prevById.get(item.id);
    const specChanged = !prev || assetSignature(kind, prev) !== assetSignature(kind, item);
    const scopeChanged = Boolean(prev && (prev.scope !== item.scope || prev.projId !== item.projId));
    let coreId = item.coreAssetId ?? 0;
    if (specChanged) {
      const cid = await upsertSingleAssetToC(kind, item as never);
      if (cid && cid > 0) {
        coreId = cid;
        idMap[item.id] = cid;
      }
    }
    if (coreId > 0 && (scopeChanged || (!prev && (item.scope !== 'all' || item.projId !== 'all')))) {
      await syncAssetAssignmentToC(coreId, item.projId, item.scope);
    }
  }
  return idMap;
}

export function parseScannedMcpRows(
  rows: HostScanResp['mcp'], selectedProjId: string | 'all', selectedScope: string,
  existingMcp: readonly McpConnectionItem[] = [],
): { candidates: McpConnectionItem[]; skipped: number; redactedCount: number } {
  const seenNames = new Set(existingMcp.map((m) => normalizeMcpNameKey(m.name)).filter(Boolean));
  const seenEndpoints = new Set(existingMcp.map((m) => normalizeMcpEndpointSignature(m)).filter(Boolean));
  let redactedCount = 0;
  let skipped = 0;
  const candidates: McpConnectionItem[] = [];
  for (const row of Array.isArray(rows) ? rows : []) {
    const name = String(row?.name ?? '').trim();
    if (!name) continue;
    if (Array.isArray(row.redacted_keys)) redactedCount += row.redacted_keys.length;
    const url = typeof row.url === 'string' ? row.url.trim() : '';
    const transport = resolveMcpTransport(row.transport, url);
    const command = transport === 'stdio' ? String(row.command ?? '').trim() : url || String(row.command ?? '').trim();
    const args = Array.isArray(row.args) ? row.args.map(String) : undefined;
    const nameKey = normalizeMcpNameKey(name);
    const epSig = normalizeMcpEndpointSignature({ transport, command, url, args });
    if (seenNames.has(nameKey) || (epSig !== '' && seenEndpoints.has(epSig))) {
      skipped += 1;
      continue;
    }
    seenNames.add(nameKey);
    if (epSig) seenEndpoints.add(epSig);
    candidates.push({
      id: `scan-mcp-${Date.now()}-${candidates.length}`, name, command, transport, projId: selectedProjId,
      scope: selectedScope, enabled: true, source: 'local', ...(args?.length ? { args } : {}), ...(url ? { url } : {}),
    });
  }
  return { candidates, skipped, redactedCount };
}

function parseScannedSkillRows(
  rows: HostScanResp['skills'], existingSkills: readonly SkillItem[],
  selectedProjId: string | 'all', selectedScope: string,
): { newSkills: SkillItem[]; skipped: number } {
  const seen = new Set(existingSkills.map((s) => s.name.trim().toLowerCase()));
  const newSkills: SkillItem[] = [];
  let skipped = 0;
  for (const row of Array.isArray(rows) ? rows : []) {
    const name = String(row?.name ?? '').trim();
    if (!name) continue;
    const key = name.toLowerCase();
    if (seen.has(key)) {
      skipped += 1;
      continue;
    }
    seen.add(key);
    newSkills.push({
      id: `scan-skill-${Date.now()}-${newSkills.length}`, name, kind: 'imported', projId: selectedProjId, scope: selectedScope, enabled: true,
      summary: String(row.description ?? '').trim() || String(row.source ?? '').trim() || t('自定义技能规则'),
      ...(typeof row.path === 'string' && row.path.trim() ? { contentOrPath: row.path.trim() } : {}),
    });
  }
  return { newSkills, skipped };
}

export async function runHostAssetsScan(opts: {
  kind: HostAssetsScanKind; targetDeviceId: string; silentEmpty: boolean; liveCore: boolean;
  toolsState: ToolsStateSnapshot; getToolsState?: () => ToolsStateSnapshot; selectedProjId: string | 'all'; selectedScope: string;
  onAddLiveMcp: (added: McpConnectionItem[]) => void; onUpdateOfflineMcp: (next: McpConnectionItem[]) => void;
  onUpdateSkills: (next: SkillItem[]) => void;
}): Promise<string | null> {
  try {
    const dev = opts.targetDeviceId.trim();
    const resp = await callWorkbenchRpc<HostScanResp>('tool.host.assets.scan', dev ? { kind: opts.kind, target_device_id: dev } : { kind: opts.kind });
    const latestState = opts.getToolsState ? opts.getToolsState() : opts.toolsState;
    const baseMcp = dedupeMcpList(latestState.mcpList);
    const baseSkills = dedupeSkillList(latestState.skills);
    const { candidates, skipped: scannedSkipped, redactedCount } = parseScannedMcpRows(resp?.mcp, opts.selectedProjId, opts.selectedScope, baseMcp);
    let addedMcp = 0;
    let skipped = scannedSkipped;
    let failedMcp = 0;
    if (candidates.length > 0) {
      if (opts.liveCore) {
        const res = await importMcpEntriesToC(candidates, baseMcp);
        if (res.addedItems.length > 0) opts.onAddLiveMcp(res.addedItems);
        addedMcp = res.addedItems.length;
        skipped += res.skippedNames.length;
        failedMcp += res.failedNames.length;
      } else {
        opts.onUpdateOfflineMcp(dedupeMcpList([...candidates, ...baseMcp]));
        addedMcp = candidates.length;
      }
    }
    const skillRes = parseScannedSkillRows(resp?.skills, baseSkills, opts.selectedProjId, opts.selectedScope);
    skipped += skillRes.skipped;
    if (skillRes.newSkills.length > 0) opts.onUpdateSkills(dedupeSkillList([...skillRes.newSkills, ...baseSkills]));
    if (addedMcp === 0 && skillRes.newSkills.length === 0 && skipped === 0) {
      return opts.silentEmpty ? null : failedMcp > 0 ? t('操作失败') : t('主设备未扫描到新的 MCP 或技能配置');
    }
    const summary = t('已扫描主设备：新增 MCP {mcp} 项、技能 {skills} 项（跳过重名 {skipped} 项）', { mcp: addedMcp, skills: skillRes.newSkills.length, skipped });
    return redactedCount > 0 ? `${summary}；${t('已自动脱敏 {count} 处敏感凭证', { count: redactedCount })}` : summary;
  } catch (err) {
    const { rc, err_name } = extractDiagErr(err, 'HOST_SCAN_FAIL');
    clientDiagRing.record('CLI_WS', 3, 'RPC_FAIL', { method: 'tool.host.assets.scan', rc, err_name }, { coalesceKey: `tool.host.assets.scan:${rc}` });
    return t('操作失败');
  }
}

export async function runClaudeDesktopMcpImport(opts: {
  text: string; liveCore: boolean; existingMcp: readonly McpConnectionItem[]; selectedProjId: string | 'all';
  selectedScope: string; onAddLiveMcp: (added: McpConnectionItem[]) => void; onUpdateOfflineMcp: (next: McpConnectionItem[]) => void;
}): Promise<string> {
  try {
    const imported = parseClaudeDesktopMcpJson(opts.text, opts.selectedProjId, opts.selectedScope);
    if (imported.length === 0) return t('未在所选 JSON 中找到 mcpServers 配置项。');
    if (opts.liveCore) {
      const res = await importMcpEntriesToC(imported, opts.existingMcp);
      if (res.addedItems.length > 0) opts.onAddLiveMcp(res.addedItems);
      const parts = [`新增 ${res.addedItems.length}`];
      if (res.skippedNames.length > 0) parts.push(`跳过重名 ${res.skippedNames.length}`);
      if (res.failedNames.length > 0) parts.push(`失败 ${res.failedNames.length}`);
      return `${t('从本机导入 MCP')}：${parts.join(' · ')}`;
    }
    const existingNames = new Set(opts.existingMcp.map((m) => m.name.trim().toLowerCase()));
    const unique = imported.filter((m) => !existingNames.has(m.name.trim().toLowerCase()));
    if (unique.length > 0) opts.onUpdateOfflineMcp([...unique, ...opts.existingMcp]);
    return t('已从 Claude 桌面版配置导入 {count} 个 MCP 工具连接。', { count: unique.length });
  } catch {
    return t('解析配置文件失败，请选择有效的 claude_desktop_config.json。');
  }
}
