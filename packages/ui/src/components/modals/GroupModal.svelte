<script lang="ts">
  import { untrack } from 'svelte';
  import '../../styles/modal_form.css';
  import { resolveBotStatusDisplay } from '../../lib/bot_status';
  import { chatStore } from '../../bindings/chat.svelte';
  import { routerStore } from '../../bindings/router.svelte';
  import { workspaceStore } from '../../bindings/workspace.svelte';
  import { BotAvatar } from '../common';
  import { ModalShell } from '../common';

  type GroupModalTab = 'group' | 'chat';

  interface Props {
    open?: boolean;
    projId?: number;
    initialTab?: GroupModalTab;
    onClose?: () => void;
    onSaved?: (id: number) => void;
  }

  let { open, projId, initialTab = 'chat', onClose, onSaved }: Props = $props();

  let tab = $state<GroupModalTab>('chat');
  let groupName = $state('');
  let chatTitle = $state('');
  let selectedBotIds = $state<number[]>([]);
  let busy = $state(false);
  let confirmDissolve = $state(false);
  let errorMsg = $state<string | null>(null);

  const isOpen = $derived(open ?? routerStore.groupModalMode !== null);
  const isEdit = $derived(open === undefined && routerStore.groupModalMode === 'edit');
  const editingConv = $derived(
    isEdit && routerStore.groupModalConvId
      ? chatStore.getConversation(routerStore.groupModalConvId)
      : undefined,
  );
  const resolvedProjId = $derived(projId ?? (routerStore.projId || workspaceStore.projects[0]?.id || 1));
  const projectBots = $derived(workspaceStore.botsByProject(resolvedProjId, false));

  $effect(() => {
    if (!isOpen) return;
    untrack(() => { errorMsg = null; });
    untrack(() => { confirmDissolve = false; });
    if (isEdit && editingConv) {
      untrack(() => { tab = 'chat'; });
      untrack(() => { chatTitle = editingConv.title; });
      untrack(() => { selectedBotIds = [...editingConv.memberBotIds]; });
    } else {
      untrack(() => { tab = initialTab; });
      untrack(() => { groupName = ''; });
      untrack(() => { chatTitle = ''; });
      untrack(() => { selectedBotIds = projectBots.slice(0, 2).map((b) => b.id); });
    }
  });

  function closeModal(): void {
    if (onClose) {
      onClose();
    } else {
      routerStore.groupModalMode = null;
      routerStore.groupModalConvId = null;
    }
  }

  function toggleBot(botId: number): void {
    selectedBotIds = selectedBotIds.includes(botId)
      ? selectedBotIds.filter((id) => id !== botId)
      : [...selectedBotIds, botId];
  }

  async function handleDissolve(): Promise<void> {
    if (!editingConv || busy) return;
    busy = true;
    errorMsg = null;
    try {
      await chatStore.dissolveConversation(editingConv.id);
      closeModal();
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : '解散群聊失败';
    } finally {
      busy = false;
    }
  }

  async function handleSubmit(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    if (busy) return;
    errorMsg = null;

    if (!isEdit && tab === 'group') {
      const trimmed = groupName.trim();
      if (!trimmed) {
        errorMsg = '请输入分组名称';
        return;
      }
      busy = true;
      try {
        const created = await workspaceStore.upsertGroup({ projId: resolvedProjId, name: trimmed });
        onSaved?.(created.id);
        closeModal();
      } catch (err) {
        errorMsg = err instanceof Error ? err.message : '创建分组失败';
      } finally {
        busy = false;
      }
      return;
    }

    const trimmedTitle = chatTitle.trim();
    if (!trimmedTitle) {
      errorMsg = '请输入群聊名称';
      return;
    }
    if (selectedBotIds.length === 0) {
      errorMsg = '请至少选择一个参与群聊的 Bot';
      return;
    }
    busy = true;
    try {
      if (isEdit && editingConv) {
        await chatStore.updateConversation(editingConv.id, {
          title: trimmedTitle,
          memberBotIds: selectedBotIds,
        });
        onSaved?.(editingConv.id);
      } else {
        const created = await chatStore.createConversation({
          projId: resolvedProjId,
          title: trimmedTitle,
          isGroup: true,
          memberBotIds: selectedBotIds,
        });
        routerStore.convId = created.id;
        routerStore.navigate('chat');
        onSaved?.(created.id);
      }
      closeModal();
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : '保存群聊失败';
    } finally {
      busy = false;
    }
  }
