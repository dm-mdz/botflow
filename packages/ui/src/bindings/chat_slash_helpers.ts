import { rpcClient } from '../rpc/client';
import {
  DEFAULT_SLASH_COMMANDS,
  mapSlashLayer,
  type SlashCommandItem,
} from './chat_normalizers';

const HISTORY_SLASH_COMMAND: SlashCommandItem = {
  name: 'history',
  layer: 'system',
  description: '查看近期对话历史摘要',
};

export function ensureCoreSlashCommands(
  current: readonly SlashCommandItem[],
): SlashCommandItem[] {
  const base = current.map((c) => ({ ...c }));
  if (!base.some((c) => c.name === 'history')) {
    const compactIdx = base.findIndex((c) => c.name === 'compact');
    if (compactIdx >= 0) base.splice(compactIdx + 1, 0, { ...HISTORY_SLASH_COMMAND });
    else base.push({ ...HISTORY_SLASH_COMMAND });
  }
  return base;
}

export function buildInitialSlashCommands(): SlashCommandItem[] {
  return ensureCoreSlashCommands(DEFAULT_SLASH_COMMANDS);
}

export function parseSlashListResponse(items: unknown): SlashCommandItem[] | null {
  if (!Array.isArray(items) || items.length === 0) return null;
  const parsed: SlashCommandItem[] = [];
  const seen = new Set<string>();
  for (const entry of items) {
    if (!entry || typeof entry !== 'object') continue;
    const raw = entry as Record<string, unknown>;
    const name = String(raw.name ?? '').replace(/^\//, '').trim();
    if (!name || seen.has(name)) continue;
    seen.add(name);
    parsed.push({
      name,
      layer: mapSlashLayer(raw.layer),
      description: String(raw.description ?? raw.desc ?? raw.hint ?? ''),
    });
  }
  return parsed.length > 0 ? parsed : null;
}

export function parseAcpCommandsPayload(payload: Record<string, unknown>): SlashCommandItem[] | null {
  const isCmdEvent =
    payload.type === 'ACP_U_COMMANDS' || payload.event === 'slash_commands_updated';
  if (!isCmdEvent || !Array.isArray(payload.commands)) return null;
  const parsed: SlashCommandItem[] = [];
  const seen = new Set<string>();
  for (const entry of payload.commands) {
    if (!entry || typeof entry !== 'object') continue;
    const c = entry as Record<string, unknown>;
    const name = String(c.name ?? '').replace(/^\//, '').trim();
    if (!name || seen.has(name)) continue;
    seen.add(name);
    parsed.push({
      name,
      layer: 'harness',
      description: String(c.description ?? c.desc ?? c.hint ?? ''),
    });
  }
  return parsed;
}

export function isLegacySlashCommandsNotice(payload: Record<string, unknown>): boolean {
  return payload.event === 'slash_commands_updated' && !Array.isArray(payload.commands);
}

export function mergeHarnessSlashCommands(
  current: readonly SlashCommandItem[],
  harnessCmds: readonly SlashCommandItem[],
): SlashCommandItem[] {
  const nonHarness = current.filter((c) => c.layer !== 'harness');
  const existingNames = new Set(nonHarness.map((c) => c.name));
  const merged = [...nonHarness];
  for (const cmd of harnessCmds) {
    if (!cmd.name || existingNames.has(cmd.name)) continue;
    existingNames.add(cmd.name);
    merged.push(cmd);
  }
  return merged;
}

export function formatSlashExecOutput(
  cmd: string,
  res: Record<string, unknown>,
): string | undefined {
  for (const v of [res.output, res.message, res.notice]) {
    if (typeof v === 'string' && v.trim().length > 0) return v;
  }
  if (cmd.toLowerCase() === 'history' && Array.isArray(res.items) && res.items.length > 0) {
    const lines = res.items
      .slice(0, 10)
      .map((item) => {
        if (!item || typeof item !== 'object') return '';
        const rec = item as Record<string, unknown>;
        const who = String(rec.sender_name ?? rec.sender_type ?? rec.role ?? '');
        const body = String(rec.body_text ?? rec.content ?? rec.text ?? '').replace(/\s+/g, ' ').trim();
        if (!body) return '';
        const snippet = body.length > 80 ? `${body.slice(0, 80)}…` : body;
        return who ? `[${who}] ${snippet}` : snippet;
      })
      .filter(Boolean);
    if (lines.length > 0) return lines.join('\n');
  }
  return undefined;
}

export async function runSlashCommandRpc(input: {
  projId: number;
  convId: number;
  botId: number;
  cmd: string;
  args: string;
}): Promise<{ ok: boolean; output?: string; resetTokens: number | null }> {
  const cleanCmd = input.cmd.replace(/^\//, '').trim();
  const res = await rpcClient.call<Record<string, unknown>>('chat.slash.exec', {
    proj_id: input.projId,
    conv_id: input.convId,
    bot_id: input.botId,
    cmd: cleanCmd,
    args: input.args.trim(),
  });
  const ok = res.ok !== false;
  const output = formatSlashExecOutput(cleanCmd, res);
  const cmdLower = cleanCmd.toLowerCase();
  const shouldReset =
    ok &&
    (cmdLower === 'compact' || cmdLower === 'clear') &&
    (res.session_reset === true || res.mode === 'handoff_fallback');
  const afterTokens = Number(res.after_tokens ?? 0);
  return {
    ok,
    output,
    resetTokens: shouldReset ? (Number.isFinite(afterTokens) && afterTokens > 0 ? afterTokens : 0) : null,
  };
}
