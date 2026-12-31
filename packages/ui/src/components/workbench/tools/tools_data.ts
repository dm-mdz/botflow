export type ToolsSubTab = 'tools' | 'skills' | 'prompts';
export type PromptMode = 'slash_template' | 'system_append';

export interface McpConnectionItem {
  id: string; coreAssetId?: number; name: string; command: string; args?: string[]; url?: string;
  env?: Record<string, string>; headers?: Record<string, string>; transport: 'stdio' | 'sse' | 'http';
  projId: string | 'all'; scope: string; enabled: boolean; source: 'local' | 'claude' | 'custom';
  rawSpec?: Record<string, unknown>; rawSpecInvalid?: boolean;
}

export interface SkillItem {
  id: string; coreAssetId?: number; name: string; kind: 'scrape' | 'workflow' | 'imported'; summary: string;
  triggerName?: string; contentOrPath?: string; projId: string | 'all'; scope: string; enabled: boolean;
  rawSpec?: Record<string, unknown>; rawSpecInvalid?: boolean;
}

export interface PromptTemplateItem {
  id: string; coreAssetId?: number; title: string; category: string; content: string; mode?: PromptMode;
  enabled?: boolean; projId: string | 'all'; scope: string; rawSpec?: Record<string, unknown>; rawSpecInvalid?: boolean;
}

export interface ToolsWorkspaceState {
  mcpList: McpConnectionItem[]; skills: SkillItem[]; prompts: PromptTemplateItem[];
}

export const DEFAULT_PROMPTS: readonly PromptTemplateItem[] = [
  { id: 'prompt-handoff', title: '阶段交接摘要模板', category: '协作规范', content: '请按【已完成 / 未完成 / 阻塞项 / 下一步建议】四段格式输出简洁交接摘要。', mode: 'slash_template', enabled: true, projId: 'all', scope: 'all' },
  { id: 'prompt-review', title: '代码与产物验收清单', category: '质量保障', content: '请重点核查边界条件、错误处理、依赖影响范围，并给出明确的验收结论。', mode: 'slash_template', enabled: true, projId: 'all', scope: 'all' },
];

export const createDefaultToolsState = (): ToolsWorkspaceState => ({
  mcpList: [], skills: [], prompts: DEFAULT_PROMPTS.map((p) => ({ ...p })),
});

export function toStringRecord(raw: unknown): Record<string, string> | undefined {
  if (!raw || typeof raw !== 'object' || Array.isArray(raw)) return undefined;
  const out: Record<string, string> = {};
  for (const [k, v] of Object.entries(raw as Record<string, unknown>)) {
    if (k.trim()) out[k] = String(v ?? '');
  }
  return Object.keys(out).length > 0 ? out : undefined;
}

export function resolveMcpTransport(rawTransport: unknown, url: string): 'stdio' | 'sse' | 'http' {
  const tr = String(rawTransport ?? '').trim().toLowerCase();
  return tr === 'http' ? 'http' : tr === 'sse' ? 'sse' : url ? 'sse' : 'stdio';
}

/** Quote-aware shell splitter for stdio MCP commands (single/double quotes & escapes). */
export function splitShellCommand(raw: string): { command: string; args: string[] } {
  const tokens: string[] = [];
  let cur = '';
  let inSingle = false;
  let inDouble = false;
  let hasToken = false;
  for (let i = 0; i < raw.length; i += 1) {
    const ch = raw[i]!;
    if (ch === '\\' && !inSingle && i + 1 < raw.length) {
      cur += raw[++i]!;
      hasToken = true;
    } else if (ch === "'" && !inDouble) {
      inSingle = !inSingle;
      hasToken = true;
    } else if (ch === '"' && !inSingle) {
      inDouble = !inDouble;
      hasToken = true;
    } else if (/\s/.test(ch) && !inSingle && !inDouble) {
      if (hasToken) {
        tokens.push(cur);
        cur = '';
        hasToken = false;
      }
    } else {
      cur += ch;
      hasToken = true;
    }
  }
  if (hasToken) tokens.push(cur);
  const [command = '', ...args] = tokens;
  return { command, args };
}

