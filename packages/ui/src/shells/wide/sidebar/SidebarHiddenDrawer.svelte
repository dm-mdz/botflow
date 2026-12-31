<script lang="ts">
  import { t } from '../../../lib/i18n/index.svelte';
  import { resolveBotStatusDisplay } from '../../../lib/bot_status';
  import { workspaceStore, type BotItem } from '../../../bindings/workspace.svelte';
  import { BotAvatar } from '../../../components/common';

  interface Props {
    hiddenBots: readonly BotItem[];
  }

  let { hiddenBots }: Props = $props();
  let expanded = $state(false);
  const manualHiddenBots = $derived(hiddenBots.filter((b) => !b.ephemeral));

  function unhide(bot: BotItem): void {
    void workspaceStore.updateBot(bot.id, { hidden: false }).catch(() => undefined);
  }
</script>

{#if manualHiddenBots.length > 0}
  <div class="bf-hidden-drawer" data-testid="sidebar-hidden-drawer">
    <button type="button" class="bf-hidden-toggle" onclick={() => (expanded = !expanded)}>
      <span>{t('已隐藏 {count} 个 Bot', { count: manualHiddenBots.length })}</span>
      <span>{expanded ? '▾' : '▸'}</span>
    </button>
    {#if expanded}
      {#each manualHiddenBots as hb (hb.id)}
        <div class="bf-hidden-row">
          <BotAvatar
            botId={hb.id}
            name={hb.name}
            vendor={hb.vendor}
            status={resolveBotStatusDisplay(hb).status}
            showStatus={true}
            size={20}
          />
          <span class="bf-bot-name">{hb.name}</span>
          <button type="button" class="bf-unhide-btn" onclick={() => unhide(hb)}>{t('恢复')}</button>
        </div>
      {/each}
    {/if}
  </div>
{/if}
