import type { ConversationItem } from '../../../bindings/chat.svelte';
import {
  isForemanBot,
  isProjectDirectorBot,
  type BotItem,
  type ProjectItem,
} from '../../../bindings/workspace.svelte';

export interface TreeExpandSeedNode {
  projId: number;
  leads: ReadonlyArray<{ leadId: number; isPrimary: boolean }>;
}

export function isSidebarDirectorBot(proj: ProjectItem, bot: BotItem): boolean {
  return isProjectDirectorBot(proj, bot);
}

export function isSidebarForemanBot(proj: ProjectItem, bot: BotItem): boolean {
  return isForemanBot(proj, bot);
}

/**
 * Authoritative Tier-2 Foreman check (D-3 Option A: zero name/role regex heuristics).
 * Tier-1 「一级项目管理」 is rendered as a pinned leaf node, never as a collapsible LeadNode.
 */
export function isSidebarLeadBot(proj: ProjectItem, bot: BotItem): boolean {
  return isForemanBot(proj, bot);
}

export function isSidebarCollabConv(
  conv: ConversationItem,
  botDmConvIds: ReadonlySet<number>,
): boolean {
  if (conv.dissolved) return false;
  if (botDmConvIds.has(conv.id)) return false;
  const rawKind = (conv as ConversationItem & { kind?: string }).kind;
  if (rawKind && rawKind !== 'named_group' && rawKind !== 'group') return false;
  return conv.isGroup;
}

export function matchesSidebarBot(bot: BotItem, q: string): boolean {
  return bot.name.toLowerCase().includes(q) || bot.role.toLowerCase().includes(q);
}

export interface TreeExpandSeedResult {
  projChanged: boolean;
  leadChanged: boolean;
  nextProj: Record<number, boolean>;
  nextLead: Record<number, boolean>;
  seededActive: boolean;
}

/**
 * BF-556: Seed initial expand defaults once per project/lead so switching
 * activeProjId never auto-collapses previously expanded projects or leads.
 */
export function seedTreeExpandMaps(
  nodes: readonly TreeExpandSeedNode[],
  activeProjId: number | null,
  currentProj: Readonly<Record<number, boolean>>,
  currentLead: Readonly<Record<number, boolean>>,
  alreadySeededActive: boolean,
  touchedProjs: ReadonlySet<number>,
  touchedLeads: ReadonlySet<number>,
): TreeExpandSeedResult {
  let projChanged = false;
  let leadChanged = false;
  let nextProj: Record<number, boolean> | null = null;
  let nextLead: Record<number, boolean> | null = null;
  let seededActive = alreadySeededActive;

  const setProj = (id: number, val: boolean): void => {
    if (currentProj[id] === val && (!nextProj || nextProj[id] === val)) return;
    if (!nextProj) nextProj = { ...currentProj };
    nextProj[id] = val;
    projChanged = true;
  };

  const setLead = (id: number, val: boolean): void => {
    if (currentLead[id] === val && (!nextLead || nextLead[id] === val)) return;
    if (!nextLead) nextLead = { ...currentLead };
    nextLead[id] = val;
    leadChanged = true;
  };

  for (const node of nodes) {
    const isInitialActive =
      !alreadySeededActive && activeProjId !== null && node.projId === activeProjId;
    if (!(node.projId in currentProj)) {
      setProj(node.projId, isInitialActive);
    } else if (isInitialActive && !touchedProjs.has(node.projId) && !currentProj[node.projId]) {
      setProj(node.projId, true);
    }

    for (const lead of node.leads) {
      const leadDefault = isInitialActive && lead.isPrimary;
      if (!(lead.leadId in currentLead)) {
        setLead(lead.leadId, leadDefault);
      } else if (leadDefault && !touchedLeads.has(lead.leadId) && !currentLead[lead.leadId]) {
        setLead(lead.leadId, true);
      }
    }

    if (isInitialActive) {
      seededActive = true;
    }
  }

  return {
    projChanged,
    leadChanged,
    nextProj: nextProj ?? { ...currentProj },
    nextLead: nextLead ?? { ...currentLead },
    seededActive,
  };
}
