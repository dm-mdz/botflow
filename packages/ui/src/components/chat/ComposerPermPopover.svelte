<script lang="ts">
  import type { VendorPermMode } from '@botflow/core/protocol';
  import { t } from '../../lib/i18n/index.svelte';
  import { formatPermModeDescription, formatPermModeLabel } from '../../lib/model_display';
  import { UiIcon } from '../common';
  import type { IconName } from '../common';

  interface Props {
    open: boolean;
    vendorLabel: string;
    modes: readonly VendorPermMode[];
    selectedMode: string;
    defaultMode?: string;
    hideTrigger?: boolean;
    onToggle: () => void;
    onSelect: (modeId: string) => void;
  }

  let {
    open,
    vendorLabel,
    modes,
    selectedMode,
    defaultMode = '',
    hideTrigger = false,
    onToggle,
    onSelect,
  }: Props = $props();

  const FALLBACK_ICON_POOL: readonly IconName[] = [
    'eye',
    'shield',
    'pencil',
    'sparkles',
    'shield-alert',
    'sliders',
  ];

  function isRiskPermMode(mode: { id: string; skip_perms?: boolean }): boolean {
    if (mode.skip_perms) return true;
    const low = mode.id.toLowerCase();
    return (
      low.includes('turbo') ||
      low.includes('fullauto') ||
      low.includes('full_auto') ||
      low.includes('full-auto') ||
      low.includes('bypass') ||
      low.includes('yolo')
    );
  }

  function preferredModeIcon(mode: { id: string; skip_perms?: boolean }): IconName {
    const low = mode.id.toLowerCase();
    if (low.includes('plan') || low.includes('read-only') || low.includes('readonly')) {
      return 'eye';
    }
    if (isRiskPermMode(mode)) {
      return 'shield-alert';
    }
    if (low.includes('edit')) {
      return 'pencil';
    }
    if (low === 'auto' || low.includes('auto')) {
      return 'sparkles';
    }
    return 'shield';
  }

  const iconByModeId = $derived.by<Record<string, IconName>>(() => {
    const used = new Set<IconName>();
    const map: Record<string, IconName> = {};
    for (const mode of modes) {
      let icon = preferredModeIcon(mode);
      if (used.has(icon)) {
        icon = FALLBACK_ICON_POOL.find((cand) => !used.has(cand)) ?? icon;
      }
      used.add(icon);
      map[mode.id] = icon;
    }
    return map;
  });

  function resolvePermTone(mode: { id: string; skip_perms?: boolean }): 'risk' | 'auto' | 'safe' {
    if (isRiskPermMode(mode)) return 'risk';
    const low = mode.id.toLowerCase();
    if (low.includes('edit') || low.includes('auto')) return 'auto';
    return 'safe';
  }

  const activeOpt = $derived(modes.find((m) => m.id === selectedMode) ?? modes[0] ?? null);
  const activeLabel = $derived(activeOpt?.name ?? selectedMode ?? 'Default');
  const activePermTone = $derived<'risk' | 'auto' | 'safe'>(
    activeOpt ? resolvePermTone(activeOpt) : resolvePermTone({ id: selectedMode }),
  );
  const activeShieldIcon = $derived<IconName>(
    activeOpt
      ? (iconByModeId[activeOpt.id] ?? preferredModeIcon(activeOpt))
      : preferredModeIcon({ id: selectedMode }),
  );
</script>