export function formatShellCommand(command: string, args?: readonly string[]): string {
  if (!args?.length) return command;
  return [command, ...args.map((a) => (/[\s"'\\]/.test(a) ? JSON.stringify(a) : a))].filter(Boolean).join(' ');
}

/** Normalize stdio MCP command & args, keeping pure executable + args[] and healing legacy polluted entries. */
export function normalizeStdioCommandArgs(rawCommand: string, rawArgs?: readonly string[]): { command: string; args: string[] } {
  const trimmed = rawCommand.trim();
  const explicitArgs = Array.isArray(rawArgs) ? rawArgs.map(String) : [];
  if (!trimmed) return { command: '', args: explicitArgs };
  if (explicitArgs.length === 0) return splitShellCommand(trimmed);
  if (!/\s/.test(trimmed)) return { command: trimmed, args: explicitArgs };
  const suffix = formatShellCommand('', explicitArgs);
  if (suffix) {
    let base = trimmed;
    while (base.endsWith(` ${suffix}`)) base = base.slice(0, -(suffix.length + 1)).trimEnd();
    if (base !== trimmed && base) return { command: base, args: explicitArgs };
  }
  const parsed = splitShellCommand(trimmed);
  if (parsed.command && parsed.args.length >= explicitArgs.length && parsed.args.length % explicitArgs.length === 0 && parsed.args.every((a, i) => a === explicitArgs[i % explicitArgs.length])) {
    return { command: parsed.command, args: explicitArgs };
  }
  return { command: trimmed, args: explicitArgs };
}

export const redactHeaderValue = (key: string, value: string): string =>
  /auth|token|key|secret|cookie/i.test(key) || /bearer\s+\S+|sk-[a-z0-9]/i.test(value) ? '***REDACTED***' : value;

export function redactMcpHeaders(headers?: Record<string, string>): Record<string, string> {
  const out: Record<string, string> = {};
  for (const [k, v] of Object.entries(headers ?? {})) out[k] = redactHeaderValue(k, String(v ?? ''));
  return out;
}

export function parseImportedSkill(fileName: string, content: string, projId: string | 'all', scope: string): SkillItem {
  const baseName = fileName.replace(/\.(json|md|txt)$/i, '').trim() || '导入技能';
  if (fileName.toLowerCase().endsWith('.json')) {
    try {
      const p = JSON.parse(content) as Record<string, unknown>;
      const name = typeof p.name === 'string' && p.name.trim() ? p.name.trim() : baseName;
      const summary = (typeof p.description === 'string' && p.description.trim()) || (typeof p.summary === 'string' && p.summary.trim()) || '从 JSON 技能包导入。';
      return { id: `skill-${Date.now()}`, name, kind: 'imported', summary, contentOrPath: content, projId, scope, enabled: true };
    } catch (err) {
      void err;
    }
  }
  const firstLine = content.split(/\r?\n/).map((l) => l.replace(/^#+\s*/, '').trim()).find(Boolean) ?? baseName;
  return { id: `skill-${Date.now()}`, name: firstLine.slice(0, 48), kind: 'imported', summary: `已从 ${fileName} 导入（${content.length} 字符）。`, contentOrPath: content, projId, scope, enabled: true };
}

export function parseClaudeDesktopMcpJson(rawText: string, projId: string | 'all', scope: string): McpConnectionItem[] {
  const parsed = JSON.parse(rawText) as Record<string, unknown>;
  const servers = parsed.mcpServers ?? parsed.mcp_servers;
  if (!servers || typeof servers !== 'object') return [];
  const out: McpConnectionItem[] = [];
  for (const [name, entry] of Object.entries(servers as Record<string, unknown>)) {
    if (!entry || typeof entry !== 'object') continue;
    const rec = entry as Record<string, unknown>;
    const url = typeof rec.url === 'string' ? rec.url.trim() : '';
    const transport = resolveMcpTransport(rec.transport ?? rec.type, url);
    const cmd = typeof rec.command === 'string' ? rec.command.trim() : '';
    const args = Array.isArray(rec.args) ? rec.args.map(String) : undefined;
    const env = toStringRecord(rec.env);
    const headers = toStringRecord(rec.headers ?? rec.http_headers);
    const norm = transport === 'stdio' ? normalizeStdioCommandArgs(cmd, args) : null;
    out.push({
      id: `mcp-claude-${Date.now()}-${name}`, name, transport, projId, scope,
      command: transport === 'stdio' ? norm!.command || 'stdio' : url || cmd,
      ...(transport === 'stdio' ? { args: norm!.args } : args ? { args } : {}),
      ...(url ? { url } : {}), ...(env ? { env } : {}), ...(headers ? { headers } : {}),
      enabled: rec.enabled !== false, source: 'claude',
    });
  }
  return out;
}
