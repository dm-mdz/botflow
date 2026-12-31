<script lang="ts">
  import { untrack } from 'svelte';
  import '../../styles/modal_form.css';
  import { resolveBotStatusDisplay } from '../../lib/bot_status';
  import { copyTextToClipboard } from '../../lib/clipboard';
  import { chatStore, type ConversationItem } from '../../bindings/chat.svelte';
  import { routerStore } from '../../bindings/router.svelte';
  import { tasksStore } from '../../bindings/tasks.svelte';
  import { workspaceStore, type BotItem, type ProjectItem } from '../../bindings/workspace.svelte';
  import { BotAvatar } from '../common';
  import { ModalShell } from '../common';
  import {
    createProjectFromStructure,
    exportProjectStructure,
    parseProjectStructureJson,
  } from './project_structure_helpers';

  export type ProjectStructureMode = 'share' | 'import' | 'pause' | 'group_info';

  interface Props {
    open?: boolean;
    mode?: ProjectStructureMode;
    project?: ProjectItem | null;
    bot?: BotItem | null;
    conv?: ConversationItem | null;
    onClose?: () => void;
    onImported?: (projId: number) => void;
    onPaused?: (botId: number) => void;
    onGroupUpdated?: (convId: number) => void;
    onGroupDissolved?: (convId: number) => void;
  }

  let {
    open,
    mode,
    project,
    bot = null,
    conv = null,
    onClose,
    onImported,
    onPaused,
    onGroupUpdated,
    onGroupDissolved,
  }: Props = $props();

  const isOpen = $derived(open ?? routerStore.projectStructureModalProjId !== null);
  const effectiveMode = $derived<ProjectStructureMode>(
    mode ?? routerStore.projectStructureModalMode,
  );
  const targetProject = $derived<ProjectItem | null>(
    project !== undefined
      ? project
      : routerStore.projectStructureModalProjId !== null
        ? (workspaceStore.getProject(routerStore.projectStructureModalProjId) ?? null)
        : null,
  );

  let activeMode = $state<ProjectStructureMode>('share');
  let importJson = $state('');
  let importProjName = $state('');
  let pauseReason = $state('');
  let stopActiveTurn = $state(true);
  let groupTitle = $state('');
  let groupMembers = $state<number[]>([]);
  let confirmDissolve = $state(false);
  let statusMsg = $state<string | null>(null);
  let errorMsg = $state<string | null>(null);
  let busy = $state(false);

  function closeModal(): void {
    if (onClose) onClose();
    else {
      routerStore.projectStructureModalProjId = null;
      routerStore.projectStructureModalMode = 'share';
    }
  }

  const shareJson = $derived(
    activeMode === 'share' && targetProject
      ? JSON.stringify(exportProjectStructure(targetProject), null, 2)
      : '',
  );
  const groupProjectBots = $derived(conv ? workspaceStore.botsByProject(conv.projId) : []);
  const modalTitle = $derived(
    activeMode === 'share'
      ? '分享人员结构'
      : activeMode === 'import'
        ? '导入人员结构'
        : activeMode === 'pause'
          ? '暂停 Bot'
          : '群聊信息与成员',
  );

  $effect(() => {
    if (!isOpen) return;
    untrack(() => { activeMode = effectiveMode; });
    untrack(() => { importJson = ''; });
    untrack(() => { importProjName = ''; });
    untrack(() => { pauseReason = ''; });
    untrack(() => { stopActiveTurn = true; });
    untrack(() => { groupTitle = conv?.title ?? ''; });
    untrack(() => { groupMembers = conv ? [...conv.memberBotIds] : []; });
    untrack(() => { confirmDissolve = false; });
    untrack(() => { statusMsg = null; });
    untrack(() => { errorMsg = null; });
  });

  async function handlePickImportFile(ev: Event): Promise<void> {
    const file = (ev.currentTarget as HTMLInputElement).files?.[0];
    if (!file) return;
    try {
      importJson = await file.text();
      const parsed = parseProjectStructureJson(importJson);
      if (!importProjName.trim()) importProjName = parsed.projectName;
      errorMsg = null;
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : '读取 JSON 文件失败';
    }
  }

  async function handleSubmit(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    if (busy) return;
    errorMsg = null;
    if (activeMode === 'share') {
      const ok = await copyTextToClipboard(shareJson);
      statusMsg = ok ? '已复制人员结构 JSON 到剪贴板' : '请手动全选复制 JSON';
      return;
    }
    busy = true;
    try {
      if (activeMode === 'import') {
        const parsed = parseProjectStructureJson(importJson);
        onImported?.(await createProjectFromStructure(parsed, importProjName));
        closeModal();
      } else if (activeMode === 'pause' && bot) {
        await tasksStore.pauseScope('bot', bot.id);
        onPaused?.(bot.id);
        closeModal();
      } else if (activeMode === 'group_info' && conv) {
        const trimmed = groupTitle.trim();
        if (!trimmed) {
          errorMsg = '请输入群聊名称';
          return;
        }
        await chatStore.updateConversation(conv.id, {
          title: trimmed,
          memberBotIds: groupMembers,
        });
        onGroupUpdated?.(conv.id);
        closeModal();
      }
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : '操作失败';
    } finally {
      busy = false;
    }
  }

  async function handleDissolve(): Promise<void> {
    if (!conv || busy) return;
    busy = true;
    try {
      await chatStore.dissolveConversation(conv.id);
      onGroupDissolved?.(conv.id);
      closeModal();
    } finally {
      busy = false;
    }
  }

  function toggleMember(botId: number): void {
    groupMembers = groupMembers.includes(botId)
      ? groupMembers.filter((id) => id !== botId)
      : [...groupMembers, botId];
  }
