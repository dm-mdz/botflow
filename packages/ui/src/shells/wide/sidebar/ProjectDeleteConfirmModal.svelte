<script lang="ts">
  import { t } from '../../../lib/i18n/index.svelte';
  import type { ProjectItem } from '../../../bindings/workspace.svelte';
  import { ModalShell } from '../../../components/common';

  interface Props {
    project: ProjectItem | null;
    busy?: boolean;
    onCancel: () => void;
    onConfirm: (proj: ProjectItem) => void;
  }

  let { project, busy = false, onCancel, onConfirm }: Props = $props();
</script>

<ModalShell
  open={project !== null}
  title={t('确认删除项目')}
  overlayId="project-delete-confirm"
  size="md"
  onClose={onCancel}
>
  {#if project}
    <div class="bf-pd-box" data-testid="project-delete-confirm-modal">
      <header class="bf-pd-head">
        <h3>{t('确认删除项目')}</h3>
        <button type="button" class="bf-pd-x" aria-label={t('取消')} onclick={onCancel}>×</button>
      </header>
      <p class="bf-pd-msg">
        {t(
          '确定要删除项目「{name}」吗？该操作将移除该项目下的会话、Bot 配置与任务记录（不会删除磁盘上的本地项目文件）。',
          { name: project.name },
        )}
      </p>
      <footer class="bf-pd-foot">
        <button
          type="button"
          class="bf-pd-btn"
          data-testid="project-delete-cancel-btn"
          disabled={busy}
          onclick={onCancel}
        >
          {t('取消')}
        </button>
        <button
          type="button"
          class="bf-pd-btn is-danger"
          data-testid="project-delete-confirm-btn"
          disabled={busy}
          onclick={() => onConfirm(project)}
        >
          {busy ? t('删除中…') : t('确认删除')}
        </button>
      </footer>
    </div>
  {/if}
</ModalShell>

<style>
  .bf-pd-box {
    display: flex;
    flex-direction: column;
    gap: var(--space-3);
    padding: var(--space-4);
  }
  .bf-pd-head {
    display: flex;
    align-items: center;
    justify-content: space-between;
    gap: var(--space-2);
  }
  .bf-pd-head h3 {
    margin: 0;
    font-size: 0.96rem;
    color: var(--color-text-primary);
  }
  .bf-pd-x {
    width: 26px;
    height: 26px;
    border: none;
    border-radius: var(--radius-sm);
    background: transparent;
    color: var(--color-text-muted);
    font-size: 1.1rem;
    cursor: pointer;
  }
  .bf-pd-msg {
    margin: 0;
    font-size: 0.84rem;
    line-height: 1.5;
    color: var(--color-text-secondary);
  }
  .bf-pd-foot {
    display: flex;
    justify-content: flex-end;
    gap: var(--space-2);
  }
  .bf-pd-btn {
    padding: 6px 14px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-strong);
    background: var(--color-surface-elevated);
    color: var(--color-text-primary);
    font-size: 0.8rem;
    cursor: pointer;
  }
  .bf-pd-btn.is-danger {
    border-color: var(--color-danger);
    background: var(--color-danger);
    color: var(--color-text-inverse);
    font-weight: 600;
  }
  .bf-pd-btn:disabled {
    opacity: 0.6;
    cursor: default;
  }
</style>