</script>

<ModalShell
  open={isOpen}
  title={isEdit ? '编辑群聊' : tab === 'group' ? '创建 Bot 分组' : '新建群聊'}
  overlayId="group-modal"
  onClose={closeModal}
>
  <form class="bf-mf-form" data-testid="group-modal" onsubmit={handleSubmit}>
    <header class="bf-mf-head">
      {#if isEdit}
        <h3>编辑群聊</h3>
      {:else}
        <div class="bf-mf-tabs" role="tablist">
          <button
            type="button"
            role="tab"
            class="bf-mf-tab"
            class:is-active={tab === 'chat'}
            aria-selected={tab === 'chat'}
            data-testid="group-tab-chat"
            onclick={() => {
              tab = 'chat';
              errorMsg = null;
            }}>发起群聊</button
          >
          <button
            type="button"
            role="tab"
            class="bf-mf-tab"
            class:is-active={tab === 'group'}
            aria-selected={tab === 'group'}
            data-testid="group-tab-group"
            onclick={() => {
              tab = 'group';
              errorMsg = null;
            }}>创建 Bot 分组</button
          >
        </div>
      {/if}
      <button type="button" class="bf-mf-x" aria-label="关闭" onclick={closeModal}>×</button>
    </header>

    <div class="bf-mf-body">
      {#if !isEdit && tab === 'group'}
        <label class="bf-mf-field">
          <span>分组名称</span>
          <input
            type="text"
            class="bf-mf-in"
            data-testid="group-name-input"
            placeholder="例如：核心研发 / 视觉审片"
            bind:value={groupName}
          />
        </label>
      {:else}
        <label class="bf-mf-field">
          <span>群聊名称</span>
          <input
            type="text"
            class="bf-mf-in"
            data-testid="group-chat-title-input"
            placeholder="例如：架构评审群"
            bind:value={chatTitle}
          />
        </label>

        <div class="bf-mf-field">
          <span>选择群成员（已选 {selectedBotIds.length} 个）</span>
          {#if projectBots.length === 0}
            <p class="bf-mf-empty">当前项目还没有 Bot，请先创建 Bot。</p>
          {:else}
            <div class="bf-mf-mlist">
              {#each projectBots as bot (bot.id)}
                <label class="bf-mf-mitem">
                  <input
                    type="checkbox"
                    data-testid={`group-member-${bot.id}`}
                    checked={selectedBotIds.includes(bot.id)}
                    onchange={() => toggleBot(bot.id)}
                  />
                  <BotAvatar
                    botId={bot.id}
                    name={bot.name}
                    vendor={bot.vendor}
                    status={resolveBotStatusDisplay(bot).status}
                    showStatus={true}
                    size={22}
                    animated={false}
                  />
                  <span>{bot.name}</span>
                  <span class="bf-mf-sub">{bot.role || bot.vendor}</span>
                </label>
              {/each}
            </div>
          {/if}
        </div>
      {/if}

      {#if errorMsg}
        <p class="bf-mf-err" role="alert" data-testid="group-modal-error">{errorMsg}</p>
      {/if}
    </div>

    <footer class="bf-mf-foot">
      {#if isEdit && editingConv && !editingConv.dissolved}
        <div class="bf-mf-left">
          {#if confirmDissolve}
            <button
              type="button"
              class="bf-mf-danger-solid"
              data-testid="group-confirm-dissolve-btn"
              disabled={busy}
              onclick={() => void handleDissolve()}
            >
              确认解散
            </button>
          {:else}
            <button
              type="button"
              class="bf-mf-danger"
              data-testid="group-dissolve-btn"
              disabled={busy}
              onclick={() => (confirmDissolve = true)}
            >
              解散群聊
            </button>
          {/if}
        </div>
      {/if}
      <div class="bf-mf-right">
        <button type="button" class="bf-mf-sec" disabled={busy} onclick={closeModal}>取消</button>
        <button type="submit" class="bf-mf-pri" data-testid="group-submit-btn" disabled={busy}>
          {busy ? '提交中…' : isEdit ? '保存更改' : tab === 'group' ? '创建分组' : '创建群聊'}
        </button>
      </div>
    </footer>
  </form>
</ModalShell>
