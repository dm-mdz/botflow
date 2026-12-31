import { SettledInteractionCache } from '@botflow/core/state/approvals';
import {
  buildVaultGrantAnswerPayload,
  type VaultGrantDecisionAction,
} from '@botflow/core/state/vault';
import { rpcClient } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { SyncRefreshScheduler } from './sync_refresh_coordinator';
import {
  isStaleTodoOrDecisionRpcError,
  tasksStore,
  type DecisionSettledRef,
} from './tasks.svelte';
import {
  CLOSED_TODO_ACTIONS,
  CLOSED_TODO_EVENTS,
  CLOSED_TODO_STATUSES,
  isValidTodoId,
  normalizeTodoItem,
  pickNonEmptyStr,
  type TodoId,
  type TodoItem,
  type TodoKind,
} from './todos_normalizer';
import { vaultStore } from './vault.svelte';

export { normalizeTodoItem, type TodoId, type TodoItem, type TodoKind };

const TODO_TOMBSTONE_TTL_MS = 15_000;

class TodosStore {
  items = $state<TodoItem[]>([]);
  private unsub: (() => void) | null = null;
  private unsubDecision: (() => void) | null = null;
  private backfilledIds = new Set<string>();
  private closedTodoIds = new Map<string, number>();
  private settledCache = new SettledInteractionCache();
  private inFlightSubmitIds = new Set<string>();
  private livePushAtMs = new Map<string, number>();
  private refreshGen = 0;
  private syncScheduler = new SyncRefreshScheduler({
    initialDebounceMs: 800,
    minCooldownMs: 4000,
    run: () => this.refresh().catch(() => undefined),
  });

  setDocumentHidden(hidden: boolean): void {
    this.syncScheduler.setHidden(hidden);
  }

  clearPendingSyncReload(): void {
    this.syncScheduler.cancelPending();
  }

  resetForHostSwitch(): void {
    this.refreshGen += 1;
    this.syncScheduler.reset();
    this.backfilledIds.clear();
    this.closedTodoIds.clear();
    this.settledCache.clear();
    this.inFlightSubmitIds.clear();
    this.livePushAtMs.clear();
    this.items = [];
  }

  get inFlightIds(): ReadonlySet<string> {
    return this.inFlightSubmitIds;
  }

  isSettled(idStr: string, nowMs = Date.now()): boolean {
    return this.settledCache.isSettled(idStr, nowMs);
  }

  markSubmitStart(idStr: string): void {
    const key = idStr.trim();
    if (key) this.inFlightSubmitIds.add(key);
  }

  markSubmitEnd(idStr: string): void {
    const key = idStr.trim();
    if (key) this.inFlightSubmitIds.delete(key);
  }

  private evictClosedTodo(idStr: string): void {
    const key = idStr.trim();
    if (!key) return;
    const now = Date.now();
    this.backfilledIds.delete(key);
    this.livePushAtMs.delete(key);
    this.inFlightSubmitIds.delete(key);
    this.closedTodoIds.set(key, now);
    this.settledCache.markSettled(key, now);
    this.items = this.items.filter((t) => String(t.id) !== key);
  }

  init(): void {
    if (!this.unsub) {
      this.unsub = pushRouter.onTopic(TOPICS.TOPIC_TODO, (payload) => {
        this.ingestTodoPush(payload);
      });
    }
    if (!this.unsubDecision) {
      this.unsubDecision = tasksStore.onDecisionSettled((ref) => {
        this.removeByDecision(ref);
      });
    }
  }

