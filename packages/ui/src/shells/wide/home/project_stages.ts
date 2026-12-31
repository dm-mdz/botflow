import {
  computeListReorderedIds,
  type ListDropPosition,
} from '../../../lib/list_dnd_helpers';
import {
  workspaceStore,
  type BotItem,
  type ProjectItem,
  type ProjectStage,
} from '../../../bindings/workspace.svelte';

export interface ProjectStageRow {
  id: string;
  name: string;
  done: number;
  total: number;
  nextStep: string;
}

export const STANDARD_RD_STAGES: readonly Omit<ProjectStageRow, 'id'>[] = [
  { name: '需求评审', done: 1, total: 1, nextStep: '确认接口与验收标准' },
  { name: '架构设计', done: 1, total: 2, nextStep: '完成模块拆分与数据结构' },
  { name: '核心开发', done: 0, total: 3, nextStep: '实现主链路并补充单元测试' },
  { name: '测试验收', done: 0, total: 2, nextStep: '完成回归验证与发布准备' },
];

type RawStageRecord = ProjectStage & {
  name?: string;
  done?: number;
  total?: number;
  next_step?: string;
  nextStep?: string;
  next?: string;
};

export function resolveProjectStages(proj: ProjectItem): ProjectStageRow[] {
  if (!Array.isArray(proj.stages) || proj.stages.length === 0) return [];
  return proj.stages.map((raw, idx) => {
    const rec = raw as RawStageRecord;
    const name = (typeof rec.name === 'string' && rec.name.trim()) || rec.title || '';
    const hasNumeric = typeof rec.total === 'number' && Number.isFinite(rec.total);
    const total = hasNumeric ? Math.max(0, Math.round(rec.total!)) : 1;
    const done =
      typeof rec.done === 'number' && Number.isFinite(rec.done)
        ? Math.max(0, Math.round(rec.done))
        : rec.status === 'done'
          ? total
          : 0;
    const nextStep =
      typeof rec.next_step === 'string'
        ? rec.next_step
        : typeof rec.nextStep === 'string'
          ? rec.nextStep
          : typeof rec.next === 'string'
            ? rec.next
            : '';
    return {
      id: rec.id || `st-${idx}`,
      name,
      done,
      total,
      nextStep,
    };
  });
}

export function toProjectStages(rows: readonly ProjectStageRow[]): ProjectStage[] {
  return rows
    .filter((r) => r.name.trim().length > 0)
    .map((r, idx) => {
      const done = Math.max(0, Math.round(Number(r.done) || 0));
      const total = Math.max(0, Math.round(Number(r.total) || 0));
      const status: ProjectStage['status'] =
        total > 0 && done >= total ? 'done' : done > 0 ? 'doing' : 'todo';
      const nextStep = r.nextStep.trim();
      return {
        id: r.id || `st-${idx}`,
        title: r.name.trim(),
        status,
        name: r.name.trim(),
        done,
        total,
        next_step: nextStep,
        nextStep,
      };
    });
}

export async function persistProjectStages(
  projId: number,
  rows: readonly ProjectStageRow[],
): Promise<void> {
  if (projId <= 0) return;
  await workspaceStore.updateProjectStages(projId, toProjectStages(rows)).catch(() => undefined);
}

export function summarizeStages(rows: readonly ProjectStageRow[], fallback?: string): string {
  const valid = rows.filter((r) => r.name.trim().length > 0);
  if (valid.length === 0) return fallback?.trim() || '未跟踪';
  const active = valid.find((r) => r.total === 0 || r.done < r.total) ?? valid[valid.length - 1];
  if (!active) return fallback?.trim() || '未跟踪';
  const ratio = active.total > 0 ? ` (${active.done}/${active.total})` : '';
  const next = active.nextStep.trim() ? ` · 下一步：${active.nextStep.trim()}` : '';
  return `${active.name.trim()}${ratio}${next}`;
}

export function applyBotOrder(bots: readonly BotItem[], order: readonly number[]): BotItem[] {
  if (order.length === 0) return [...bots];
  const rank = new Map<number, number>();
  order.forEach((id, idx) => rank.set(id, idx));
  return [...bots].sort((a, b) => {
    const ra = rank.get(a.id) ?? Number.MAX_SAFE_INTEGER;
    const rb = rank.get(b.id) ?? Number.MAX_SAFE_INTEGER;
    return ra - rb;
  });
}

export function shiftId(ids: readonly number[], id: number, delta: -1 | 1): number[] {
  const idx = ids.indexOf(id);
  const target = idx + delta;
  if (idx === -1 || target < 0 || target >= ids.length) return [...ids];
  const next = [...ids];
  const cur = next[idx];
  const other = next[target];
  if (cur !== undefined && other !== undefined) {
    next[idx] = other;
    next[target] = cur;
  }
  return next;
}
