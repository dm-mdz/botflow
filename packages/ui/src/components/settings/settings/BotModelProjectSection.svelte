<script lang="ts">
  import type { Snippet } from 'svelte';
  import type { VendorId } from '@botflow/core/protocol';
  import { t } from '../../../lib/i18n/index.svelte';
  import type { AggregatedBaseModel } from '../../../lib/model_tiers';
  import type { ClusterNode } from '../../../bindings/cluster.svelte';
  import type { BotItem } from '../../../bindings/workspace.svelte';
  import type { CodexServiceTier, ComposerVendorCapability } from '../../chat';
  import { UiIcon } from '../../common';
  import * as beh from './bot_exec_helpers';
  import BotModelRow from './BotModelRow.svelte';

  interface Props {
    bucket: beh.ProjectBotBucket;
    harnessNodes: readonly ClusterNode[];
    switchingBotIds: Record<number, boolean>;
    projSelector?: Snippet;
    toolbarActions?: Snippet;
    batchDrawer?: Snippet;
    getVendorMeta: (vendorId: string, execDeviceId?: string) => ComposerVendorCapability | undefined;
    baseModelsFor: (vendorId: VendorId, currentModel: string, meta?: ComposerVendorCapability) => AggregatedBaseModel[];
    vendorOptionsFor: (currentVendorId: VendorId | '') => ComposerVendorCapability[];
    devLabel: (id: string, node?: ClusterNode) => string;
    onUpdateBot: (
      bot: BotItem,
      patch: Partial<{ vendor: VendorId; model: string; tier: string; serviceTier: CodexServiceTier }>,
      revertEl?: HTMLSelectElement,
      prevVal?: string,
    ) => void;
    onUpdatePerm: (bot: BotItem, nextPerm: string) => void;
    onUpdateExecDevice: (bot: BotItem, targetDeviceId: string, revertEl?: HTMLSelectElement, prevVal?: string) => void;
  }

  let {
    bucket,
    harnessNodes,
    switchingBotIds,
    projSelector,
    toolbarActions,
    batchDrawer,
    getVendorMeta,
    baseModelsFor,
    vendorOptionsFor,
    devLabel,
    onUpdateBot,
    onUpdatePerm,
    onUpdateExecDevice,
  }: Props = $props();

  let expanded = $state(true);

  function handleHeaderClick(ev: MouseEvent): void {
    const target = ev.target as HTMLElement | null;
    if (target?.closest('button, select, input, a, label, [role="menu"]')) return;
    expanded = !expanded;
  }
</script>

<section
  class="bf-bm-proj"
  class:is-open={expanded}
  data-open={expanded ? 'true' : 'false'}
  data-testid="bot-model-proj-section-{bucket.projId}"
>
  <div class="bf-bm-proj-head" role="presentation" data-testid="bot-model-proj-header" onclick={handleHeaderClick}>
    <div class="bf-bm-proj-title">
      <button
        type="button"
        class="bf-bm-toggle-btn"
        aria-expanded={expanded}
        aria-label={expanded ? t('收起') : t('展开')}
        data-testid="bot-model-proj-toggle"
        onclick={(ev) => {
          ev.stopPropagation();
          expanded = !expanded;
        }}
      >
        <span class="bf-bm-caret"><UiIcon name="chevron-down" size={14} /></span>
      </button>
      {#if projSelector}
        <div class="bf-bm-proj-sel-wrap">
          {@render projSelector()}
        </div>
      {:else}
        <span class="bf-st-card-title">{bucket.projName}</span>
      {/if}
      <span class="bf-st-sub bf-bm-proj-count">{t('{count} 个 Bot', { count: bucket.bots.length })}</span>
    </div>
    {#if toolbarActions}
      <div class="bf-bm-proj-actions">
        {@render toolbarActions()}
      </div>
    {/if}
  </div>

  {#if batchDrawer}
    <div class="bf-bm-proj-batch">
      {@render batchDrawer()}
    </div>
  {/if}

  {#if expanded}
    <div class="bf-bm-proj-body" data-testid="bot-model-proj-body-{bucket.projId}">
      {#if bucket.bots.length === 0}
        <div class="bf-st-empty bf-bm-proj-empty">
          {t('当前工作区暂无 Bot，请在项目内新建 Bot 后配置模型与权限。')}
        </div>
      {:else}
        <div class="bf-bm-grid bf-bm-head" role="row">
          <div>{t('Bot')}</div>
          <div>{t('平台与模型')}</div>
          <div>{t('思考深度')}</div>
          <div>{t('执行权限')}</div>
          <div>{t('工作设备')}</div>
        </div>
        <ul class="bf-bm-list">
          {#each bucket.bots as bot (bot.id)}
            {@const cur = beh.resolveBotModel(bot)}
            {@const meta = getVendorMeta(cur.vendor)}
            <BotModelRow
              {bot}
              {meta}
              baseModels={baseModelsFor(cur.vendor, cur.model, meta)}
              vendorOptions={vendorOptionsFor(cur.vendor)}
              {harnessNodes}
              switching={Boolean(switchingBotIds[bot.id])}
              {devLabel}
              {onUpdateBot}
              {onUpdatePerm}
              {onUpdateExecDevice}
            />
          {/each}
        </ul>
      {/if}
    </div>
  {/if}
</section>
