import { botStatusLabel, isBotBusy, type resolveBotStatusDisplay } from '../../../lib/bot_status';
import { t } from '../../../lib/i18n/index.svelte';
import { chatStore, type ConversationItem } from '../../../bindings/chat.svelte';
import {
  formatCompletedRelative,
  formatExactTimestamp,
  minuteClock,
  resolveBotLastCompleted,
} from '../../../bindings/minute_clock.svelte';
import { isRetiredWorker, resolveParentForeman } from '../../../bindings/org_role_policy';
import { presenceStore } from '../../../bindings/presence.svelte';
import { streamStore } from '../../../bindings/stream.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../../../bindings/workspace.svelte';
import { compareProjectOrder } from '../../../bindings/workspace_normalizers';
import {
  isSidebarCollabConv,
  isSidebarDirectorBot,
  isSidebarForemanBot,
  matchesSidebarBot,
} from './sidebar_tree_expand';

export { matchesSidebarBot };

export interface LeadNode {
  lead: BotItem;
  isPrimary: boolean;
  subBots: BotItem[];
  collabConvs: ConversationItem[];
  busySubCount: number;
}

export interface ProjectTreeNode {
  project: ProjectItem;
  directorBot: BotItem | null;
  leads: LeadNode[];
  directBots: BotItem[];
  orphanCollabConvs: ConversationItem[];
  busyCount: number;
  totalBotCount: number;
  matchesSearch: boolean;
}

export function sortActiveSidebarProjects(projects: readonly ProjectItem[]): ProjectItem[] {
  return projects.filter((p) => !p.archived).sort(compareProjectOrder);
}

export function formatConvTitle(conv: ConversationItem): string {
  if (conv.title.trim()) return conv.title.trim();
  const names = conv.memberBotIds
    .map((id) => workspaceStore.getBot(id)?.name)
    .filter((n): n is string => Boolean(n));
  if (names.length >= 2) return names.slice(0, 3).join(' · ');
  return t('未命名群聊');
}

