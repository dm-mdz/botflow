<script lang="ts">
  import { untrack } from 'svelte';
  import '../../styles/modal_form.css';
  import { t } from '../../lib/i18n/index.svelte';
  import { hasNativeFsDialog, hostBridge } from '../../app/host_platform_adapter';
  import { routerStore } from '../../bindings/router.svelte';
  import { workspaceStore, type ProjectItem } from '../../bindings/workspace.svelte';
  import { ModalShell } from '../common';
  import ProjectRemoteWorkspaces from './ProjectRemoteWorkspaces.svelte';

  interface Props {
    open?: boolean;
    mode?: 'create' | 'edit';
    project?: ProjectItem | null;
    onClose?: () => void;
    onSaved?: (projId: number) => void;
    onDeleted?: (projId: number) => void;
  }

  let { open, mode, project, onClose, onSaved, onDeleted }: Props = $props();

  const isOpen = $derived(open ?? routerStore.projectModalMode !== null);
  const effectiveMode = $derived<'create' | 'edit'>(
    mode ?? routerStore.projectModalMode ?? 'create',
  );
  const editingProj = $derived<ProjectItem | null>(
    project !== undefined
      ? project
      : effectiveMode === 'edit' && routerStore.projId > 0
        ? (workspaceStore.getProject(routerStore.projId) ?? null)
        : null,
  );

  let name = $state('');
  let workDir = $state('');
  let stage = $state('');
  let description = $state('');
  let busy = $state(false);
  let confirmDelete = $state(false);
  let errorMsg = $state<string | null>(null);
  let fsHint = $state<string | null>(null);
  let workDirInputEl = $state<HTMLInputElement | null>(null);
  let remoteWsRef = $state<ProjectRemoteWorkspaces | undefined>(undefined);

  function closeModal(): void {
    if (onClose) onClose();
    else routerStore.projectModalMode = null;
  }

  $effect(() => {
    if (!isOpen) return;
    untrack(() => { name = effectiveMode === 'edit' && editingProj ? editingProj.name : ''; });
    untrack(() => { workDir = effectiveMode === 'edit' && editingProj ? editingProj.workspacePath : ''; });
    untrack(() => { stage = effectiveMode === 'edit' && editingProj ? (editingProj.stage ?? '') : ''; });
    untrack(() => { description = effectiveMode === 'edit' && editingProj ? (editingProj.description ?? '') : ''; });
    untrack(() => { confirmDelete = false; });
    untrack(() => { errorMsg = null; });
    untrack(() => { fsHint = null; });
  });

  async function handlePickDir(): Promise<void> {
    if (!hasNativeFsDialog()) {
      fsHint = t('iPad 控制端无本机目录选择框，请直接输入主电脑路径');
      workDirInputEl?.focus();
      return;
    }
    fsHint = null;
    try {
      const chosen = await hostBridge.openDirDialog({ title: '选择项目工作目录' });
      if (chosen) workDir = chosen;
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : '打开目录选择器失败';
    }
  }

  async function handleSubmit(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    if (busy) return;
    const trimmedName = name.trim();
    if (!trimmedName) {
      errorMsg = '请输入项目名称';
      return;
    }
    busy = true;
    errorMsg = null;
    try {
      if (effectiveMode === 'create') {
        const created = await workspaceStore.createProject({
          name: trimmedName,
          description: description.trim(),
          workspacePath: workDir.trim(),
          stage: stage.trim(),
        });
        if (created.id > 0) {
          routerStore.projId = created.id;
          routerStore.homeScopeAll = false;
          onSaved?.(created.id);
        }
      } else if (editingProj) {
        await workspaceStore.updateProject(editingProj.id, {
          name: trimmedName,
          description: description.trim(),
          workspacePath: workDir.trim(),
          stage: stage.trim(),
        });
        await remoteWsRef?.saveAllLoaded();
        onSaved?.(editingProj.id);
      }
      closeModal();
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : '保存项目失败';
    } finally {
      busy = false;
    }
  }

  async function handleArchive(): Promise<void> {
    if (busy || !editingProj) return;
    busy = true;
    errorMsg = null;
    try {
      await workspaceStore.archiveProject(editingProj.id, !editingProj.archived);
      onSaved?.(editingProj.id);
      closeModal();
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : '归档项目失败';
    } finally {
      busy = false;
    }
  }

  async function handleDelete(): Promise<void> {
    if (busy || !editingProj) return;
    busy = true;
    errorMsg = null;
    try {
      const deletedId = editingProj.id;
      await workspaceStore.deleteProject(deletedId);
      if (routerStore.projId === deletedId) {
        routerStore.projId = workspaceStore.projects[0]?.id ?? 0;
        routerStore.homeScopeAll = true;
        routerStore.navigate('home');
      }
      onDeleted?.(deletedId);
      closeModal();
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : '删除项目失败';
    } finally {
      busy = false;
    }
  }
