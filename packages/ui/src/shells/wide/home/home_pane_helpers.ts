/**
 * Derived card grouping and localized header formatting helpers for HomePane.svelte.
 */
import { isEn } from '../../../lib/i18n/index.svelte';
import { acctUsageStore } from '../../../bindings/acct_usage.svelte';
import {
  isForemanBot,
  isProjectDirectorBot,
  workspaceStore,
  type BotItem,
  type ProjectItem,
} from '../../../bindings/workspace.svelte';

export type HomeViewMode = 'compact' | 'detailed';
export const HOME_MODE_PREFIX = 'mode:';

export interface CompactCardEntry {
  key: string;
  proj: ProjectItem;
  leadBot: BotItem | null;
  subBots: BotItem[];
}

export function buildCompactCardEntries(visibleProjects: readonly ProjectItem[]): CompactCardEntry[] {
  const out: CompactCardEntry[] = [];
  for (const proj of visibleProjects) {
    const bots = workspaceStore.botsByProject(proj.id, false);
    if (bots.length === 0) {
      out.push({ key: `proj-${proj.id}-empty`, proj, leadBot: null, subBots: [] });
      continue;
    }
    const directors = bots
      .filter((b) => isProjectDirectorBot(proj, b))
      .sort(
        (a, b) =>
          (proj.managerBotId === a.id ? 0 : 1) - (proj.managerBotId === b.id ? 0 : 1) ||
          a.sortOrder - b.sortOrder ||
          a.id - b.id,
      );
    const foremen = bots
      .filter((b) => isForemanBot(proj, b))
      .sort((a, b) => a.sortOrder - b.sortOrder || a.id - b.id);
    const primaryLead = directors[0] ?? foremen[0] ?? bots[0]!;
    const tierOf = (b: BotItem): number =>
      isProjectDirectorBot(proj, b) ? 0 : isForemanBot(proj, b) ? 1 : 2;
    const subBots = bots
      .filter((b) => b.id !== primaryLead.id)
      .sort((a, b) => tierOf(a) - tierOf(b) || a.sortOrder - b.sortOrder || a.id - b.id);
    out.push({
      key: `proj-${proj.id}-lead-${primaryLead.id}`,
      proj,
      leadBot: primaryLead,
      subBots,
    });
  }
  return out;
}

export function computeTodayTokens(): number {
  let total = 0;
  for (const rec of acctUsageStore.usageRecords) {
    total += (rec.inputTokens ?? 0) + (rec.outputTokens ?? 0);
  }
  return total;
}

export function formatHomeGreeting(focusedProject: ProjectItem | null, pendingTodoCount: number): string {
  if (focusedProject) {
    return isEn() ? `${focusedProject.name} · Progress` : `${focusedProject.name} · 项目进展`;
  }
  const hour = new Date().getHours();
  if (isEn()) {
    const prefix = hour < 12 ? 'Good morning' : hour < 18 ? 'Good afternoon' : 'Good evening';
    return pendingTodoCount > 0
      ? `${prefix}, ${pendingTodoCount} item${pendingTodoCount > 1 ? 's' : ''} waiting`
      : `${prefix}, all caught up`;
  }
  const prefix = hour < 12 ? '早上好' : hour < 18 ? '下午好' : '晚上好';
  return pendingTodoCount > 0
    ? `${prefix}，有 ${pendingTodoCount} 件事等你处理`
    : `${prefix}，现在没有等你的事`;
}

export function formatHomeDateLabel(): string {
  const d = new Date();
  if (isEn()) {
    return d.toLocaleDateString('en-US', { month: 'short', day: 'numeric', weekday: 'long' });
  }
  const weekdays = ['星期日', '星期一', '星期二', '星期三', '星期四', '星期五', '星期六'];
  return `${d.getMonth() + 1}月${d.getDate()}日 ${weekdays[d.getDay()] ?? ''}`;
}