</script>

<ModalShell open={isOpen} title={modalTitle} overlayId="project-structure-modal" onClose={closeModal}>
  <form class="bf-mf-form" data-testid="project-structure-modal" onsubmit={handleSubmit}>
    <header class="bf-mf-head">
      {#if activeMode === 'share' || activeMode === 'import'}
        <div class="bf-mf-tabs" role="tablist">
          <button
            type="button"
            role="tab"
            class="bf-mf-tab"
            class:is-active={activeMode === 'share'}
            aria-selected={activeMode === 'share'}
            onclick={() => (activeMode = 'share')}
          >
            分享人员结构
          </button>
          <button
            type="button"
            role="tab"
            class="bf-mf-tab"
            class:is-active={activeMode === 'import'}
            aria-selected={activeMode === 'import'}
            onclick={() => (activeMode = 'import')}
          >
            导入人员结构
          </button>
        </div>
      {:else}
        <h3>{modalTitle}</h3>
      {/if}
      <button type="button" class="bf-mf-x" aria-label="关闭" onclick={closeModal}>×</button>
    </header>
    <div class="bf-mf-body">
      {#if activeMode === 'share'}
        <p class="bf-mf-empty">仅包含 Bot、管理 Bot、分组与 3D 形象，不含密钥与聊天历史。</p>
        <textarea class="bf-mf-in bf-mf-ta" rows="9" readonly value={shareJson}></textarea>
        {#if statusMsg}<p class="bf-mf-empty" role="status">{statusMsg}</p>{/if}
      {:else if activeMode === 'import'}
        <label class="bf-mf-field">
          <span>新项目名称</span>
          <input
            type="text"
            class="bf-mf-in"
            placeholder="留空则使用 JSON 内项目名"
            bind:value={importProjName}
          />
        </label>
        <label class="bf-mf-field">
          <span>选择 JSON 文件（可选）</span>
          <input type="file" accept=".json,application/json" onchange={handlePickImportFile} />
        </label>
        <label class="bf-mf-field">
          <span>或粘贴人员结构 JSON</span>
          <textarea
            class="bf-mf-in bf-mf-ta"
            rows="6"
            placeholder="粘贴导出的 JSON..."
            bind:value={importJson}
          ></textarea>
        </label>
      {:else if activeMode === 'pause' && bot}
        <div class="bf-mf-row">
          <BotAvatar
            botId={bot.id}
            name={bot.name}
            vendor={bot.vendor}
            status={resolveBotStatusDisplay(bot).status}
            showStatus={true}
            size={36}
          />
          <div>
            <strong>{bot.name}</strong>
            <div class="bf-mf-empty">暂停后该 Bot 不会自动接单或继续派发。</div>
          </div>
        </div>
        <label class="bf-mf-field">
          <span>暂停原因（可选）</span>
          <textarea
            class="bf-mf-in bf-mf-ta"
            rows="3"
            placeholder="例如：等待上游审核…"
            bind:value={pauseReason}
          ></textarea>
        </label>
        <label class="bf-mf-chk">
          <input type="checkbox" bind:checked={stopActiveTurn} />
          <span>同时停掉正在跑的这一轮</span>
        </label>
      {:else if activeMode === 'group_info' && conv}
        <label class="bf-mf-field">
          <span>群聊名称</span>
          <input type="text" class="bf-mf-in" bind:value={groupTitle} />
        </label>
        <div class="bf-mf-field">
          <span>群成员（已选 {groupMembers.length} 个）</span>
          <div class="bf-mf-mlist">
            {#each groupProjectBots as b (b.id)}
              <label class="bf-mf-mitem">
                <input
                  type="checkbox"
                  checked={groupMembers.includes(b.id)}
                  onchange={() => toggleMember(b.id)}
                />
                <BotAvatar
                  botId={b.id}
                  name={b.name}
                  vendor={b.vendor}
                  status={resolveBotStatusDisplay(b).status}
                  showStatus={true}
                  size={20}
                />
                <span>{b.name}</span>
              </label>
            {/each}
          </div>
        </div>
      {/if}
      {#if errorMsg}<p class="bf-mf-err" role="alert">{errorMsg}</p>{/if}
    </div>
    <footer class="bf-mf-foot">
      {#if activeMode === 'group_info' && conv}
        <div class="bf-mf-left">
          {#if !confirmDissolve}
            <button type="button" class="bf-mf-danger" onclick={() => (confirmDissolve = true)}>
              解散群聊
            </button>
          {:else}
            <button
              type="button"
              class="bf-mf-danger-solid"
              disabled={busy}
              onclick={() => void handleDissolve()}
            >
              确认解散
            </button>
          {/if}
        </div>
      {/if}
      <div class="bf-mf-right">
        <button type="button" class="bf-mf-sec" onclick={closeModal}>关闭</button>
        <button type="submit" class="bf-mf-pri" disabled={busy}>
          {activeMode === 'share'
            ? '复制 JSON'
            : activeMode === 'import'
              ? '导入并创建项目'
              : activeMode === 'pause'
                ? '确认暂停'
                : '保存群聊'}
        </button>
      </div>
    </footer>
  </form>
</ModalShell>
