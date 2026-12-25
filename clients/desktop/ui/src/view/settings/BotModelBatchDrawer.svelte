<script lang="ts">
  import type { VendorId, VendorPermMode } from '../../gen/vendors.gen';
  import { t } from '../../lib/i18n/index.svelte';
  import { formatPermModeLabel } from '../../lib/model-display';
  import type { AggregatedBaseModel } from '../../lib/model-tiers';
  import { getVendorShortName } from '../../lib/vendor-connection';
  import {
    formatReasoningTierLabel,
    type CodexServiceTier,
    type ComposerVendorCapability,
  } from '../chat/composer-selection';

  interface Props {
    batchVendor: VendorId | '';
    vendorOptions: readonly ComposerVendorCapability[];
    baseModels: readonly AggregatedBaseModel[];
    currentBaseId: string;
    tierChoices: readonly string[];
    effectiveTier: string;
    serviceTier: CodexServiceTier;
    permMode: string;
    permModes: readonly VendorPermMode[];
    botCount: number;
    totalBotCount?: number;
    projectScopes?: readonly { id: number; name: string; count: number }[];
    batchScopeProjId?: string;
    execDeviceId?: string;
    execDevices?: readonly { deviceId: string; label: string; online: boolean }[];
    onScopeChange?: (scopeId: string) => void;
    onExecDeviceChange?: (deviceId: string) => void;
    onVendorChange: (vendor: VendorId | '') => void;
    onBaseModelChange: (baseId: string) => void;
    onTierChange: (tier: string) => void;
    onServiceTierChange: (serviceTier: CodexServiceTier) => void;
    onPermModeChange: (permMode: string) => void;
    onApply: () => void;
  }

  let {
    batchVendor, vendorOptions, baseModels, currentBaseId, tierChoices, effectiveTier,
    serviceTier, permMode, permModes, botCount, totalBotCount, projectScopes,
    batchScopeProjId = 'all', execDeviceId = '', execDevices = [],
    onScopeChange, onExecDeviceChange, onVendorChange, onBaseModelChange,
    onTierChange, onServiceTierChange, onPermModeChange, onApply,
  }: Props = $props();

  const isAllEmpty = $derived(!batchVendor && !permMode && !execDeviceId);
</script>

<div class="bf-bm-batch-drawer" data-testid="bot-model-batch-bar">
  {#if projectScopes && projectScopes.length > 0 && onScopeChange}
    <label class="bf-bm-batch-field">
      <span>{t('生效项目')}</span>
      <select
        class="bf-bm-cell-sel"
        aria-label={t('生效项目')}
        data-testid="batch-scope-select"
        value={batchScopeProjId}
        onchange={(ev) => onScopeChange((ev.currentTarget as HTMLSelectElement).value)}
      >
        <option value="all">{t('全部项目 ({count})', { count: totalBotCount ?? botCount })}</option>
        {#each projectScopes as scope (scope.id)}
          <option value={String(scope.id)}>{scope.name} ({scope.count})</option>
        {/each}
      </select>
    </label>
  {/if}
  <label class="bf-bm-batch-field">
    <span>{t('平台')}</span>
    <select
      class="bf-bm-cell-sel"
      aria-label={t('批量平台')}
      data-testid="batch-vendor-select"
      value={batchVendor}
      onchange={(ev) => onVendorChange((ev.currentTarget as HTMLSelectElement).value as VendorId | '')}
    >
      <option value="">{t('保持原平台与模型')}</option>
      {#each vendorOptions as v (v.id)}
        <option value={v.id}>{getVendorShortName(v.id)}</option>
      {/each}
    </select>
  </label>
  <label class="bf-bm-batch-field">
    <span>{t('模型')}</span>
    <select
      class="bf-bm-cell-sel"
      aria-label={t('批量模型')}
      disabled={!batchVendor}
      value={currentBaseId}
      onchange={(ev) => onBaseModelChange((ev.currentTarget as HTMLSelectElement).value)}
    >
      {#if !batchVendor}
        <option value="">{t('保持原平台与模型')}</option>
      {:else if baseModels.length === 0}
        <option value={currentBaseId || ''}>{currentBaseId || t('默认模型')}</option>
      {:else}
        {#each baseModels as g (g.baseId)}
          <option value={g.baseId}>{g.label}</option>
        {/each}
      {/if}
    </select>
  </label>
  <label class="bf-bm-batch-field">
    <span>{t('思考深度')}</span>
    <select
      class="bf-bm-cell-sel"
      aria-label={t('批量推理档位')}
      disabled={!batchVendor}
      value={effectiveTier}
      onchange={(ev) => onTierChange((ev.currentTarget as HTMLSelectElement).value)}
    >
      {#each tierChoices as tier (tier)}
        <option value={tier}>{formatReasoningTierLabel(tier, t)}</option>
      {/each}
    </select>
  </label>
  {#if batchVendor === 'codex'}
    <label class="bf-bm-batch-field">
      <span>{t('响应档位')}</span>
      <select
        class="bf-bm-cell-sel"
        aria-label={t('批量 Codex 服务档位')}
        data-testid="batch-service-tier-select"
        value={serviceTier}
        onchange={(ev) =>
          onServiceTierChange((ev.currentTarget as HTMLSelectElement).value as CodexServiceTier)}
      >
        <option value="">{t('标准')}</option>
        <option value="fast">Fast</option>
        <option value="flex">Flex</option>
      </select>
    </label>
  {/if}
  <label class="bf-bm-batch-field">
    <span>{t('执行权限')}</span>
    <select
      class="bf-bm-cell-sel"
      aria-label={t('批量执行权限')}
      value={permMode}
      onchange={(ev) => onPermModeChange((ev.currentTarget as HTMLSelectElement).value)}
    >
      <option value="">{t('保持原权限')}</option>
      {#each permModes as pm (pm.id)}
        <option value={pm.id}>{formatPermModeLabel(pm.name, pm.id)}</option>
      {/each}
    </select>
  </label>
  {#if onExecDeviceChange}
    <label class="bf-bm-batch-field">
      <span>{t('工作设备')}</span>
      <select
        class="bf-bm-cell-sel"
        aria-label={t('批量工作设备')}
        data-testid="batch-exec-device-select"
        value={execDeviceId}
        onchange={(ev) => onExecDeviceChange((ev.currentTarget as HTMLSelectElement).value)}
      >
        <option value="">{t('保持原设备')}</option>
        {#each execDevices as dev (dev.deviceId)}
          <option value={dev.deviceId} disabled={!dev.online}>
            {dev.label}{!dev.online ? ` (${t('离线')})` : ''}
          </option>
        {/each}
      </select>
    </label>
  {/if}
  <button
    type="button"
    class="bf-st-pri"
    class:is-noop={isAllEmpty}
    data-testid="batch-apply-btn"
    onclick={onApply}
  >
    {t('应用到全部 ({count})', { count: botCount })}
  </button>
</div>
