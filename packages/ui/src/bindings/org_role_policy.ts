/** Pure 3-tier org role & hierarchy policy predicates (0 sibling store imports). */
export type BotOrgRole = 'worker' | 'foreman';
export type BotOrgTier = 'director' | 'foreman' | 'worker' | 'ephemeral';
export interface OrgRoleProjectLike { managerBotId: number | null; }
export interface OrgRoleBotLike {
  id: number; projId?: number; botUid?: string; groupId?: number | null;
  parentBotId?: number | null; parentBotUid?: string; isManager?: boolean;
  orgRole?: BotOrgRole; ephemeral?: boolean; retiredMs?: number;
}

type ProjRef = Pick<OrgRoleProjectLike, 'managerBotId'> | null | undefined;
type BotTierRef = Pick<OrgRoleBotLike, 'id' | 'ephemeral' | 'orgRole'> | null | undefined;
type ParentRef = Pick<OrgRoleBotLike, 'parentBotUid' | 'parentBotId' | 'groupId'>;

export const normalizeOrgRole = (raw: unknown): BotOrgRole =>
  String(raw ?? '').trim().toLowerCase() === 'foreman' ? 'foreman' : 'worker';

export const isProjectDirectorBot = (proj: ProjRef, bot: Pick<OrgRoleBotLike, 'id' | 'ephemeral'> | null | undefined): boolean =>
  Boolean(proj?.managerBotId && bot && !bot.ephemeral && bot.id === proj.managerBotId);

export const isForemanBot = (proj: ProjRef, bot: BotTierRef): boolean =>
  Boolean(bot && !bot.ephemeral && !isProjectDirectorBot(proj, bot) && bot.orgRole === 'foreman');

export const isPermanentWorkerBot = (proj: ProjRef, bot: BotTierRef): boolean =>
  Boolean(bot && !bot.ephemeral && !isProjectDirectorBot(proj, bot) && !isForemanBot(proj, bot));

export const isRetiredWorker = (bot: Pick<OrgRoleBotLike, 'ephemeral' | 'retiredMs'> | null | undefined): boolean =>
  Boolean(bot && bot.ephemeral && (bot.retiredMs ?? 0) > 0);

export function resolveBotOrgTier(proj: ProjRef, bot: BotTierRef): BotOrgTier {
  if (!bot || bot.ephemeral) return 'ephemeral';
  if (isProjectDirectorBot(proj, bot)) return 'director';
  return isForemanBot(proj, bot) ? 'foreman' : 'worker';
}

export const canToggleForemanRole = (proj: ProjRef, bot: Pick<OrgRoleBotLike, 'id' | 'ephemeral'> | null | undefined): boolean =>
  Boolean(bot && !bot.ephemeral && !isProjectDirectorBot(proj, bot));

export function canManageSubordinate(proj: ProjRef, manager: OrgRoleBotLike | null | undefined, sub: OrgRoleBotLike | null | undefined): boolean {
  if (!manager || !sub || manager.id === sub.id) return false;
  if (manager.projId !== undefined && sub.projId !== undefined && manager.projId !== sub.projId) return false;
  return isForemanBot(proj, manager) && isPermanentWorkerBot(proj, sub) && Boolean(manager.botUid?.trim());
}

/** BF-626 precedence: parentBotUid > parentBotId > groupId. */
export function resolveParentForeman<T extends OrgRoleBotLike>(bot: ParentRef, foremen: readonly T[]): T | null {
  const uid = bot.parentBotUid?.trim() ?? '';
  if (uid) {
    const byUid = foremen.find((f) => f.botUid?.trim() === uid);
    if (byUid) return byUid;
  }
  if (bot.parentBotId) {
    const byId = foremen.find((f) => f.id === bot.parentBotId);
    if (byId) return byId;
  }
  return bot.groupId != null ? (foremen.find((f) => f.groupId === bot.groupId) ?? null) : null;
}

export const resolveParentForemanUid = (bot: ParentRef, foremen: readonly OrgRoleBotLike[]): string =>
  resolveParentForeman(bot, foremen)?.botUid?.trim() ?? '';
