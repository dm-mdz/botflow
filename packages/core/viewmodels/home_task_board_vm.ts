import type { FeTaskStatus, NormalizedTaskEntity } from '../state/index';

export type CalmSemanticTone = 'neutral' | 'accent' | 'warning' | 'muted';

export interface TaskParentRollupVm<T extends NormalizedTaskEntity = NormalizedTaskEntity> {
  readonly groupKey: string;
  readonly parentTask: T | null;
  readonly children: readonly T[];
  readonly doneCount: number;
  readonly totalCount: number;
}

export function mapTaskStatusTone(status: FeTaskStatus): CalmSemanticTone {
  switch (status) {
    case 'IN_PROGRESS':
      return 'accent';
    case 'REVIEW':
    case 'BLOCKED':
      return 'warning';
    case 'DONE':
    case 'REJECTED':
      return 'muted';
    default:
      return 'neutral';
  }
}

/**
 * Collapses fine-grained child tasks under their parent (`upstreamId`) when the parent
 * exists in the same task slice, producing `doneCount / totalCount` rollup summaries.
 */
export function buildTaskParentRollups<T extends NormalizedTaskEntity>(
  tasks: readonly T[],
): {
  readonly standalone: readonly T[];
  readonly rollups: readonly TaskParentRollupVm<T>[];
} {
  const byId = new Map<number, T>(tasks.map((t) => [t.id, t]));
  const childrenByParent = new Map<number, T[]>();

  for (const task of tasks) {
    const pid = task.upstreamId;
    if (pid && pid > 0 && pid !== task.id && byId.has(pid)) {
      const list = childrenByParent.get(pid);
      if (list) list.push(task);
      else childrenByParent.set(pid, [task]);
    }
  }

  const rolledChildIds = new Set<number>();
  const rollups: TaskParentRollupVm<T>[] = [];
  for (const [parentId, children] of childrenByParent.entries()) {
    const parentTask = byId.get(parentId) ?? null;
    for (const child of children) rolledChildIds.add(child.id);
    const doneCount = children.filter((c) => c.status === 'DONE').length;
    rollups.push({
      groupKey: `parent:${parentId}`,
      parentTask,
      children,
      doneCount,
      totalCount: children.length,
    });
  }

  const standalone = tasks.filter(
    (t) => !rolledChildIds.has(t.id) && !childrenByParent.has(t.id),
  );
  return { standalone, rollups };
}
