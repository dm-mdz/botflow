<script lang="ts">
  import { untrack } from 'svelte';
  import { botStatusLabel, resolveBotStatusDisplay } from '../../lib/bot-status';
  import { t } from '../../lib/i18n/index.svelte';
  import type { ConversationItem } from '../../stores/chat.svelte';
  import { draftsStore } from '../../stores/drafts.svelte';
  import { overlayGate } from '../../stores/overlay_gate.svelte';
  import { routerStore } from '../../stores/router.svelte';
  import { workspaceStore, type BotItem } from '../../stores/workspace.svelte';
  import BotAvatar from '../common/BotAvatar.svelte';

  interface Props {
    open: boolean;
    conv: ConversationItem;
    onClose: () => void;
    onMentionBot?: (bot: BotItem) => void;
    onDirectChat?: (bot: BotItem) => void;
  }

  const OVERLAY_ID = 'group-members-popover';

  let { open, conv, onClose, onMentionBot, onDirectChat }: Props = $props();

  const members = $derived.by<BotItem[]>(() => {
    const out: BotItem[] = [];
    for (const id of conv.memberBotIds) {
      const bot = workspaceStore.getBot(id);
      if (bot) out.push(bot);
    }
    return out;
  });

  function resolveGroupName(bot: BotItem): string {
    if (!bot.groupId) return '默认';
    return workspaceStore.groups.find((g) => g.id === bot.groupId)?.name ?? '默认';
  }

  function handleMention(bot: BotItem): void {
    if (onMentionBot) {
      onMentionBot(bot);
    } else {
      const cur = draftsStore.get(conv.id).text;
      const prefix = cur.length > 0 && !/\s$/.test(cur) ? ' ' : '';
      draftsStore.setText(conv.id, `${cur}${prefix}@${bot.name} `);
    }
    onClose();
  }

  function handleDirect(bot: BotItem): void {
    onDirectChat?.(bot);
    onClose();
  }

  function handleManageGroup(): void {
    onClose();
    routerStore.openGroupModal('edit', conv.id);
  }

  $effect(() => {
    if (!open) return;
    const release = untrack(() => overlayGate.acquire(OVERLAY_ID));
    return () => {
      untrack(() => release());
    };
  });
</script>

{#if open}
  <div class="bf-gmp-pop" role="dialog" aria-label="群成员列表" data-testid="group-members-popover">
    <header class="bf-gmp-head">
      <span class="bf-gmp-title">{conv.title} · 成员 ({members.length})</span>
      <div class="bf-gmp-head-acts">
        {#if !conv.dissolved}
          <button
            type="button"
            class="bf-gmp-btn"
            data-testid="group-manage-btn"
            onclick={handleManageGroup}
          >
            {t('管理')}
          </button>
        {/if}
        <button type="button" class="bf-gmp-x" aria-label="关闭成员列表" onclick={onClose}>×</button>
      </div>
    </header>

    {#if members.length === 0}
      <p class="bf-gmp-empty" data-testid="group-members-empty">该群聊暂无成员 Bot。</p>
    {:else}
      <ul class="bf-gmp-list">
        {#each members as bot (bot.id)}
          {@const disp = resolveBotStatusDisplay(bot)}
          <li class="bf-gmp-row" data-testid="group-member-row-{bot.id}">
            <BotAvatar
              botId={bot.id}
              name={bot.name}
              vendor={bot.vendor}
              size={26}
              status={disp.status}
              showStatus={true}
            />
            <div class="bf-gmp-meta">
              <span class="bf-gmp-name">{bot.name}</span>
              <span class="bf-gmp-sub">
                {resolveGroupName(bot)} ·
                <span class="bf-gmp-st" class:is-busy={disp.status === 'busy' || disp.status === 'thinking'}>
                  {t(botStatusLabel(disp.status))}
                </span>
              </span>
            </div>
            <div class="bf-gmp-acts">
              <button
                type="button"
                class="bf-gmp-btn"
                data-testid="group-member-mention-{bot.id}"
                onclick={() => handleMention(bot)}
              >
                @
              </button>
              <button
                type="button"
                class="bf-gmp-btn"
                data-testid="group-member-dm-{bot.id}"
                onclick={() => handleDirect(bot)}
              >
                私聊
              </button>
            </div>
          </li>
        {/each}
      </ul>
    {/if}
  </div>
{/if}

<style>
  .bf-gmp-pop {
    position: absolute;
    top: calc(100% + 6px);
    left: 0;
    width: 300px;
    max-height: 340px;
    overflow-y: auto;
    z-index: var(--z-popover);
    padding: var(--space-2);
    border-radius: var(--radius-lg);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-strong);
    box-shadow: var(--shadow-float);
    display: flex;
    flex-direction: column;
    gap: 6px;
  }
  .bf-gmp-head {
    display: flex;
    align-items: center;
    justify-content: space-between;
    padding: 2px 6px 4px;
    border-bottom: 1px solid var(--color-border-subtle);
  }
  .bf-gmp-head-acts {
    display: inline-flex;
    align-items: center;
    gap: 6px;
  }
  .bf-gmp-title {
    font-size: 0.78rem;
    font-weight: 600;
    color: var(--color-text-primary);
  }
  .bf-gmp-x {
    border: none;
    background: transparent;
    color: var(--color-text-muted);
    cursor: pointer;
    font-size: 0.9rem;
  }
  .bf-gmp-empty {
    margin: 0;
    padding: var(--space-3);
    font-size: 0.78rem;
    color: var(--color-text-muted);
    text-align: center;
  }
  .bf-gmp-list {
    list-style: none;
    margin: 0;
    padding: 0;
    display: flex;
    flex-direction: column;
    gap: 4px;
  }
  .bf-gmp-row {
    display: flex;
    align-items: center;
    gap: 8px;
    padding: 6px;
    border-radius: var(--radius-sm);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-subtle);
  }
  .bf-gmp-meta {
    display: flex;
    flex-direction: column;
    flex: 1;
    min-width: 0;
  }
  .bf-gmp-name {
    font-size: 0.8rem;
    font-weight: 600;
    color: var(--color-text-primary);
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
  .bf-gmp-sub {
    font-size: 0.7rem;
    color: var(--color-text-muted);
  }
  .bf-gmp-st.is-busy {
    color: var(--color-accent);
    font-weight: 600;
  }
  .bf-gmp-acts {
    display: inline-flex;
    gap: 4px;
    flex-shrink: 0;
  }
  .bf-gmp-btn {
    padding: 2px 7px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-elevated);
    color: var(--color-text-secondary);
    font-size: 0.72rem;
    cursor: pointer;
  }
  .bf-gmp-btn:hover {
    border-color: var(--color-accent);
    color: var(--color-accent);
  }
</style>
