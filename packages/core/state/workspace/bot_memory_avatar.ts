import { buildBotUpdateDiffPayload, type BotEditableFields } from './bot_patch_builder';

/**
 * ACT-12 (`5915` chat.mem.get / `5916` chat.mem.set / `5900` chat.bot.update) pure core actions.
 * Enforces the C core 4,000 Unicode code-point ceiling and diff-only Tier-1 avatar updates.
 */
export const BOT_MEMORY_GET_LINK_ID = 5915 as const;
export const BOT_MEMORY_SET_LINK_ID = 5916 as const;
export const BOT_UPDATE_LINK_ID = 5900 as const;
export const BOT_MEMORY_MAX_CODEPOINTS = 4000 as const;

export type BotMemoryScope = 'global' | 'bot';

export interface BotMemoryRecord {
  readonly scope: BotMemoryScope;
  readonly botId: number;
  readonly content: string;
  readonly updatedAtMs: number;
  readonly codePointCount: number;
}

export interface BotMemoryValidationResult {
  readonly ok: boolean;
  readonly codePointCount: number;
  readonly errorCode?: 'MEMORY_TOO_LONG' | 'MEMORY_CONTAINS_NUL' | 'INVALID_BOT_ID';
  readonly message?: string;
}

export type WorkspaceActionRpcInvoker = <T = Record<string, unknown>>(
  method: 'chat.mem.get' | 'chat.mem.set' | 'chat.bot.update',
  params: Record<string, unknown>,
) => Promise<T>;

export function countUnicodeCodePoints(text: string): number {
  let count = 0;
  for (const _cp of text) {
    void _cp;
    count += 1;
  }
  return count;
}

export function validateBotMemoryInput(
  scope: BotMemoryScope,
  content: string,
  botId?: number,
): BotMemoryValidationResult {
  if (scope === 'bot' && (!Number.isFinite(botId) || Number(botId) <= 0)) {
    return {
      ok: false,
      codePointCount: 0,
      errorCode: 'INVALID_BOT_ID',
      message: 'bot_id > 0 is required when scope="bot"',
    };
  }
  if (content.includes('\u0000')) {
    return {
      ok: false,
      codePointCount: countUnicodeCodePoints(content),
      errorCode: 'MEMORY_CONTAINS_NUL',
      message: 'Memory content must not contain NUL bytes',
    };
  }
  const codePointCount = countUnicodeCodePoints(content);
  if (codePointCount > BOT_MEMORY_MAX_CODEPOINTS) {
    return {
      ok: false,
      codePointCount,
      errorCode: 'MEMORY_TOO_LONG',
      message: `Memory exceeds ${BOT_MEMORY_MAX_CODEPOINTS} Unicode code points (${codePointCount})`,
    };
  }
  return { ok: true, codePointCount };
}

export function buildBotMemoryGetReq(
  scope: BotMemoryScope,
  botId?: number,
): { readonly scope: BotMemoryScope; readonly bot_id: number } {
  const cleanBotId = scope === 'bot' ? Math.trunc(Number(botId ?? 0)) : 0;
  if (scope === 'bot' && cleanBotId <= 0) {
    throw new Error('INVALID_BOT_ID');
  }
  return { scope, bot_id: cleanBotId };
}

export function buildBotMemorySetReq(
  scope: BotMemoryScope,
  content: string,
  opts?: { readonly botId?: number; readonly projId?: number },
): {
  readonly scope: BotMemoryScope;
  readonly bot_id: number;
  readonly content: string;
  readonly proj_id?: number;
} {
  const check = validateBotMemoryInput(scope, content, opts?.botId);
  if (!check.ok) {
    throw new Error(check.errorCode ?? 'INVALID_MEMORY_INPUT');
  }
  const cleanBotId = scope === 'bot' ? Math.trunc(Number(opts?.botId ?? 0)) : 0;
  const cleanProjId =
    typeof opts?.projId === 'number' && Number.isFinite(opts.projId) && opts.projId > 0
      ? Math.trunc(opts.projId)
      : undefined;
  return {
    scope,
    bot_id: cleanBotId,
    content,
    ...(cleanProjId !== undefined ? { proj_id: cleanProjId } : {}),
  };
}

export function normalizeBotMemoryRecord(
  raw: Record<string, unknown> | null | undefined,
  fallbackScope: BotMemoryScope,
  fallbackBotId = 0,
): BotMemoryRecord {
  const src = raw && typeof raw === 'object' ? raw : {};
  const scope: BotMemoryScope = src.scope === 'bot' || src.scope === 'global' ? src.scope : fallbackScope;
  const botId =
    scope === 'bot'
      ? Number(src.bot_id ?? src.botId ?? fallbackBotId) || fallbackBotId
      : 0;
  const content = typeof src.content === 'string' ? src.content : '';
  const updatedAtMs = Number(src.updated_ms ?? src.updated_at_ms ?? src.updatedAtMs ?? 0) || 0;
  return {
    scope,
    botId,
    content,
    updatedAtMs,
    codePointCount: countUnicodeCodePoints(content),
  };
}

export async function executeBotMemoryGet(
  invokeRpc: WorkspaceActionRpcInvoker,
  scope: BotMemoryScope,
  botId?: number,
): Promise<BotMemoryRecord> {
  const req = buildBotMemoryGetReq(scope, botId);
  const res = await invokeRpc<Record<string, unknown>>('chat.mem.get', req);
  return normalizeBotMemoryRecord(res, scope, req.bot_id);
}

export async function executeBotMemorySet(
  invokeRpc: WorkspaceActionRpcInvoker,
  scope: BotMemoryScope,
  content: string,
  opts?: { readonly botId?: number; readonly projId?: number },
): Promise<BotMemoryRecord> {
  const req = buildBotMemorySetReq(scope, content, opts);
  const res = await invokeRpc<Record<string, unknown>>('chat.mem.set', req);
  const rec = normalizeBotMemoryRecord(res, scope, req.bot_id);
  return {
    ...rec,
    content: rec.content || content,
    codePointCount: countUnicodeCodePoints(rec.content || content),
  };
}

export interface BotAvatarUpdateOutcome {
  readonly ok: boolean;
  readonly skipped: boolean;
  readonly botId: number;
  readonly avatarJson: string;
  readonly changedWireKeys: readonly string[];
}

export async function executeBotAvatarUpdate(
  invokeRpc: WorkspaceActionRpcInvoker,
  botId: number,
  current: BotEditableFields | null | undefined,
  avatarJson: string,
): Promise<BotAvatarUpdateOutcome> {
  if (!Number.isFinite(botId) || botId <= 0) {
    throw new Error('INVALID_BOT_ID');
  }
  const diff = buildBotUpdateDiffPayload(botId, current, { avatarJson }, { tier1Only: true });
  if (!diff.hasChanges) {
    return {
      ok: true,
      skipped: true,
      botId,
      avatarJson,
      changedWireKeys: [],
    };
  }
  await invokeRpc('chat.bot.update', diff.payload);
  return {
    ok: true,
    skipped: false,
    botId,
    avatarJson,
    changedWireKeys: diff.changedWireKeys,
  };
}