</script>

<ModalShell
  open={isOpen}
  title={effectiveMode === 'create' ? '新建项目' : '编辑项目'}
  overlayId="project-modal"
  onClose={closeModal}
>
  <form class="bf-mf-form" data-testid="project-modal" onsubmit={handleSubmit}>
    <header class="bf-mf-head">
      <h3>{effectiveMode === 'create' ? '新建项目' : '编辑项目'}</h3>
      <button type="button" class="bf-mf-x" aria-label="关闭" onclick={closeModal}>×</button>
    </header>

    <div class="bf-mf-body">
      <label class="bf-mf-field">
        <span>项目名称</span>
        <input
          type="text"
          class="bf-mf-in"
          data-testid="proj-name-input"
          placeholder="例如：01_核心架构"
          bind:value={name}
        />
      </label>

      <label class="bf-mf-field">
        <span>本机工作目录</span>
        <div class="bf-mf-row">
          <input
            bind:this={workDirInputEl}
            type="text"
            class="bf-mf-in bf-mf-grow"
            data-testid="proj-dir-input"
            placeholder="输入或选择本地工作目录"
            bind:value={workDir}
          />
          <button
            type="button"
            class="bf-mf-sec"
            data-testid="proj-pick-dir-btn"
            onclick={() => void handlePickDir()}
          >
            选择目录
          </button>
        </div>
        {#if fsHint}
          <p class="bf-mf-hint" role="status" data-testid="proj-dir-fs-hint">{fsHint}</p>
        {/if}
      </label>

      {#if effectiveMode === 'edit' && editingProj}
        <ProjectRemoteWorkspaces bind:this={remoteWsRef} open={isOpen} project={editingProj} />
      {/if}

      <label class="bf-mf-field">
        <span>当前阶段（可选）</span>
        <input
          type="text"
          class="bf-mf-in"
          data-testid="proj-stage-input"
          placeholder="例如：需求分析 / 开发中 / 验收"
          bind:value={stage}
        />
      </label>

      <label class="bf-mf-field">
        <span>项目描述（可选）</span>
        <textarea
          class="bf-mf-in bf-mf-ta"
          rows="3"
          data-testid="proj-desc-input"
          placeholder="简述项目目标或协作约束"
          bind:value={description}
        ></textarea>
      </label>

      {#if errorMsg}
        <p class="bf-mf-err" role="alert" data-testid="proj-modal-error">{errorMsg}</p>
      {/if}
    </div>

    <footer class="bf-mf-foot">
      {#if effectiveMode === 'edit' && editingProj}
        <div class="bf-mf-left">
          <button
            type="button"
            class="bf-mf-sec"
            data-testid="proj-archive-btn"
            disabled={busy}
            onclick={() => void handleArchive()}
          >
            {editingProj.archived ? '取消归档' : '归档'}
          </button>
          {#if !confirmDelete}
            <button
              type="button"
              class="bf-mf-danger"
              data-testid="proj-delete-btn"
              disabled={busy}
              onclick={() => (confirmDelete = true)}
            >
              删除
            </button>
          {:else}
            <button
              type="button"
              class="bf-mf-danger-solid"
              data-testid="proj-delete-confirm-btn"
              disabled={busy}
              onclick={() => void handleDelete()}
            >
              确认删除
            </button>
            <button
              type="button"
              class="bf-mf-sec"
              disabled={busy}
              onclick={() => (confirmDelete = false)}
            >
              取消
            </button>
          {/if}
        </div>
      {/if}
      <div class="bf-mf-right">
        <button type="button" class="bf-mf-sec" disabled={busy} onclick={closeModal}>取消</button>
        <button type="submit" class="bf-mf-pri" data-testid="proj-submit-btn" disabled={busy}>
          {busy ? '提交中…' : effectiveMode === 'create' ? '创建项目' : '保存更改'}
        </button>
      </div>
    </footer>
  </form>
</ModalShell>
