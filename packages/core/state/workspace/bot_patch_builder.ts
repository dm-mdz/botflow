export interface BotEditableFields {
  readonly name?: string;
  readonly role?: string;
  readonly groupId?: number | null;
  readonly roleId?: number | null;
  readonly vendor?: string;
  readonly model?: string;
  readonly reasoningTier?: string;
  readonly permMode?: string;
  readonly serviceTier?: string;
  readonly hidden?: boolean;
  readonly pinned?: boolean;
  readonly sortOrder?: number;
  readonly avatarJson?: string;
  readonly handoffSummaryEnabled?: boolean;
  readonly orgRole?: string;
  readonly parentBotUid?: string;
  readonly vaultFillMask?: number;
  readonly vaultFillTerm?: boolean;
  readonly vaultFillBrowser?: boolean;
}

export interface BotUpdateDiffOptions {
  /** Mobile Tier-1 rename/profile guard: only allow non-privileged Tier-1 fields */
  readonly tier1Only?: boolean;
}

const BOT_WIRE_FIELD_MAP: ReadonlyArray<
  readonly [keyof BotEditableFields, string, boolean, boolean]
> = [
  // [prop, wireKey, zeroIfNull, tier1Allowed]
  ['name', 'name', false, true],
  ['role', 'role', false, false],
  ['groupId', 'group_id', true, false],
  ['roleId', 'role_id', true, false],
  ['vendor', 'vendor', false, false],
  ['model', 'model', false, false],
  ['reasoningTier', 'effort', false, false],
  ['permMode', 'perm_mode', false, false],
  ['serviceTier', 'service_tier', false, false],
  ['hidden', 'hidden', false, false],
  ['pinned', 'pinned', false, true],
  ['sortOrder', 'sort_order', false, true],
  ['avatarJson', 'avatar_json', false, true],
  ['handoffSummaryEnabled', 'handoff_summary', false, false],
  ['orgRole', 'org_role', false, false],
  ['parentBotUid', 'parent_bot_uid', false, false],
  ['vaultFillMask', 'vault_fill_mask', false, false],
  ['vaultFillTerm', 'vault_fill_term', false, false],
  ['vaultFillBrowser', 'vault_fill_browser', false, false],
];

function normalizeCompareValue(val: unknown, zeroIfNull: boolean): unknown {
  if (zeroIfNull) return val ?? 0;
  return val;
}

export interface BotUpdateDiffResult {
  readonly payload: Record<string, unknown>;
  readonly changedWireKeys: readonly string[];
  readonly hasChanges: boolean;
}

/**
 * BF-753 strict diff-only 5900 chat.bot.update payload builder.
 * Emits ONLY fields whose values strictly differ from `current` (plus `id`/`bot_id`),
 * preventing mobile rename or partial edits from clobbering model/vendor/vault settings.
 */
export function buildBotUpdateDiffPayload(
  botId: number,
  current: BotEditableFields | null | undefined,
  patch: BotEditableFields,
  opts?: BotUpdateDiffOptions,
): BotUpdateDiffResult {
  const payload: Record<string, unknown> = { id: botId, bot_id: botId };
  const changedWireKeys: string[] = [];
  const tier1Only = opts?.tier1Only === true;

  for (const [prop, wireKey, zeroIfNull, tier1Allowed] of BOT_WIRE_FIELD_MAP) {
    const nextRaw = patch[prop];
    if (nextRaw === undefined) continue;
    if (tier1Only && !tier1Allowed) continue;

    const nextVal = normalizeCompareValue(nextRaw, zeroIfNull);
    if (current !== null && current !== undefined) {
      const curRaw = current[prop];
      if (curRaw !== undefined) {
        const curVal = normalizeCompareValue(curRaw, zeroIfNull);
        if (Object.is(curVal, nextVal)) continue;
      }
    }
    payload[wireKey] = nextVal;
    changedWireKeys.push(wireKey);
  }

  return {
    payload,
    changedWireKeys,
    hasChanges: changedWireKeys.length > 0,
  };
}
