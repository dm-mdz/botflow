export interface ParsedSubbotReply {
  subbotName: string;
  sourceBotId?: number;
  sourceTurnId?: number;
  summary: string;
  body: string;
}

export interface SubbotReplyInspectable {
  msgKind?: string;
  senderBotId?: number;
  senderName?: string;
  turnId?: number;
  content?: string;
  cardMeta?: Record<string, unknown> | { kind?: string };
}

const LEGACY_SUBBOT_PREFIX_RE = /^\[子\s*Bot\s*回复\s*@([^\]]+)\]\s*/;
const posInt = (v: unknown): number | undefined => (Number.isSafeInteger(Number(v)) && Number(v) > 0 ? Number(v) : undefined);
const trimStr = (v: unknown): string => (typeof v === 'string' ? v.trim() : '');

export function parseSubbotReplyMsg(msg: SubbotReplyInspectable): ParsedSubbotReply | null {
  const meta = msg.cardMeta && typeof msg.cardMeta === 'object' ? (msg.cardMeta as Record<string, unknown>) : null;
  const isStructured = msg.msgKind === 'subbot_reply' || trimStr(meta?.kind).toLowerCase() === 'subbot_reply';
  const raw = typeof msg.content === 'string' ? msg.content : '';
  const legacy = LEGACY_SUBBOT_PREFIX_RE.exec(raw);
  if (!isStructured && !legacy) return null;

  const body = (legacy ? raw.slice(legacy[0].length) : raw).trim();
  const sourceBotId = posInt(meta?.source_bot_id) ?? posInt(meta?.sourceBotId) ?? posInt(msg.senderBotId);
  const sourceTurnId = posInt(meta?.source_turn_id) ?? posInt(meta?.sourceTurnId) ?? posInt(msg.turnId);
  const subbotName =
    trimStr(meta?.subbot_name) ||
    trimStr(meta?.subbotName) ||
    trimStr(legacy?.[1]) ||
    trimStr(msg.senderName) ||
    'SubBot';
  const flat = body.replace(/^#+\s*/gm, '').replace(/^\s*[-*+]\s+/gm, '').replace(/\*\*/g, '').replace(/\s+/g, ' ').trim();
  const summary = flat.length <= 84 ? flat : `${flat.slice(0, 83).trimEnd()}…`;

  return {
    subbotName,
    ...(sourceBotId ? { sourceBotId } : {}),
    ...(sourceTurnId ? { sourceTurnId } : {}),
    summary,
    body,
  };
}
