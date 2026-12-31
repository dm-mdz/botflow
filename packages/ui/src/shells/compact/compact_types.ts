import type { Snippet } from 'svelte';
import { formatBytes } from '../../lib/format';
import type { ViewportMetricsPayload } from '../../app/host_platform_adapter';
import type { ConversationItem } from '../../bindings/chat.svelte';
import type { BotItem, ProjectItem } from '../../bindings/workspace.svelte';

export { formatBytes as formatFileSizeShort };

export type PhoneTabId = 'bots' | 'approvals' | 'master' | 'library' | 'devices';
export type PhoneSubpageId =
  | 'schedules'
  | 'plugins'
  | 'usage'
  | 'prefs'
  | 'accounts'
  | 'permissions'
  | 'security'
  | 'vault'
  | 'storage'
  | `plugin:${string}`;

export interface PhoneTakeoverRequest {
  readonly todoId: string;
  readonly projId: number;
  readonly deviceId?: string;
}

export interface PhoneShellSlotProps {
  botsSlot?: Snippet<
    [
      {
        activeProjId: number;
        onOpenDrawer: () => void;
        onSelectProject: (projId: number) => void;
        onSelectBotConv: (projId: number, bot: BotItem) => void;
        onSelectConv: (projId: number, conv: ConversationItem) => void;
        onToggleNotifications: () => void;
      },
    ]
  >;
  approvalsSlot?: Snippet<[{ onOpenTakeover: (todoId: string, projId: number) => void }]>;
  librarySlot?: Snippet<[{ activeProjId: number; onOpenPreviewUrl: (url: string, title?: string) => void }]>;
  devicesSlot?: Snippet<[{ onOpenRemoteDesk: (deviceId: string) => void; onOpenPairEnroll: () => void }]>;
  masterSlot?: Snippet<[{ activeProjId: number; onSelectProject: (projId: number) => void; onOpenChat: (convId: number, projId: number, botId?: number) => void; onOpenBotSpace: (botId: number, projId: number) => void }]>;
  vaultSlot?: Snippet<[{ onBack: () => void }]>;
  takeoverSlot?: Snippet<[{ request: PhoneTakeoverRequest; onClose: () => void }]>;
}

export interface PhoneProjectProgress {
  readonly done: number;
  readonly total: number;
  readonly pct: number;
  readonly latestLabel: string;
  readonly isComplete: boolean;
}

export const DEFAULT_PHONE_METRICS: ViewportMetricsPayload = {
  width: 390,
  height: 844,
  formFactor: 'phone',
  sizeClass: 'compact',
  orientation: 'portrait',
  safeAreaTop: 0,
  safeAreaBottom: 0,
  safeAreaLeft: 0,
  safeAreaRight: 0,
  keyboardHeight: 0,
};

/** Uncapped mm:ss elapsed stopwatch formatter for continuous voice dictation (BF-843). */
export function formatElapsedMmSs(totalSec: number): string {
  const safe = Number.isFinite(totalSec) && totalSec > 0 ? Math.floor(totalSec) : 0;
  const mm = String(Math.floor(safe / 60)).padStart(2, '0');
  const ss = String(safe % 60).padStart(2, '0');
  return `${mm}:${ss}`;
}

export function computeProjectProgress(
  project: ProjectItem,
  fallbackTaskCounts?: { done: number; total: number; latestTitle?: string },
): PhoneProjectProgress {
  let done = 0;
  let total = 0;
  let latestLabel = '';
  for (const st of project.stages ?? []) {
    if (typeof st.total === 'number' && st.total > 0) {
      total += st.total;
      done += Math.min(st.total, Math.max(0, st.done ?? 0));
    } else {
      total += 1;
      if (st.status === 'done') done += 1;
    }
    if (st.status === 'doing' && !latestLabel) {
      latestLabel = (st.title || st.name || '').trim();
    }
  }
  if (fallbackTaskCounts && fallbackTaskCounts.total > 0 && total === 0) {
    done = Math.min(fallbackTaskCounts.total, Math.max(0, fallbackTaskCounts.done));
    total = fallbackTaskCounts.total;
  }
  if (!latestLabel) {
    const lastStage = project.stages?.[project.stages.length - 1];
    latestLabel =
      fallbackTaskCounts?.latestTitle?.trim() ||
      lastStage?.title?.trim() ||
      lastStage?.name?.trim() ||
      project.stage?.trim() ||
      project.description?.trim() ||
      '等待任务派发';
  }
  const pct = total > 0 ? Math.min(100, Math.max(0, Math.round((done / total) * 100))) : 0;
  return { done, total, pct, latestLabel, isComplete: total > 0 && done >= total };
}

export function sortPhoneProjects(projects: readonly ProjectItem[]): ProjectItem[] {
  return projects
    .filter((p) => !p.archived)
    .slice()
    .sort((a, b) => (a.sortOrder ?? 9999) - (b.sortOrder ?? 9999) || a.id - b.id);
}

export function resolveProjectPrimaryBot(
  project: ProjectItem | undefined,
  bots: readonly BotItem[],
): BotItem | undefined {
  if (!project) return bots[0];
  if (project.managerBotId) {
    const mgr = bots.find((b) => b.id === project.managerBotId);
    if (mgr) return mgr;
  }
  return bots.find((b) => b.isManager) ?? bots[0];
}

export function formatShortDate(ms?: number): string {
  if (!ms || !Number.isFinite(ms) || ms <= 0) return '';
  const d = new Date(ms);
  return `${String(d.getMonth() + 1).padStart(2, '0')}/${String(d.getDate()).padStart(2, '0')}`;
}