  removeByDecision(ref: DecisionSettledRef): void {
    const targetId = ref.decisionId && ref.decisionId > 0 ? ref.decisionId : 0;
    const targetUid = ref.decisionUid?.trim() ?? '';
    const targetTodoId = ref.m4TodoId?.trim() ?? '';
    if (!targetId && !targetUid && !targetTodoId) return;
    const now = Date.now();
    if (targetUid) this.settledCache.markSettled(targetUid, now);
    if (targetId > 0) this.settledCache.markSettled(String(targetId), now);
    if (targetTodoId) this.settledCache.markSettled(targetTodoId, now);
    const removedIds: string[] = [];
    const next = this.items.filter((t) => {
      if (targetTodoId && String(t.id) === targetTodoId) {
        removedIds.push(String(t.id));
        return false;
      }
      if (targetUid && (t.decisionUid === targetUid || (t.kind === 'decision' && t.scopePattern === targetUid))) {
        removedIds.push(String(t.id));
        return false;
      }
      if (targetId > 0 && t.decisionId === targetId) {
        removedIds.push(String(t.id));
        return false;
      }
      return true;
    });
    if (removedIds.length > 0) {
      for (const rid of removedIds) {
        this.backfilledIds.delete(rid);
        this.livePushAtMs.delete(rid);
        this.closedTodoIds.set(rid, now);
        this.settledCache.markSettled(rid, now);
      }
      this.items = next;
    }
  }

  ingestTodoPush(payload: Record<string, unknown>): void {
    const eventName = String(payload.event ?? payload.type ?? '').trim().toLowerCase();
    const rawTodo =
      payload.todo && typeof payload.todo === 'object'
        ? (payload.todo as Record<string, unknown>)
        : payload;
    const action = String(payload.action ?? rawTodo.action ?? 'upsert').trim().toLowerCase();
    const rawKind = String(rawTodo.kind ?? payload.kind ?? '').trim().toLowerCase();
    // P1-BF651-2: Intercept sync control notifications on TOPIC_TODO (event/action/kind === 'sync');
    // reconcile via sec.todo.list instead of enqueuing phantom id=0 items.
    if (
      eventName === 'sync' ||
      eventName === 'todo_sync' ||
      eventName === 'sync_applied' ||
      action === 'sync' ||
      rawKind === 'sync'
    ) {
      this.syncScheduler.schedule();
      return;
    }
    // QA-W1-05: C core emits minimal `{event:"decision_todo_open"|"decision_todo_closed"|"decision_todo_expired", id:<decision_id>, proj_id}`
    // on TOPIC_TODO without a real todo_id/title/kind. Never enqueue these stubs as phantom "待处理请求" items.
    if (eventName === 'decision_todo_open') {
      return;
    }
    if (
      eventName === 'decision_todo_closed' ||
      eventName === 'decision_todo_expired' ||
      eventName === 'decision_todo_answered'
    ) {
      const decId = Number(payload.decision_id ?? payload.id ?? 0);
      const decUid = String(payload.decision_uid ?? payload.decisionUid ?? '').trim();
      const m4TodoId = String(payload.m4_todo_id ?? payload.todo_id ?? '').trim();
      this.removeByDecision({
        decisionId: Number.isFinite(decId) && decId > 0 ? decId : undefined,
        decisionUid: decUid || undefined,
        m4TodoId: m4TodoId || undefined,
      });
      if (m4TodoId && isValidTodoId(m4TodoId)) this.evictClosedTodo(m4TodoId);
      return;
    }

    const rawStatus = String(rawTodo.status ?? payload.status ?? '').trim().toLowerCase();
    const hasRealTodoId = isValidTodoId(rawTodo.todo_id) || isValidTodoId(payload.todo_id);
    const rawId = rawTodo.todo_id ?? rawTodo.id ?? payload.todo_id ?? payload.id;
    const validId = isValidTodoId(rawId);
    const idStr = validId ? String(rawId).trim() : '';
    if (
      CLOSED_TODO_EVENTS.has(eventName) ||
      CLOSED_TODO_ACTIONS.has(action) ||
      CLOSED_TODO_STATUSES.has(rawStatus)
    ) {
      if (idStr) this.evictClosedTodo(idStr);
      return;
    }
    // P1-BF651-2: Never enqueue missing/zero/negative todo IDs as phantom red-badge items.
    if (!validId) {
      return;
    }
    // Reject bare notification stubs lacking todo_id, kind, and substantive content.
    if (
      !hasRealTodoId &&
      !rawTodo.kind &&
      !pickNonEmptyStr(rawTodo.title, rawTodo.question, rawTodo.prompt, rawTodo.detail) &&
      !rawTodo.detail_json &&
      !rawTodo.payload_json &&
      !rawTodo.options_json
    ) {
      return;
    }
    const item = normalizeTodoItem({
      ...rawTodo,
      ...(idStr && rawTodo.todo_id === undefined && rawTodo.id === undefined ? { todo_id: idStr } : {}),
    });
    if (!item) return;
    const itemKey = String(item.id);
    if (item.status && CLOSED_TODO_STATUSES.has(item.status.toLowerCase())) {
      this.evictClosedTodo(itemKey);
      return;
    }
    if (this.settledCache.isSettled(itemKey, Date.now())) {
      return;
    }
    this.livePushAtMs.set(itemKey, Date.now());
    const idx = this.items.findIndex((t) => String(t.id) === itemKey);
    if (idx >= 0) {
      this.items[idx] = item;
    } else {
      this.items = [...this.items, item];
    }
    if (
      item.kind === 'secure_store' &&
      (!item.scopePattern || !item.username || !item.detail) &&
      !this.backfilledIds.has(itemKey)
    ) {
      this.backfilledIds.add(itemKey);
      void this.refresh().catch(() => undefined);
    }
  }

