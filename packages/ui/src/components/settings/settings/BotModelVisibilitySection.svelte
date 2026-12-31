<script lang="ts">
  import type { VendorId } from '@botflow/core/protocol';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import type { AggregatedBaseModel } from '../../../lib/model_tiers';
  import { getVendorShortName } from '../../../lib/vendor_connection';
  import { catalogStore } from '../../../bindings/catalog.svelte';
  import type { ComposerVendorCapability } from '../../chat';
  import { BrandLogo, UiIcon } from '../../common';

  interface Props {
    activeVendors: readonly ComposerVendorCapability[];
    resolvedVisVendor: VendorId;
    visBaseModels: readonly AggregatedBaseModel[];
    visVisibleCount: number;
    modelsRefreshing: boolean;
    onSelectVendor: (vendor: VendorId) => void;
    onShowAllModels: (vendor: VendorId) => void;
    onToggleModelVis: (vendor: VendorId, baseId: string, nextVisible: boolean) => void;
  }

  let {
    activeVendors,
    resolvedVisVendor,
    visBaseModels,
    visVisibleCount,
    modelsRefreshing,
    onSelectVendor,
    onShowAllModels,
    onToggleModelVis,
  }: Props = $props();
</script>

<details class="bf-st-card bf-st-fold bf-bm-vis-card" data-testid="model-visibility-section">
  <summary class="bf-st-fold-sum" data-testid="model-visibility-summary">
    <div class="bf-st-meta">
      <span class="bf-st-card-title">{t('聊天选择器可见模型')}</span>
      <span class="bf-st-sub">{t('勾选后在聊天模型选择器中显示')}</span>
    </div>
    <span class="bf-st-fold-right">
      {#if visBaseModels.length > 0}
        <span class="bf-st-mono" data-testid="model-visibility-count">
          {t('已显示 {shown}/{total}', { shown: visVisibleCount, total: visBaseModels.length })}
        </span>
      {/if}
      <span class="bf-st-fold-caret" aria-hidden="true"></span>
    </span>
  </summary>

  <div class="bf-st-fold-body">
    <div class="bf-st-row">
      <div class="bf-bm-vis-vendors" role="tablist" aria-label={t('选择模型厂商')}>
        {#each activeVendors as v (v.id)}
          <button
            type="button"
            role="tab"
            class="bf-bm-vis-vbtn"
            class:is-active={resolvedVisVendor === v.id}
            aria-selected={resolvedVisVendor === v.id}
            data-testid="model-vis-vendor-{v.id}"
            onclick={() => onSelectVendor(v.id)}
          >
            <BrandLogo brand={v.id} size={13} />
            <span>{getVendorShortName(v.id)}</span>
          </button>
        {/each}
      </div>
      <div class="bf-bm-vis-actions">
        <button
          type="button"
          class="bf-st-sec bf-bm-vis-reset"
          data-testid="settings-refresh-models-btn"
          disabled={modelsRefreshing}
          onclick={() => void catalogStore.forceRefreshModels({ vendor: resolvedVisVendor })}
        >
          <UiIcon name="refresh" size={12} />
          <span>{modelsRefreshing ? (isEn() ? 'Refreshing…' : '刷新中…') : (isEn() ? 'Refresh models' : '刷新模型')}</span>
        </button>
        {#if visBaseModels.length > 0 && visVisibleCount < visBaseModels.length}
          <button
            type="button"
            class="bf-st-sec bf-bm-vis-reset"
            data-testid="model-visibility-show-all"
            onclick={() => onShowAllModels(resolvedVisVendor)}
          >
            {t('全部显示')}
          </button>
        {/if}
      </div>
    </div>
    {#if catalogStore.refreshNotice}
      <p class="bf-st-fb" role="status" data-testid="settings-refresh-models-notice">{catalogStore.refreshNotice}</p>
    {:else if catalogStore.refreshError}
      <p class="bf-st-err" role="alert" data-testid="settings-refresh-models-error">{catalogStore.refreshError}</p>
    {/if}

    {#if visBaseModels.length === 0}
      <div class="bf-st-empty">{t('连接后自动同步模型列表')}</div>
    {:else}
      <ul class="bf-bm-vis-list" data-testid="model-visibility-list">
        {#each visBaseModels as model (model.baseId)}
          {@const visible = catalogStore.isModelVisible(resolvedVisVendor, model.baseId)}
          <li class="bf-bm-vis-item" class:is-hidden={!visible}>
            <label class="bf-bm-vis-row">
              <span class="bf-bm-vis-info">
                <span class="bf-bm-vis-name" title={model.label}>{model.label}</span>
                <span class="bf-bm-vis-id" title={model.baseId}>{model.baseId}</span>
              </span>
              <input
                type="checkbox"
                role="switch"
                class="bf-bm-vis-switch"
                checked={visible}
                aria-label={t('在选择器中显示 {model}', { model: model.label })}
                data-testid="model-vis-toggle-{resolvedVisVendor}-{model.baseId}"
                onchange={(ev) => onToggleModelVis(resolvedVisVendor, model.baseId, (ev.currentTarget as HTMLInputElement).checked)}
              />
            </label>
          </li>
        {/each}
      </ul>
    {/if}
  </div>
</details>

<style>
  .bf-bm-vis-card { margin-top: var(--space-1); gap: var(--space-2); }
  .bf-bm-vis-actions { display: inline-flex; align-items: center; gap: 6px; flex-wrap: wrap; flex-shrink: 0; }
  .bf-bm-vis-reset { display: inline-flex; align-items: center; gap: 5px; padding: 3px 8px; font-size: var(--bf-st-fs-caption, 0.75rem); }
  .bf-bm-vis-vendors { display: flex; flex-wrap: wrap; gap: 4px; min-width: 0; }
  .bf-bm-vis-vbtn { display: inline-flex; align-items: center; gap: 5px; padding: 4px 10px; border: 1px solid var(--color-border-subtle); border-radius: var(--radius-pill); background: var(--color-surface-card); color: var(--color-text-secondary); font-size: var(--bf-st-fs-caption, 0.75rem); cursor: pointer; flex-shrink: 0; white-space: nowrap; }
  .bf-bm-vis-vbtn.is-active { border-color: var(--color-accent); background: var(--color-accent-subtle); color: var(--color-accent); font-weight: 600; }
  .bf-bm-vis-list { list-style: none; margin: 0; padding: 0; display: flex; flex-direction: column; border: 1px solid var(--color-border-subtle); border-radius: var(--radius-sm); background: var(--color-surface-card); overflow: hidden; }
  .bf-bm-vis-item { border-bottom: 1px solid var(--color-border-subtle); }
  .bf-bm-vis-item:last-child { border-bottom: none; }
  .bf-bm-vis-item.is-hidden .bf-bm-vis-name { color: var(--color-text-muted); }
  .bf-bm-vis-row { display: flex; align-items: center; justify-content: space-between; gap: var(--space-3); padding: 7px 10px; cursor: pointer; }
  .bf-bm-vis-row:hover { background: var(--color-surface-hover); }
  .bf-bm-vis-info { display: flex; align-items: baseline; gap: 8px; min-width: 0; flex: 1; }
  .bf-bm-vis-name { font-size: var(--bf-st-fs-body, 0.8125rem); font-weight: 500; color: var(--color-text-primary); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .bf-bm-vis-id { font-size: var(--bf-st-fs-caption, 0.75rem); font-family: var(--font-mono); color: var(--color-text-muted); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .bf-bm-vis-switch { appearance: none; -webkit-appearance: none; position: relative; width: 32px; height: 18px; margin: 0; border-radius: var(--radius-pill); background: var(--color-border-strong); cursor: pointer; flex-shrink: 0; transition: background 0.15s ease; }
  .bf-bm-vis-switch::after { content: ''; position: absolute; top: 2px; left: 2px; width: 14px; height: 14px; border-radius: var(--radius-pill); background: var(--color-text-inverse); transition: transform 0.15s ease; }
  .bf-bm-vis-switch:checked { background: var(--color-accent); }
  .bf-bm-vis-switch:checked::after { transform: translateX(14px); }

  :global(.ph-subpage) .bf-bm-vis-card,
  :global(.ph-subpage-body) .bf-bm-vis-card,
  :global(html[data-shell-mode='phone_portrait']) .bf-bm-vis-card,
  :global(.bf-set.is-mobile-portrait) .bf-bm-vis-card {
    margin-top: var(--space-2);
    padding: 12px 14px;
    border-radius: var(--radius-md);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-subtle);
  }
  :global(.ph-subpage) .bf-bm-vis-vendors,
  :global(.ph-subpage-body) .bf-bm-vis-vendors,
  :global(html[data-shell-mode='phone_portrait']) .bf-bm-vis-vendors,
  :global(.bf-set.is-mobile-portrait) .bf-bm-vis-vendors {
    flex-wrap: nowrap;
    overflow-x: auto;
    scrollbar-width: none;
    gap: 6px;
    flex-shrink: 0;
    width: 100%;
    padding-bottom: 2px;
  }
  :global(.ph-subpage) .bf-bm-vis-vendors::-webkit-scrollbar,
  :global(.ph-subpage-body) .bf-bm-vis-vendors::-webkit-scrollbar,
  :global(html[data-shell-mode='phone_portrait']) .bf-bm-vis-vendors::-webkit-scrollbar,
  :global(.bf-set.is-mobile-portrait) .bf-bm-vis-vendors::-webkit-scrollbar {
    display: none;
  }
  :global(.ph-subpage) .bf-bm-vis-vbtn,
  :global(.ph-subpage-body) .bf-bm-vis-vbtn,
  :global(html[data-shell-mode='phone_portrait']) .bf-bm-vis-vbtn,
  :global(.bf-set.is-mobile-portrait) .bf-bm-vis-vbtn {
    padding: 6px 12px;
    font-size: var(--bf-st-fs-caption, 0.75rem);
  }
  :global(.ph-subpage) .bf-bm-vis-actions,
  :global(.ph-subpage-body) .bf-bm-vis-actions,
  :global(html[data-shell-mode='phone_portrait']) .bf-bm-vis-actions,
  :global(.bf-set.is-mobile-portrait) .bf-bm-vis-actions {
    width: 100%;
    justify-content: flex-start;
  }
  :global(.ph-subpage) .bf-bm-vis-reset,
  :global(.ph-subpage-body) .bf-bm-vis-reset,
  :global(html[data-shell-mode='phone_portrait']) .bf-bm-vis-reset,
  :global(.bf-set.is-mobile-portrait) .bf-bm-vis-reset {
    min-height: 32px;
    padding: 4px 12px;
    border-radius: var(--radius-pill);
  }
  :global(.ph-subpage) .bf-bm-vis-list,
  :global(.ph-subpage-body) .bf-bm-vis-list,
  :global(html[data-shell-mode='phone_portrait']) .bf-bm-vis-list,
  :global(.bf-set.is-mobile-portrait) .bf-bm-vis-list {
    flex-direction: row;
    flex-wrap: wrap;
    gap: 8px;
    border: none;
    border-radius: 0;
    background: transparent;
    padding: 2px 0;
  }
  :global(.ph-subpage) .bf-bm-vis-item,
  :global(.ph-subpage-body) .bf-bm-vis-item,
  :global(html[data-shell-mode='phone_portrait']) .bf-bm-vis-item,
  :global(.bf-set.is-mobile-portrait) .bf-bm-vis-item {
    border: 1px solid color-mix(in srgb, var(--color-accent) 36%, var(--color-border-subtle));
    border-radius: var(--radius-pill);
    background: var(--color-accent-subtle);
    max-width: 100%;
  }
  :global(.ph-subpage) .bf-bm-vis-item.is-hidden,
  :global(.ph-subpage-body) .bf-bm-vis-item.is-hidden,
  :global(html[data-shell-mode='phone_portrait']) .bf-bm-vis-item.is-hidden,
  :global(.bf-set.is-mobile-portrait) .bf-bm-vis-item.is-hidden {
    border-color: var(--color-border-subtle);
    background: var(--color-surface-elevated);
  }
  :global(.ph-subpage) .bf-bm-vis-row,
  :global(.ph-subpage-body) .bf-bm-vis-row,
  :global(html[data-shell-mode='phone_portrait']) .bf-bm-vis-row,
  :global(.bf-set.is-mobile-portrait) .bf-bm-vis-row {
    gap: 8px;
    padding: 6px 10px 6px 12px;
  }
  :global(.ph-subpage) .bf-bm-vis-id,
  :global(.ph-subpage-body) .bf-bm-vis-id,
  :global(html[data-shell-mode='phone_portrait']) .bf-bm-vis-id,
  :global(.bf-set.is-mobile-portrait) .bf-bm-vis-id {
    display: none;
  }

  @media (max-width: 760px) {
    .bf-bm-vis-card {
      margin-top: var(--space-2);
      padding: 12px 14px;
      border-radius: var(--radius-md);
      background: var(--color-surface-card);
      border: 1px solid var(--color-border-subtle);
    }
    .bf-bm-vis-vendors {
      flex-wrap: nowrap;
      overflow-x: auto;
      scrollbar-width: none;
      gap: 6px;
      flex-shrink: 0;
      width: 100%;
      padding-bottom: 2px;
    }
    .bf-bm-vis-vendors::-webkit-scrollbar {
      display: none;
    }
    .bf-bm-vis-vbtn {
      padding: 6px 12px;
      font-size: var(--bf-st-fs-caption, 0.75rem);
    }
    .bf-bm-vis-actions {
      width: 100%;
      justify-content: flex-start;
    }
    .bf-bm-vis-reset {
      min-height: 32px;
      padding: 4px 12px;
      border-radius: var(--radius-pill);
    }
    .bf-bm-vis-list {
      flex-direction: row;
      flex-wrap: wrap;
      gap: 8px;
      border: none;
      border-radius: 0;
      background: transparent;
      padding: 2px 0;
    }
    .bf-bm-vis-item {
      border: 1px solid color-mix(in srgb, var(--color-accent) 36%, var(--color-border-subtle));
      border-radius: var(--radius-pill);
      background: var(--color-accent-subtle);
      max-width: 100%;
    }
    .bf-bm-vis-item.is-hidden {
      border-color: var(--color-border-subtle);
      background: var(--color-surface-elevated);
    }
    .bf-bm-vis-row {
      gap: 8px;
      padding: 6px 10px 6px 12px;
    }
    .bf-bm-vis-id {
      display: none;
    }
  }
</style>