{#if !hideTrigger}
  <button
    type="button"
    class="bf-cp-ghost bf-cp-icon-btn bf-cp-perm-btn"
    class:is-open={open}
    class:is-risk={activePermTone === 'risk'}
    class:is-auto={activePermTone === 'auto'}
    class:is-safe={activePermTone === 'safe'}
    aria-label={`${t('权限：')}${formatPermModeLabel(activeLabel, selectedMode)}`}
    aria-expanded={open}
    data-testid="composer-perm-trigger"
    data-perm-tone={activePermTone}
    data-perm-icon={activeShieldIcon}
    onclick={onToggle}
  >
    <UiIcon name={activeShieldIcon} size={15} />
  </button>
{/if}

<div
  class="bf-perm-pop"
  class:is-open={open}
  role="menu"
  aria-label={t('权限模式选择')}
  data-testid="composer-perm-popover"
>
  <div class="bf-perm-head">
    <span>{t('{vendor} 权限档位', { vendor: vendorLabel })}</span>
  </div>

  <div class="bf-perm-list">
    {#each modes as mode (mode.id)}
      {@const active = mode.id === selectedMode}
      {@const iconName = iconByModeId[mode.id] ?? preferredModeIcon(mode)}
      {@const risky = isRiskPermMode(mode)}
      <button
        type="button"
        role="menuitemradio"
        aria-checked={active}
        class="bf-perm-item"
        class:is-active={active}
        class:is-risk={risky}
        data-testid="perm-mode-{mode.id}"
        data-icon={iconName}
        onclick={() => onSelect(mode.id)}
      >
        <span class="bf-perm-ico" class:is-risk={risky}>
          <UiIcon name={iconName} size={16} />
        </span>
        <span class="bf-perm-body">
          <span class="bf-perm-title-row">
            <span class="bf-perm-name">{formatPermModeLabel(mode.name, mode.id)}</span>
            {#if mode.id === defaultMode}
              <span class="bf-perm-badge">{t('默认')}</span>
            {/if}
            {#if risky}
              <span class="bf-perm-badge is-risk">{t('高权限')}</span>
            {/if}
          </span>
          {#if mode.description}
            <span class="bf-perm-desc">{formatPermModeDescription(mode.description, mode.id)}</span>
          {/if}
        </span>
        {#if active}
          <span class="bf-perm-check">
            <UiIcon name="check" size={15} />
          </span>
        {/if}
      </button>
    {/each}
  </div>
</div>

<style>
  .bf-cp-perm-btn.is-risk {
    color: var(--color-warning);
    background: color-mix(in srgb, var(--color-warning) 10%, transparent);
  }

  .bf-cp-perm-btn.is-risk:hover,
  .bf-cp-perm-btn.is-risk.is-open {
    color: var(--color-warning);
    background: color-mix(in srgb, var(--color-warning) 16%, transparent);
  }

  .bf-cp-perm-btn.is-auto {
    color: var(--color-accent);
  }

  .bf-cp-perm-btn.is-safe {
    color: var(--color-success);
  }

  .bf-perm-pop {
    position: absolute;
    right: 0;
    bottom: calc(100% + 10px);
    width: 300px;
    z-index: var(--z-popover);
    padding: var(--space-2);
    border-radius: var(--radius-lg);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-strong);
    box-shadow: var(--shadow-float);
    display: none;
    flex-direction: column;
    gap: 4px;
  }

  .bf-perm-pop.is-open {
    display: flex;
  }

  .bf-perm-head {
    padding: 4px 10px 6px;
    font-size: 0.74rem;
    font-weight: 600;
    color: var(--color-text-muted);
  }

  .bf-perm-list {
    display: flex;
    flex-direction: column;
    gap: 2px;
  }

  .bf-perm-item {
    display: flex;
    align-items: center;
    gap: 10px;
    width: 100%;
    padding: 8px 10px;
    border: 1px solid transparent;
    border-radius: var(--radius-md);
    background: transparent;
    color: var(--color-text-primary);
    text-align: left;
    cursor: pointer;
    transition:
      background 0.12s ease,
      border-color 0.12s ease;
  }

  .bf-perm-item:hover {
    background: var(--color-surface-hover);
  }

  .bf-perm-item.is-active {
    background: var(--color-surface-active);
    border-color: var(--color-border-strong);
  }

  .bf-perm-item.is-risk {
    border-color: color-mix(in srgb, var(--color-warning) 28%, transparent);
    background: color-mix(in srgb, var(--color-warning) 6%, transparent);
  }

  .bf-perm-ico {
    display: inline-flex;
    color: var(--color-text-secondary);
    flex-shrink: 0;
  }

  .bf-perm-ico.is-risk {
    color: var(--color-warning);
  }

  .bf-perm-body {
    display: flex;
    flex-direction: column;
    gap: 2px;
    flex: 1;
    min-width: 0;
  }

  .bf-perm-title-row {
    display: flex;
    align-items: center;
    gap: 6px;
  }

  .bf-perm-name {
    font-size: 0.84rem;
    font-weight: 500;
    color: var(--color-text-primary);
  }

  .bf-perm-badge {
    padding: 0 6px;
    border-radius: var(--radius-pill);
    background: var(--color-surface-elevated);
    border: 1px solid var(--color-border-subtle);
    color: var(--color-text-muted);
    font-size: 0.66rem;
    line-height: 1.5;
  }

  .bf-perm-badge.is-risk {
    background: var(--color-warning-subtle);
    border-color: transparent;
    color: var(--color-warning);
  }

  .bf-perm-desc {
    font-size: 0.73rem;
    color: var(--color-text-muted);
    line-height: 1.35;
  }

  .bf-perm-check {
    display: inline-flex;
    color: var(--color-text-primary);
    flex-shrink: 0;
  }
</style>
