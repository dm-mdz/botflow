<script lang="ts">
  import { untrack } from 'svelte';
  import { isEn } from '../../../lib/i18n/index.svelte';
  import { tasksStore, type TaskItem } from '../../../bindings/tasks.svelte';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import { ModalShell } from '../../common';
  import { toIntId } from '../../../lib/format';
  import { taskItemToWire, type RawTaskItem } from './task_wire';

  interface Props {
    open: boolean;
    projId?: number | null;
    tasks?: readonly RawTaskItem[];
    editingTask?: TaskItem | null;
    onClose: () => void;
    onCreated?: (task: RawTaskItem) => void;
  }

  let { open, projId = null, tasks = [], editingTask = null, onClose, onCreated }: Props = $props();

  const projectBots = $derived(
    projId && projId > 0 ? workspaceStore.botsByProject(projId) : workspaceStore.bots,
  );
  const upstreamChoices = $derived<readonly RawTaskItem[]>(
    tasks.length > 0
      ? tasks
      : tasksStore.tasks
          .filter((t) => (!projId || t.projId === projId) && t.id !== editingTask?.id)
          .map(taskItemToWire),
  );

  let title = $state('');
  let stageName = $state('制作');
  let assigneeBotId = $state('');
  let upstreamId = $state('');
  let description = $state('');
  let acceptCriteria = $state('');
  let submitting = $state(false);
  let hydrating = $state(false);
  let hydrateError = $state<string | null>(null);
  let hydrateAttempt = $state(0);
  let errorMsg = $state<string | null>(null);

  $effect(() => {
    if (!open) {
      untrack(() => { hydrating = false; });
      untrack(() => { hydrateError = null; });
      return;
    }
    if (editingTask) {
      untrack(() => { title = editingTask.title; });
      untrack(() => { stageName = editingTask.stage || '制作'; });
      untrack(() => { description = editingTask.description; });
      untrack(() => { acceptCriteria = editingTask.acceptCriteria || ''; });
      untrack(() => { assigneeBotId = editingTask.assigneeBotId ? String(editingTask.assigneeBotId) : ''; });
      untrack(() => { upstreamId = editingTask.upstreamId ? String(editingTask.upstreamId) : ''; });
      untrack(() => { errorMsg = null; });
      const attempt = hydrateAttempt;
      void attempt;
      if (tasksStore.isCompactTask(editingTask.id)) {
        let cancelled = false;
        const targetId = editingTask.id;
        const targetProjId = editingTask.projId;
        untrack(() => { hydrating = true; });
        untrack(() => { hydrateError = null; });
        void tasksStore
          .hydrateTask(targetProjId, targetId)
          .then((full) => {
            if (cancelled) return;
            title = full.title;
            stageName = full.stage || '制作';
            description = full.description;
            acceptCriteria = full.acceptCriteria || '';
            assigneeBotId = full.assigneeBotId ? String(full.assigneeBotId) : '';
            upstreamId = full.upstreamId ? String(full.upstreamId) : '';
            hydrating = false;
          })
          .catch(() => {
            if (cancelled) return;
            hydrating = false;
            hydrateError = isEn()
              ? 'Failed to load task details. Please retry before saving.'
              : '加载任务详情失败，请重试后保存';
          });
        return () => {
          cancelled = true;
        };
      }
      untrack(() => { hydrating = false; });
      untrack(() => { hydrateError = null; });
    } else {
      untrack(() => { hydrating = false; });
      untrack(() => { hydrateError = null; });
      if (!assigneeBotId && projectBots[0]) {
        untrack(() => { assigneeBotId = String(projectBots[0].id); });
      }
    }
  });

  function resetForm(): void {
    title = '';
    stageName = '制作';
    upstreamId = '';
    description = '';
    acceptCriteria = '';
    errorMsg = null;
  }

  async function handleSubmit(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    if (submitting || hydrating || Boolean(hydrateError)) return;
    const pid = toIntId(projId ?? editingTask?.projId);
    const botInt = toIntId(assigneeBotId || projectBots[0]?.id);
    if (!title.trim()) {
      errorMsg = '请输入任务标题';
      return;
    }
    if (pid <= 0) {
      errorMsg = '请先选择有效项目';
      return;
    }
    submitting = true;
    errorMsg = null;
    try {
      const upInt = toIntId(upstreamId);
      if (editingTask) {
        await tasksStore.updateTask(editingTask.id, {
          title: title.trim(),
          description: description.trim(),
          stage: stageName.trim() || undefined,
          assigneeBotId: botInt > 0 ? botInt : null,
          upstreamId: upInt > 0 ? upInt : null,
        });
      } else {
        const created = await tasksStore.createTask({
          projId: pid,
          title: title.trim(),
          description: description.trim(),
          assigneeBotId: botInt > 0 ? botInt : null,
          upstreamId: upInt > 0 ? upInt : null,
          stage: stageName.trim() || undefined,
          acceptCriteria: acceptCriteria.trim() || undefined,
        });
        onCreated?.(taskItemToWire(created));
      }
      resetForm();
      onClose();
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : '保存任务失败';
    } finally {
      submitting = false;
    }
  }
</script>

<ModalShell
  {open}
  title={editingTask ? '编辑任务' : '新建任务'}
  overlayId="modal:task-editor"
  {onClose}
