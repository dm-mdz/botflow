<script lang="ts">
  import { isBotBusy, resolveBotStatusDisplay } from '../../lib/bot_status';
  import { todosStore } from '../../bindings/todos.svelte';
  import { workspaceStore, type BotItem } from '../../bindings/workspace.svelte';
  import BotAvatar from './BotAvatar.svelte';

  interface Props {
    enabled?: boolean;
    projId?: number | null;
    onOpenChat?: (projId: number, bot: BotItem) => void;
    onClose?: () => void;
  }

  let { enabled = true, projId = null, onOpenChat, onClose }: Props = $props();

  const targetProject = $derived.by(() => {
    if (projId) return workspaceStore.getProject(projId) ?? null;
    return workspaceStore.projects.find((p) => !p.archived) ?? workspaceStore.projects[0] ?? null;
  });

  const managerBot = $derived.by<BotItem | null>(() => {
    const proj = targetProject;
    if (!proj) return workspaceStore.bots[0] ?? null;
    if (proj.managerBotId) {
      const explicit = workspaceStore.getBot(proj.managerBotId);
      if (explicit) return explicit;
    }
    const projBots = workspaceStore.botsByProject(proj.id);
    return projBots.find((b) => b.isManager || b.pinned) ?? projBots[0] ?? workspaceStore.bots[0] ?? null;
  });

  const busyCount = $derived(workspaceStore.bots.filter((b) => isBotBusy(b)).length);
  const pendingCount = $derived(todosStore.items.length);

  const bubbleText = $derived.by(() => {
    if (pendingCount > 0) return `有 ${pendingCount} 项待你确认`;
    if (busyCount > 0) return `${busyCount} 位伙伴正在推进任务`;
    return '随时找我聊聊项目进展';
  });

  function handleOpen(): void {
    if (managerBot) {
      onOpenChat?.(managerBot.projId, managerBot);
    }
  }
</script>

{#if enabled}
  <aside class="bf-comp" aria-label="虚拟伙伴浮窗" data-testid="virtual-companion">
    <button
      type="button"
      class="bf-comp-close"
      title="隐藏虚拟伙伴"
      aria-label="隐藏虚拟伙伴"
      data-testid="virtual-companion-close"
      onclick={() => onClose?.()}
    >
      ×
    </button>

    <button
      type="button"
      class="bf-comp-card"
      data-testid="virtual-companion-open"
      onclick={handleOpen}
    >
      <span class="bf-bubble">{bubbleText}</span>
      <span class="bf-orb">
        <BotAvatar
          botId={managerBot?.id}
          name={managerBot?.name ?? '产品总监'}
          vendor={managerBot?.vendor ?? 'agy'}
          status={managerBot ? resolveBotStatusDisplay(managerBot).status : null}
          showStatus={Boolean(managerBot)}
          size={42}
          interactive={true}
          pokePlacement="top"
        />
      </span>
    </button>
  </aside>
{/if}

<style>
  .bf-comp {
    position: fixed;
    right: 20px;
    bottom: 20px;
    z-index: var(--z-drawer);
    display: flex;
    flex-direction: column;
    align-items: flex-end;
    pointer-events: none;
  }
  .bf-comp-close {
    pointer-events: auto;
    width: 20px;
    height: 20px;
    margin-bottom: -8px;
    margin-right: 2px;
    z-index: 2;
    border-radius: var(--radius-pill);
    border: 1px solid var(--color-border-strong);
    background: var(--color-surface-card);
    color: var(--color-text-muted);
    font-size: 0.78rem;
    line-height: 1;
    cursor: pointer;
    display: inline-flex;
    align-items: center;
    justify-content: center;
  }
  .bf-comp-close:hover {
    color: var(--color-text-primary);
    background: var(--color-surface-hover);
  }
  .bf-comp-card {
    pointer-events: auto;
    border: none;
    background: transparent;
    padding: 0;
    display: flex;
    align-items: center;
    gap: var(--space-2);
    cursor: pointer;
  }
  .bf-bubble {
    padding: 7px 12px;
    border-radius: var(--radius-lg);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-strong);
    box-shadow: var(--shadow-float);
    color: var(--color-text-primary);
    font-size: 0.76rem;
    font-weight: 500;
    white-space: nowrap;
  }
  .bf-orb {
    width: 56px;
    height: 56px;
    border-radius: var(--radius-pill);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-strong);
    box-shadow: var(--shadow-float);
    display: inline-flex;
    align-items: center;
    justify-content: center;
    transition: transform 0.16s ease;
  }
  .bf-comp-card:hover .bf-orb {
    transform: translateY(-2px);
    border-color: var(--color-accent);
  }
</style>
