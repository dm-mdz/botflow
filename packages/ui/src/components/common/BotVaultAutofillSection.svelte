<script lang="ts">
  import './bot_vault_autofill_section.css';
  import { untrack } from 'svelte';
  import { deriveVaultAutofillSummary } from '@botflow/core/viewmodels';
  import { isEn } from '../../lib/i18n/index.svelte';
  import type { BotItem } from '../../bindings/workspace.svelte';
  import UiIcon from './UiIcon.svelte';
  import type { VaultAutofillField } from './vault_autofill';

  interface Props {
    bots: readonly BotItem[];
    busyBotId?: number | null;
    defaultExpanded?: boolean;
    variant?: 'settings' | 'delegate' | 'phone';
    sectionTestId?: string;
    toggleTestId?: string;
    countTestId?: string;
    rowTestIdPrefix?: string;
    onToggle: (bot: BotItem, field: VaultAutofillField, checked: boolean) => void | Promise<void>;
  }

  let {
    bots,
    busyBotId = null,
    defaultExpanded = false,
    variant = 'settings',
    sectionTestId = 'vault-bot-fill-section',
    toggleTestId = 'vault-bot-auth-toggle',
    countTestId = 'vault-bot-auth-count',
    rowTestIdPrefix = 'vault-bot-fill',
    onToggle,
  }: Props = $props();

  let expanded = $state(untrack(() => Boolean(defaultExpanded)));

  const summary = $derived(deriveVaultAutofillSummary(bots));
</script>

<div
  class="bf-bvas"
  class:is-settings={variant === 'settings'}
  class:is-delegate={variant === 'delegate'}
  class:is-phone={variant === 'phone'}
  data-testid={sectionTestId}
>
  <button
    type="button"
    class="bf-bvas-toggle"
    aria-expanded={expanded}
    data-testid={toggleTestId}
    onclick={() => {
      expanded = !expanded;
    }}
  >
    <div class="bf-bvas-meta">
      <span class="bf-bvas-title">
        <UiIcon name="shield" size={14} />
        <span>{isEn() ? 'Bot Plaintext-Free Vault Autofill' : 'Bot 无明文代填授权'}</span>
      </span>
      <span class="bf-bvas-sub">
        {isEn()
          ? 'Core injects credentials directly into terminal/browser inputs; AI can never read plaintext passwords.'
          : '由核心直接注入目标终端/输入框，AI 永远无法读取密码明文'}
      </span>
    </div>
    <div class="bf-bvas-right">
      <span class="bf-bvas-pill" data-testid={countTestId}>
        {isEn() ? summary.badgeTextEn : summary.badgeTextZh}
      </span>
      <span class="bf-bvas-chev" class:is-open={expanded} aria-hidden="true">
        <UiIcon name="chevron-down" size={14} />
      </span>
    </div>
  </button>

  {#if expanded}
    {#if summary.activeBots.length === 0}
      <p class="bf-bvas-empty">{isEn() ? 'No active bots' : '暂无活跃 Bot'}</p>
    {:else}
      <ul class="bf-bvas-list">
        {#each summary.activeBots as bot (bot.id)}
          <li class="bf-bvas-row" data-testid="{rowTestIdPrefix}-row-{bot.id}">
            <span class="bf-bvas-bot">
              <UiIcon name="key" size={13} />
              <span>{bot.name}</span>
            </span>
            <div class="bf-bvas-checks">
              <label class="bf-bvas-chk">
                <input
                  type="checkbox"
                  checked={Boolean(bot.vaultFillTerm)}
                  disabled={busyBotId === bot.id}
                  data-testid="{rowTestIdPrefix}-term-{bot.id}"
                  onchange={(ev) =>
                    void onToggle(
                      bot,
                      'vaultFillTerm',
                      (ev.currentTarget as HTMLInputElement).checked,
                    )}
                />
                <span>{isEn() ? 'Terminal autofill' : '终端代填'}</span>
              </label>
              <label class="bf-bvas-chk">
                <input
                  type="checkbox"
                  checked={Boolean(bot.vaultFillBrowser)}
                  disabled={busyBotId === bot.id}
                  data-testid="{rowTestIdPrefix}-browser-{bot.id}"
                  onchange={(ev) =>
                    void onToggle(
                      bot,
                      'vaultFillBrowser',
                      (ev.currentTarget as HTMLInputElement).checked,
                    )}
                />
                <span>{isEn() ? 'Browser autofill' : '浏览器代填'}</span>
              </label>
            </div>
          </li>
        {/each}
      </ul>
    {/if}
  {/if}
</div>
