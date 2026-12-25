/**
 * Pure 3-tier organization role & hierarchy policy predicates for Desktop UI.
 *
 * Kept strictly free of sibling `./*` store imports so store dependency graph
 * remains acyclic (BF-ARCH-01 / stores_core.test.ts).
 */

export type BotOrgRole = 'worker' | 'foreman';
export type BotOrgTier = 'director' | 'foreman' | 'worker' | 'ephemeral';

export interface OrgRoleProjectLike {
  managerBotId: number | null;
}

export interface OrgRoleBotLike {
  id: number;
  projId?: number;
  botUid?: string;
  groupId?: number | null;
  parentBotId?: number | null;
  parentBotUid?: string;
  isManager?: boolean;
  orgRole?: BotOrgRole;
  ephemeral?: boolean;
  retiredMs?: number;
}

export function normalizeOrgRole(raw: unknown): BotOrgRole {
  return String(raw ?? '').trim().toLowerCase() === 'foreman' ? 'foreman' : 'worker';
}

export function isProjectDirectorBot(
  proj: Pick<OrgRoleProjectLike, 'managerBotId'> | null | undefined,
  bot: Pick<OrgRoleBotLike, 'id' | 'ephemeral'> | null | undefined,
): boolean {
  return Boolean(proj?.managerBotId && bot && !bot.ephemeral && bot.id === proj.managerBotId);
}

export function isForemanBot(
  proj: Pick<OrgRoleProjectLike, 'managerBotId'> | null | undefined,
  bot: Pick<OrgRoleBotLike, 'id' | 'ephemeral' | 'orgRole'> | null | undefined,
): boolean {
  return Boolean(
    bot && !bot.ephemeral && !isProjectDirectorBot(proj, bot) && bot.orgRole === 'foreman',
  );
}

export function isPermanentWorkerBot(
  proj: Pick<OrgRoleProjectLike, 'managerBotId'> | null | undefined,
  bot: Pick<OrgRoleBotLike, 'id' | 'ephemeral' | 'orgRole'> | null | undefined,
): boolean {
  return Boolean(
    bot && !bot.ephemeral && !isProjectDirectorBot(proj, bot) && !isForemanBot(proj, bot),
  );
}

export function isRetiredWorker(
  bot: Pick<OrgRoleBotLike, 'ephemeral' | 'retiredMs'> | null | undefined,
): boolean {
  return Boolean(bot && bot.ephemeral && (bot.retiredMs ?? 0) > 0);
}

export function resolveBotOrgTier(
  proj: Pick<OrgRoleProjectLike, 'managerBotId'> | null | undefined,
  bot: Pick<OrgRoleBotLike, 'id' | 'ephemeral' | 'orgRole'> | null | undefined,
): BotOrgTier {
  if (!bot || bot.ephemeral) return 'ephemeral';
  if (isProjectDirectorBot(proj, bot)) return 'director';
  if (isForemanBot(proj, bot)) return 'foreman';
  return 'worker';
}

export function canToggleForemanRole(
  proj: Pick<OrgRoleProjectLike, 'managerBotId'> | null | undefined,
  bot: Pick<OrgRoleBotLike, 'id' | 'ephemeral'> | null | undefined,
): boolean {
  return Boolean(bot && !bot.ephemeral && !isProjectDirectorBot(proj, bot));
}

export function canManageSubordinate(
  proj: Pick<OrgRoleProjectLike, 'managerBotId'> | null | undefined,
  manager: OrgRoleBotLike | null | undefined,
  sub: OrgRoleBotLike | null | undefined,
): boolean {
  if (!manager || !sub || manager.id === sub.id) return false;
  if (manager.projId !== undefined && sub.projId !== undefined && manager.projId !== sub.projId) {
    return false;
  }
  if (!isForemanBot(proj, manager) || !isPermanentWorkerBot(proj, sub)) return false;
  return Boolean(manager.botUid?.trim());
}

/**
 * Resolve a permanent Tier-3 bot's parent Tier-2 Foreman using BF-626 precedence:
 *   parentBotUid > parentBotId > groupId
 */
export function resolveParentForeman<T extends OrgRoleBotLike>(
  bot: Pick<OrgRoleBotLike, 'parentBotUid' | 'parentBotId' | 'groupId'>,
  foremen: readonly T[],
): T | null {
  const explicitUid = bot.parentBotUid?.trim() ?? '';
  if (explicitUid) {
    const byUid = foremen.find((f) => f.botUid?.trim() === explicitUid);
    if (byUid) return byUid;
  }
  if (bot.parentBotId) {
    const byId = foremen.find((f) => f.id === bot.parentBotId);
    if (byId) return byId;
  }
  if (bot.groupId !== null && bot.groupId !== undefined) {
    const byGroup = foremen.find((f) => f.groupId === bot.groupId);
    if (byGroup) return byGroup;
  }
  return null;
}

export function resolveParentForemanUid(
  bot: Pick<OrgRoleBotLike, 'parentBotUid' | 'parentBotId' | 'groupId'>,
  foremen: readonly OrgRoleBotLike[],
): string {
  const match = resolveParentForeman(bot, foremen);
  return match?.botUid?.trim() ?? '';
}