export function buildProjectTreeNode(proj: ProjectItem, q: string): ProjectTreeNode {
  const visibleBots = workspaceStore.botsByProject(proj.id, false).filter((b) => !isRetiredWorker(b));
  const busyCount = visibleBots.filter((b) => isBotBusy(b)).length;
  const botDmConvIds = new Set(
    visibleBots.map((b) => b.dmConvId).filter((id): id is number => Boolean(id && id > 0)),
  );
  const allCollab = chatStore
    .conversationsByProject(proj.id, false)
    .filter((c) => isSidebarCollabConv(c, botDmConvIds));

  const permanentBots = visibleBots.filter((b) => !b.ephemeral);
  const directorRaw = permanentBots.find((b) => isSidebarDirectorBot(proj, b)) ?? null;
  const orderedLeads = permanentBots
    .filter((b) => isSidebarForemanBot(proj, b))
    .sort((a, b) => a.sortOrder - b.sortOrder || a.id - b.id);

  const leadIdSet = new Set(orderedLeads.map((b) => b.id));
  const subMap = new Map<number, BotItem[]>(orderedLeads.map((l) => [l.id, []]));
  const directPermanent: BotItem[] = [];

  const byUid = new Map<string, BotItem>();
  const byId = new Map<number, BotItem>();
  for (const b of permanentBots) {
    byId.set(b.id, b);
    if (b.botUid?.trim()) byUid.set(b.botUid.trim(), b);
  }

  const ephemeralWorkers: BotItem[] = [];
  for (const sub of visibleBots) {
    if (directorRaw && sub.id === directorRaw.id) continue;
    if (leadIdSet.has(sub.id)) continue;
    if (sub.ephemeral) {
      ephemeralWorkers.push(sub);
      continue;
    }
    // BF-626 strict precedence: parentBotUid > parentBotId > groupId
    const matchLead = resolveParentForeman(sub, orderedLeads);
    if (matchLead) subMap.get(matchLead.id)?.push(sub);
    else directPermanent.push(sub);
  }

  const sortSub = (a: BotItem, b: BotItem): number =>
    a.sortOrder - b.sortOrder || Number(b.pinned) - Number(a.pinned) || a.id - b.id;
  for (const subs of subMap.values()) subs.sort(sortSub);
  directPermanent.sort(sortSub);

  const workersByParent = new Map<number, BotItem[]>();
  const orphanWorkers: BotItem[] = [];
  if (ephemeralWorkers.length > 0) {
    ephemeralWorkers.sort((a, b) => a.sortOrder - b.sortOrder || a.id - b.id);
    for (const w of ephemeralWorkers) {
      const parent =
        (w.parentBotUid?.trim() ? byUid.get(w.parentBotUid.trim()) : undefined) ??
        (w.parentBotId ? byId.get(w.parentBotId) : undefined);
      if (parent) {
        (workersByParent.get(parent.id) ?? workersByParent.set(parent.id, []).get(parent.id)!).push(w);
      } else {
        orphanWorkers.push(w);
      }
    }
    for (const lead of orderedLeads) {
      const nextSubs: BotItem[] = [...(workersByParent.get(lead.id) ?? [])];
      for (const reg of subMap.get(lead.id) ?? []) {
        nextSubs.push(reg, ...(workersByParent.get(reg.id) ?? []));
      }
      subMap.set(lead.id, nextSubs);
    }
  }

  // Tier-1 「一级项目管理」 is ALWAYS a 0-child leaf: any ephemeral clones spawned from it sit in directBots.
  const allDirectBots: BotItem[] = [
    ...(directorRaw ? (workersByParent.get(directorRaw.id) ?? []) : []),
  ];
  for (const reg of directPermanent) {
    allDirectBots.push(reg, ...(workersByParent.get(reg.id) ?? []));
  }
  if (orphanWorkers.length > 0) allDirectBots.push(...orphanWorkers);

  const projNameHit = !q || proj.name.toLowerCase().includes(q);
  const directorBot =
    directorRaw && (projNameHit || matchesSidebarBot(directorRaw, q)) ? directorRaw : null;
  const leads: LeadNode[] = [];
  for (let idx = 0; idx < orderedLeads.length; idx += 1) {
    const lead = orderedLeads[idx]!;
    const isPrimary = idx === 0;
    const subs = subMap.get(lead.id) ?? [];
    const busySubCount = subs.filter((s) => isBotBusy(s)).length;
    if (projNameHit) {
      leads.push({ lead, isPrimary, subBots: subs, collabConvs: [], busySubCount });
      continue;
    }
    const leadHit = matchesSidebarBot(lead, q);
    const hitSubs = leadHit ? subs : subs.filter((b) => matchesSidebarBot(b, q));
    if (leadHit || hitSubs.length > 0) {
      leads.push({ lead, isPrimary, subBots: hitSubs, collabConvs: [], busySubCount });
    }
  }

  const directBots = projNameHit
    ? allDirectBots
    : allDirectBots.filter((b) => matchesSidebarBot(b, q));
  const orphanCollabConvs = projNameHit
    ? allCollab
    : allCollab.filter((c) => formatConvTitle(c).toLowerCase().includes(q));
  const matchesSearch =
    projNameHit ||
    directorBot !== null ||
    leads.length > 0 ||
    directBots.length > 0 ||
    orphanCollabConvs.length > 0;
  return {
    project: proj,
    directorBot,
    leads,
    directBots,
    orphanCollabConvs,
    busyCount,
    totalBotCount: visibleBots.length,
    matchesSearch,
  };
}

export const buildProjectNode = buildProjectTreeNode;

export function resolveSidebarRowStatus(
  bot: BotItem,
  info: ReturnType<typeof resolveBotStatusDisplay>,
): { text: string; title: string; pendingReview: boolean } {
  const pState = presenceStore.get(bot.id).state;
  if (pState === 'IDLE' && info.status === 'idle') {
    const done = resolveBotLastCompleted(
      bot,
      chatStore.conversations,
      (cid) => chatStore.getMessages(cid),
      (cid) => streamStore.get(cid),
    );
    if (done && done.finishedAtMs > 0) {
      return {
        text: formatCompletedRelative(done.finishedAtMs, minuteClock.nowMs, { compact: true }),
        title: formatExactTimestamp(done.finishedAtMs),
        pendingReview: done.pendingReview,
      };
    }
  }
  const text = info.status === 'waiting' && info.title ? info.title : botStatusLabel(info.status);
  return { text, title: info.title, pendingReview: false };
}
