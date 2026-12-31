<script lang="ts">
  import { untrack } from 'svelte';
  import '../../styles/modal_form.css';
  import { hostBridge } from '../../app/host_platform_adapter';
  import { routerStore } from '../../bindings/router.svelte';
  import { workspaceStore, type ProjectItem } from '../../bindings/workspace.svelte';
  import { ModalShell } from '../common';
  import { copyProjectTeam, deepCopyProject } from './project_structure_helpers';

  export type ProjectCopyMode = 'copy_team' | 'deep_copy';

  interface Props {
    open?: boolean;
    mode?: ProjectCopyMode;
    project?: ProjectItem | null;
    onClose?: () => void;
    onCopied?: (newProjId: number) => void;
  }

  let { open, mode, project, onClose, onCopied }: Props = $props();

  const isOpen = $derived(open ?? routerStore.projectCopyModalProjId !== null);
  const effectiveMode = $derived<ProjectCopyMode>(mode ?? routerStore.projectCopyModalMode);
  const targetProject = $derived<ProjectItem | null>(
    project !== undefined
      ? project
      : routerStore.projectCopyModalProjId !== null
        ? (workspaceStore.getProject(routerStore.projectCopyModalProjId) ?? null)
        : null,
  );

  let selectedMode = $state<ProjectCopyMode>('copy_team');
  let name = $state('');
  let workDir = $state('');
  let copyMemory = $state(false);
  let busy = $state(false);
  let errorMsg = $state<string | null>(null);

  function closeModal(): void {
    if (onClose) onClose();
    else {
      routerStore.projectCopyModalProjId = null;
      routerStore.projectCopyModalMode = 'copy_team';
    }
  }

  $effect(() => {
    if (!isOpen || !targetProject) return;
    untrack(() => { selectedMode = effectiveMode; });
    untrack(() => {
      name =
      effectiveMode === 'deep_copy'
        ? `${targetProject.name}（分叉）`
        : `${targetProject.name}（副本）`;
    });
    untrack(() => { workDir = targetProject.workspacePath || ''; });
    untrack(() => { copyMemory = effectiveMode === 'deep_copy'; });
    untrack(() => { busy = false; });
    untrack(() => { errorMsg = null; });
  });

  async function handlePickDir(): Promise<void> {
    try {
      const chosen = await hostBridge.openDirDialog({ title: '选择新项目工作目录' });
      if (chosen) workDir = chosen;
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : '打开目录选择器失败';
    }
  }

  async function handleSubmit(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    if (busy || !targetProject) return;
    const trimmedName = name.trim();
    if (!trimmedName) {
      errorMsg = '请输入新项目名称';
      return;
    }
    busy = true;
    errorMsg = null;
    try {
      const newProjId =
        selectedMode === 'deep_copy'
          ? await deepCopyProject({
              srcProjId: targetProject.id,
              name: trimmedName,
              ...(workDir.trim() ? { workDir: workDir.trim() } : {}),
            })
          : await copyProjectTeam({
              srcProjId: targetProject.id,
              name: trimmedName,
              ...(workDir.trim() ? { workDir: workDir.trim() } : {}),
              copyMemory,
            });
      onCopied?.(newProjId);
      closeModal();
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : '项目复制失败';
    } finally {
      busy = false;
    }
  }

  const title = $derived(
    selectedMode === 'deep_copy' ? '深度复制项目（分叉）' : '复制项目人员结构',
  );
</script>

<ModalShell open={isOpen} {title} overlayId="project-copy-modal" onClose={closeModal}>
  <form class="bf-mf-form" data-testid="project-copy-modal" onsubmit={handleSubmit}>
    <header class="bf-mf-head">
      <h3>{title}</h3>
      <button type="button" class="bf-mf-x" aria-label="关闭" onclick={closeModal}>×</button>
    </header>

    <div class="bf-mf-body">
      {#if targetProject}
        <p class="bf-mf-hint">
          源项目：<strong>{targetProject.name}</strong>
          {#if selectedMode === 'deep_copy'}
            （深度复制将保留团队结构、群组与 Bot 记忆，不迁移旧原生终端会话）
          {:else}
            （保留分组、角色与 Bot 配置，可按需选择是否复制 Bot 私有记忆）
          {/if}
        </p>
      {/if}

      <div class="bf-mf-tabs" role="tablist" aria-label="复制模式">
        <button
          type="button"
          role="tab"
          class="bf-mf-tab"
          class:is-active={selectedMode === 'copy_team'}
          aria-selected={selectedMode === 'copy_team'}
          onclick={() => (selectedMode = 'copy_team')}
        >
          仅复制人员结构
        </button>
        <button
          type="button"
          role="tab"
          class="bf-mf-tab"
          class:is-active={selectedMode === 'deep_copy'}
          aria-selected={selectedMode === 'deep_copy'}
          onclick={() => {
            selectedMode = 'deep_copy';
            copyMemory = true;
          }}
        >
          深度复制（分叉）
        </button>
      </div>

      <label class="bf-mf-field">
        <span>新项目名称</span>
        <input
          type="text"
          class="bf-mf-in"
          data-testid="proj-copy-name-input"
          placeholder="输入新项目名称"
          bind:value={name}
        />
      </label>

      <label class="bf-mf-field">
        <span>工作目录（可选，留空沿用源目录）</span>
        <div class="bf-mf-row">
          <input
            type="text"
            class="bf-mf-in bf-mf-grow"
            data-testid="proj-copy-dir-input"
            placeholder="输入或选择目标工作目录"
            bind:value={workDir}
          />
          <button
            type="button"
            class="bf-mf-sec"
            data-testid="proj-copy-pick-dir-btn"
            onclick={() => void handlePickDir()}
          >
            选择目录
          </button>
        </div>
      </label>

      <label class="bf-mf-check">
        <input
          type="checkbox"
          data-testid="proj-copy-memory-checkbox"
          checked={selectedMode === 'deep_copy' ? true : copyMemory}
          disabled={selectedMode === 'deep_copy' || busy}
          onchange={(ev) => (copyMemory = (ev.currentTarget as HTMLInputElement).checked)}
        />
        <span>
          {selectedMode === 'deep_copy'
            ? '同时复制 Bot 私有记忆（深度复制强制开启）'
            : '同时复制各 Bot 私有记忆'}
        </span>
      </label>

      {#if errorMsg}
        <p class="bf-mf-err" role="alert" data-testid="proj-copy-error">{errorMsg}</p>
      {/if}
    </div>

    <footer class="bf-mf-foot">
      <div class="bf-mf-right">
        <button type="button" class="bf-mf-sec" disabled={busy} onclick={closeModal}>取消</button>
        <button type="submit" class="bf-mf-pri" data-testid="proj-copy-submit-btn" disabled={busy}>
          {busy ? '复制中…' : selectedMode === 'deep_copy' ? '确认深度复制' : '确认复制'}
        </button>
      </div>
    </footer>
  </form>
</ModalShell>

<style>
  .bf-mf-hint {
    margin: 0;
    font-size: 0.78rem;
    color: var(--color-text-secondary);
    line-height: 1.5;
  }
  .bf-mf-check {
    display: flex;
    align-items: center;
    gap: 8px;
    font-size: 0.8rem;
    color: var(--color-text-primary);
    cursor: pointer;
  }
</style>