  /**
   * BF-528 (P4-Q1=A): Allow same (projId, convId) todos plus convId===0 background
   * todos belonging to currentBotId (within same proj or global projId===0).
   */
  forConversation(projId: number, convId: number, currentBotId?: number): TodoItem[] {
    return this.items.filter((t) => {
      if (t.projId === projId && t.convId === convId) return true;
      if (
        t.convId === 0 &&
        currentBotId &&
        currentBotId > 0 &&
        t.botId === currentBotId &&
        (t.projId === 0 || t.projId === projId)
      ) {
        return true;
      }
      return false;
    });
  }

  getById(todoId: TodoId): TodoItem | undefined {
    const target = String(todoId).trim();
    return this.items.find((t) => String(t.id) === target);
  }

  async refresh(): Promise<void> {
    const myGen = ++this.refreshGen;
    const reqStartedAt = Date.now();
    const res = await rpcClient.call<{
      items?: Record<string, unknown>[];
      todos?: Record<string, unknown>[];
    }>('sec.todo.list', {});
    if (myGen !== this.refreshGen) return;
    if (!Array.isArray(res?.items) && !Array.isArray(res?.todos)) return;
    const now = Date.now();
    for (const [idKey, closedAt] of this.closedTodoIds.entries()) {
      if (now - closedAt >= TODO_TOMBSTONE_TTL_MS) {
        this.closedTodoIds.delete(idKey);
      }
    }
    const rawList = Array.isArray(res?.items)
      ? res.items
      : Array.isArray(res?.todos)
        ? res.todos
        : [];
    const mergedById = new Map<string, TodoItem>();
    for (const raw of rawList) {
      if (!raw || typeof raw !== 'object') continue;
      const item = normalizeTodoItem(raw);
      if (!item) continue;
      if (item.status && CLOSED_TODO_STATUSES.has(item.status.toLowerCase())) continue;
      const idStr = String(item.id);
      if (this.closedTodoIds.has(idStr)) continue;
      mergedById.set(idStr, item);
    }
    // BF-651 Epoch Fencing: Only retain live-pushed pending items that arrived IN-FLIGHT (>= reqStartedAt);
    // evict all pre-request ghost remnants absent from the authoritative sec.todo.list snapshot.
    for (const existing of this.items) {
      const idStr = String(existing.id);
      if (mergedById.has(idStr) || this.closedTodoIds.has(idStr)) continue;
      if (existing.status && CLOSED_TODO_STATUSES.has(existing.status.toLowerCase())) continue;
      const pushedAt = this.livePushAtMs.get(idStr);
      if (pushedAt !== undefined && pushedAt >= reqStartedAt) {
        mergedById.set(idStr, existing);
      }
    }
    for (const [idKey, pushedAt] of this.livePushAtMs.entries()) {
      if (pushedAt < reqStartedAt && !mergedById.has(idKey)) {
        this.livePushAtMs.delete(idKey);
      }
    }
    this.items = Array.from(mergedById.values());
  }

