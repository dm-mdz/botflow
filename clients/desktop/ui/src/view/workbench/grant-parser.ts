export interface GrantItem {
  id: string;
  projId?: string;
  botId?: string;
  toolOrCmd?: string;
  pattern?: string;
  scope: string;
  target: string;
  botName: string;
  createdAt: string;
  createdMs?: number;
}

function inferGrantScope(toolOrCmd: string): string {
  const lower = toolOrCmd.toLowerCase();
  if (lower.includes('browser') || lower.includes('cdp') || lower.includes('web')) return 'browser';
  if (
    lower.includes('file') ||
    lower.includes('fs') ||
    lower.includes('write') ||
    lower.includes('edit') ||
    lower.includes('patch')
  ) {
    return 'file';
  }
  return 'cmd';
}

export function parseGrantList(
  res: unknown,
  lookupBotName?: (botId: number) => string | undefined,
): GrantItem[] {
  const list = Array.isArray(res)
    ? res
    : typeof res === 'object' && res !== null && Array.isArray((res as { grants?: unknown }).grants)
      ? (res as { grants: unknown[] }).grants
      : typeof res === 'object' && res !== null && Array.isArray((res as { items?: unknown }).items)
        ? (res as { items: unknown[] }).items
        : [];
  const parsed: GrantItem[] = [];
  for (const item of list) {
    if (typeof item !== 'object' || item === null) continue;
    const r = item as Record<string, unknown>;
    const id = r.id !== undefined ? String(r.id) : '';
    if (!id) continue;

    const projId =
      r.proj_id !== undefined
        ? String(r.proj_id)
        : r.projId !== undefined
          ? String(r.projId)
          : undefined;
    const botId =
      r.bot_id !== undefined
        ? String(r.bot_id)
        : r.botId !== undefined
          ? String(r.botId)
          : undefined;
    const toolOrCmd =
      typeof r.tool_or_cmd === 'string'
        ? r.tool_or_cmd
        : typeof r.tool === 'string'
          ? r.tool
          : typeof r.toolOrCmd === 'string'
            ? r.toolOrCmd
            : '';
    const pattern = typeof r.pattern === 'string' ? r.pattern : '';

    const scope =
      typeof r.scope === 'string' && r.scope.length > 0
        ? r.scope
        : toolOrCmd
          ? inferGrantScope(toolOrCmd)
          : 'cmd';

    const target =
      typeof r.target === 'string' && r.target.length > 0
        ? r.target
        : toolOrCmd && pattern
          ? `${toolOrCmd}: ${pattern}`
          : toolOrCmd || pattern;

    const botNum = botId ? Number(botId) : 0;
    const resolvedBotName =
      typeof r.bot_name === 'string' && r.bot_name.length > 0
        ? r.bot_name
        : typeof r.botName === 'string' && r.botName.length > 0
          ? r.botName
          : botNum > 0
            ? (lookupBotName?.(botNum) ?? `Bot #${botNum}`)
            : 'Bot';

    const createdMs =
      typeof r.created_ms === 'number' && Number.isFinite(r.created_ms) && r.created_ms > 0
        ? r.created_ms
        : undefined;

    const createdAt =
      typeof r.created_at === 'string'
        ? r.created_at
        : typeof r.createdAt === 'string'
          ? r.createdAt
          : createdMs !== undefined
            ? new Date(createdMs).toISOString()
            : '';

    parsed.push({
      id,
      ...(projId !== undefined ? { projId } : {}),
      ...(botId !== undefined ? { botId } : {}),
      ...(toolOrCmd ? { toolOrCmd } : {}),
      ...(pattern ? { pattern } : {}),
      scope,
      target,
      botName: resolvedBotName,
      createdAt,
      ...(createdMs !== undefined ? { createdMs } : {}),
    });
  }
  return parsed;
}