>
  <form class="bf-tm-form" onsubmit={handleSubmit} data-testid="task-create-form">
    <header class="bf-tm-head">
      <h2 class="bf-tm-title">{editingTask ? '编辑任务' : '新建任务'}</h2>
      <button type="button" class="bf-tm-close" aria-label="关闭" onclick={onClose}>×</button>
    </header>

    <div class="bf-tm-body">
      <label class="bf-tm-field">
        <span>任务标题 *</span>
        <input
          type="text"
          class="bf-tm-in"
          placeholder="例如：撰写第 3 集分镜脚本"
          bind:value={title}
          data-testid="task-title-input"
        />
      </label>

      <div class="bf-tm-row">
        <label class="bf-tm-field">
          <span>执行 Bot *</span>
          <select class="bf-tm-in" bind:value={assigneeBotId} data-testid="task-bot-select">
            {#if projectBots.length === 0}
              <option value="">暂无可用 Bot</option>
            {:else}
              {#each projectBots as bot (bot.id)}
                <option value={String(bot.id)}>{bot.name} ({bot.vendor})</option>
              {/each}
            {/if}
          </select>
        </label>

        <label class="bf-tm-field">
          <span>阶段名称</span>
          <input type="text" class="bf-tm-in" placeholder="制作" bind:value={stageName} />
        </label>
      </div>

      <label class="bf-tm-field">
        <span>上游依赖任务（可选）</span>
        <select class="bf-tm-in" bind:value={upstreamId}>
          <option value="">无上游依赖</option>
          {#each upstreamChoices as t (t.id)}
            <option value={String(t.id)}>#{t.id} {t.title}</option>
          {/each}
        </select>
      </label>

      <label class="bf-tm-field">
        <span>任务目标与说明</span>
        <textarea class="bf-tm-in bf-tm-ta" rows="3" bind:value={description}></textarea>
      </label>

      <label class="bf-tm-field">
        <span>验收标准</span>
        <input
          type="text"
          class="bf-tm-in"
          placeholder="可量化交付标准"
          bind:value={acceptCriteria}
        />
      </label>

      {#if hydrating}
        <p class="bf-tm-hint" role="status" data-testid="task-modal-hydrating">
          {isEn() ? 'Loading full task details...' : '正在加载任务详情…'}
        </p>
      {/if}

      {#if hydrateError}
        <div class="bf-tm-err-row" role="alert" data-testid="task-modal-hydrate-error">
          <span class="bf-tm-err">{hydrateError}</span>
          <button
            type="button"
            class="bf-tm-btn"
            data-testid="task-modal-hydrate-retry"
            onclick={() => (hydrateAttempt += 1)}
          >
            {isEn() ? 'Retry' : '重试'}
          </button>
        </div>
      {/if}

      {#if errorMsg}
        <p class="bf-tm-err" role="alert">{errorMsg}</p>
      {/if}
    </div>

    <footer class="bf-tm-foot">
      <button type="button" class="bf-tm-btn" onclick={onClose}>取消</button>
      <button
        type="submit"
        class="bf-tm-btn bf-tm-primary"
        disabled={submitting || hydrating || Boolean(hydrateError)}
        data-testid="task-submit-create"
      >
        {submitting ? '提交中…' : editingTask ? '保存任务' : '创建任务'}
      </button>
    </footer>
  </form>
</ModalShell>

<style>
  .bf-tm-form {
    display: flex;
    flex-direction: column;
    max-height: 84vh;
  }

  .bf-tm-head,
  .bf-tm-foot {
    display: flex;
    align-items: center;
    justify-content: space-between;
    padding: var(--space-3) var(--space-4);
    border-bottom: 1px solid var(--color-border-subtle);
  }

  .bf-tm-foot {
    justify-content: flex-end;
    gap: var(--space-2);
    border-bottom: none;
    border-top: 1px solid var(--color-border-subtle);
  }

  .bf-tm-title {
    margin: 0;
    font-size: 0.96rem;
    font-weight: 600;
  }

  .bf-tm-close {
    border: none;
    background: transparent;
    color: var(--color-text-muted);
    font-size: 1.15rem;
    cursor: pointer;
  }

  .bf-tm-body {
    padding: var(--space-4);
    display: flex;
    flex-direction: column;
    gap: var(--space-3);
    overflow-y: auto;
  }

  .bf-tm-row {
    display: grid;
    grid-template-columns: 1fr 1fr;
    gap: var(--space-3);
  }

  .bf-tm-field {
    display: flex;
    flex-direction: column;
    gap: var(--space-1);
    font-size: 0.78rem;
    color: var(--color-text-secondary);
  }

  .bf-tm-in {
    padding: 7px 10px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-elevated);
    color: var(--color-text-primary);
    font-size: 0.84rem;
  }

  .bf-tm-ta {
    resize: vertical;
  }

  .bf-tm-hint {
    margin: 0;
    font-size: 0.78rem;
    color: var(--color-text-muted);
  }

  .bf-tm-err-row {
    display: flex;
    align-items: center;
    justify-content: space-between;
    gap: var(--space-2);
  }

  .bf-tm-err {
    margin: 0;
    font-size: 0.78rem;
    color: var(--color-danger);
  }

  .bf-tm-btn {
    padding: 6px 14px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-elevated);
    color: var(--color-text-primary);
    font-size: 0.82rem;
    cursor: pointer;
  }

  .bf-tm-primary {
    border: none;
    background: var(--color-accent);
    color: var(--color-text-inverse);
  }
</style>