  async answerVaultGrant(
    todoId: TodoId,
    action: VaultGrantDecisionAction,
  ): Promise<{ settledByOtherDevice: boolean }> {
    const idStr = String(todoId).trim();
    const body = buildVaultGrantAnswerPayload(idStr, action);
    this.inFlightSubmitIds.add(idStr);
    try {
      await rpcClient.call('sec.todo.answer', { ...body });
      this.evictClosedTodo(idStr);
      return { settledByOtherDevice: false };
    } catch (err) {
      if (isStaleTodoOrDecisionRpcError(err, 'todo')) {
        this.evictClosedTodo(idStr);
        return { settledByOtherDevice: true };
      }
      throw err;
    } finally {
      this.inFlightSubmitIds.delete(idStr);
    }
  }

  async answer(
    todoId: TodoId,
    action: 'allow_once' | 'allow_always' | 'allow_bot' | 'deny' | 'hand_back',
    opts?: { note?: string; answerJson?: string; refId?: string }
  ): Promise<void> {
    const idStr = String(todoId).trim();
    if (action === 'allow_bot') {
      await this.answerVaultGrant(idStr, 'allow_bot');
      return;
    }
    const item = this.getById(idStr);
    if (item?.kind === 'secure_store') {
      throw new Error('凭据录入请求必须通过 SecureStoreModal 敏感通道提交');
    }
    if ((item?.dangerous || item?.allowAlwaysDisabled) && action === 'allow_always') {
      throw new Error('高危黑名单命令禁止勾选“总是允许”');
    }
    const params: Record<string, unknown> = {
      todo_id: idStr,
      action,
      note: opts?.note ?? '',
      is_human: true,
    };
    if (opts?.answerJson) params.answer_json = opts.answerJson;
    if (opts?.refId) params.ref_id = opts.refId;
    this.inFlightSubmitIds.add(idStr);
    try {
      await rpcClient.call('sec.todo.answer', params);
    } catch (err) {
      if (!isStaleTodoOrDecisionRpcError(err, 'todo')) throw err;
      this.evictClosedTodo(idStr);
      if (item && (item.kind === 'decision' || item.decisionId || item.decisionUid)) {
        tasksStore.markDecisionAnsweredLocal({
          decisionId: item.decisionId,
          decisionUid: item.decisionUid ?? (item.kind === 'decision' ? item.scopePattern : undefined),
          m4TodoId: idStr,
        });
      }
      void this.refresh().catch(() => undefined);
      return;
    } finally {
      this.inFlightSubmitIds.delete(idStr);
    }
    this.evictClosedTodo(idStr);
    if (item && (item.kind === 'decision' || item.decisionId || item.decisionUid)) {
      tasksStore.markDecisionAnsweredLocal({
        decisionId: item.decisionId,
        decisionUid: item.decisionUid ?? (item.kind === 'decision' ? item.scopePattern : undefined),
        m4TodoId: idStr,
      });
    }
  }

  async submitSecureStore(
    todoId: TodoId,
    payload: {
      vaultKey: string;
      secretValue: string;
      rememberInVault: boolean;
      scope?: string;
      username?: string;
      note?: string;
    }
  ): Promise<void> {
    const idStr = String(todoId).trim();
    const existing = this.getById(idStr);
    const ticketId = existing?.ticketId?.trim() || idStr;
    const scope = payload.scope?.trim();
    const username = payload.username?.trim();
    const note = payload.note?.trim();
    try {
      await rpcClient.callSensitive('sec.vault.submit', {
        ticket_id: ticketId,
        secret: payload.secretValue,
        todo_id: idStr,
        vault_key: payload.vaultKey,
        value: payload.secretValue,
        secret_value: payload.secretValue,
        remember: payload.rememberInVault,
        ...(scope ? { scope } : {}),
        ...(username ? { username } : {}),
        ...(note ? { note } : {}),
      });
    } catch (err) {
      if (isStaleTodoOrDecisionRpcError(err, 'todo')) {
        this.evictClosedTodo(idStr);
        void this.refresh().catch(() => undefined);
      }
      throw err;
    }
    this.evictClosedTodo(idStr);
    if (payload.rememberInVault) {
      vaultStore.markDirty();
    }
  }

}

export const todosStore = new TodosStore();
