<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import type { BotFilterOption } from './file-explorer-model';

  interface Props {
    options: readonly BotFilterOption[];
    value: string;
    onChange: (next: string) => void;
  }

  let { options, value, onChange }: Props = $props();
</script>

{#if options.length > 1}
  <div
    class="bf-fe-botbar"
    role="tablist"
    aria-label={t('按归属 Bot 筛选')}
    data-testid="files-bot-filter"
  >
    <span class="bf-fe-botbar-lbl">
      <UiIcon name="bot" size={12} />
      <span>{t('归属')}</span>
    </span>
    {#each options as opt (opt.id)}
      <button
        type="button"
        role="tab"
        class="bf-fe-bot-pill"
        class:is-active={value === opt.id}
        aria-selected={value === opt.id}
        data-testid="files-bot-filter-{opt.id}"
        onclick={() => onChange(opt.id)}
      >
        <span class="bf-fe-bot-pill-name">{t(opt.label)}</span>
        <span class="bf-fe-bot-pill-cnt">{opt.count}</span>
      </button>
    {/each}
  </div>
{/if}
