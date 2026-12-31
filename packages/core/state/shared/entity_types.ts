import type { HostCapabilities, ViewportMetricsPayload } from '../../transport/index';

export type { HostCapabilities, ViewportMetricsPayload };

export type FeTaskStatus = 'OPEN' | 'IN_PROGRESS' | 'REVIEW' | 'BLOCKED' | 'DONE' | 'REJECTED';
export type TaskStatusGroup = 'active' | 'archived';

export interface NormalizedTaskEntity {
  readonly id: number;
  readonly projId: number;
  readonly title: string;
  readonly status: FeTaskStatus;
  readonly assigneeBotId: number | null;
  readonly upstreamId?: number | null;
  readonly batchId?: number | null;
  readonly updatedAtMs: number;
}

export interface TaskArchivePageState {
  readonly statusGroup: TaskStatusGroup;
  readonly updatedAfterMs: number | null;
  readonly hasMore: boolean;
  readonly totalCount: number;
}

export interface NormalizedBotVaultPerm {
  readonly id: number;
  readonly name: string;
  readonly retiredMs?: number | null;
  readonly vaultFillTerm?: boolean;
  readonly vaultFillBrowser?: boolean;
}

export type VaultGrantTodoAction = 'allow_once' | 'allow_bot' | 'deny';
export type VaultGrantUsageKind = 'browser_autofill' | 'term_secret' | 'vault_run';

/**
 * Canonical `4610 sec.todo.answer` request contract aligned with live
 * `src/api/local_rpc/bf_rpc_dispatch_sec_todo.c:455-469` (`/todo_id`, `/action`).
 */
export interface VaultGrantTodoAnswerRequest {
  readonly todo_id: string;
  readonly action: VaultGrantTodoAction;
}

export interface FeCoreStateSnapshot {
  readonly hostEpoch: number;
  readonly tasksById: Readonly<Record<number, NormalizedTaskEntity>>;
  readonly archivePageByProj: Readonly<Record<number, TaskArchivePageState>>;
  readonly botVaultPermsById: Readonly<Record<number, NormalizedBotVaultPerm>>;
}
