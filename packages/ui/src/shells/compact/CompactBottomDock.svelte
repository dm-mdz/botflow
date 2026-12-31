<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import { hostBridge } from '../../app/host_platform_adapter';
  import { UiIcon } from '../../components/common';
  import CompactBlackholePortal from './CompactBlackholePortal.svelte';
  import type { PhoneTabId } from './compact_types';

  interface Props {
    activeTab: PhoneTabId;
    pendingApprovals?: number;
    busyBots?: number;
    mascotBotId?: number;
    mascotName?: string;
    mascotAvatarJson?: string | null;
    projectCount?: number;
    activeProjectIndex?: number;
    keyboardHeight?: number;
    onSelectTab: (tab: PhoneTabId) => void;
    onRetapTab?: (tab: PhoneTabId) => void;
    onCenterRetap?: () => void;
    onSwipeProject: (dir: -1 | 1) => void;
    onCenterLongPressStart?: () => void;
    onCenterLongPressEnd?: () => void;
  }

  let {
    activeTab,
    pendingApprovals = 0,
    busyBots = 0,
    mascotBotId = 0,
    mascotName = 'BotFlow',
    mascotAvatarJson = null,
    projectCount = 1,
    activeProjectIndex = 0,
    keyboardHeight = 0,
    onSelectTab,
    onRetapTab,
    onCenterRetap,
    onSwipeProject,
    onCenterLongPressStart = () => undefined,
    onCenterLongPressEnd = () => undefined,
  }: Props = $props();

  const visibleDots = $derived(Math.min(5, Math.max(1, projectCount)));
  const activeDotIdx = $derived(
    visibleDots > 0 ? ((activeProjectIndex % visibleDots) + visibleDots) % visibleDots : 0,
  );

  function selectSideTab(tab: PhoneTabId): void {
    void hostBridge.triggerHaptic?.('selection')?.catch(() => undefined);
    if (tab === activeTab && onRetapTab) {
      onRetapTab(tab);
      return;
    }
    onSelectTab(tab);
  }

  function handleCenterTap(): void {
    if (activeTab === 'master' && onCenterRetap) onCenterRetap();
    else onSelectTab('master');
  }
</script>

{#if keyboardHeight <= 0}
  <nav class="ph-dock-host" aria-label={t('底部导航')} data-testid="phone-bottom-dock">
    <div class="ph-dock-bar">
      <button
        type="button"
        class="ph-dock-item"
        class:is-active={activeTab === 'bots'}
        aria-label={t('Bot 列表')}
        aria-current={activeTab === 'bots' ? 'page' : undefined}
        data-testid="phone-nav-bots"
        onclick={() => selectSideTab('bots')}
      >
        <UiIcon name="bot" size={20} />
        <span>Bot</span>
        {#if busyBots > 0 && activeTab !== 'bots'}
          <span class="ph-dock-busy-pip" aria-hidden="true"></span>
        {/if}
      </button>

      <button
        type="button"
        class="ph-dock-item"
        class:is-active={activeTab === 'approvals'}
        aria-label={t('待办审批')}
        aria-current={activeTab === 'approvals' ? 'page' : undefined}
        data-testid="phone-nav-approvals"
        onclick={() => selectSideTab('approvals')}
      >
        <UiIcon name="shield" size={20} />
        <span>{t('审批')}</span>
        {#if pendingApprovals > 0}
          <span class="ph-dock-badge" data-testid="phone-nav-approvals-badge">
            {pendingApprovals > 99 ? '99+' : pendingApprovals}
          </span>
        {/if}
      </button>

      <div class="ph-dock-center-slot">
        <CompactBlackholePortal
          {activeTab}
          {activeProjectIndex}
          {projectCount}
          {mascotBotId}
          {mascotName}
          {mascotAvatarJson}
          {busyBots}
          onTap={handleCenterTap}
          {onSwipeProject}
          onLongPressStart={onCenterLongPressStart}
          onLongPressEnd={onCenterLongPressEnd}
        />
        <div class="ph-dock-pager" aria-hidden="true" data-testid="phone-dock-pager">
          {#each Array.from({ length: visibleDots }) as _, idx (idx)}
            <span class="ph-dock-pager-dot" class:is-active={idx === activeDotIdx}></span>
          {/each}
        </div>
      </div>

      <button
        type="button"
        class="ph-dock-item"
        class:is-active={activeTab === 'library'}
        aria-label={t('资料文件')}
        aria-current={activeTab === 'library' ? 'page' : undefined}
        data-testid="phone-nav-library"
        onclick={() => selectSideTab('library')}
      >
        <UiIcon name="folder" size={20} />
        <span>{t('资料')}</span>
      </button>

      <button
        type="button"
        class="ph-dock-item"
        class:is-active={activeTab === 'devices'}
        aria-label={t('算力设备')}
        aria-current={activeTab === 'devices' ? 'page' : undefined}
        data-testid="phone-nav-devices"
        onclick={() => selectSideTab('devices')}
      >
        <UiIcon name="monitor" size={20} />
        <span>{t('设备')}</span>
      </button>
    </div>
  </nav>
{/if}

<style>
  .ph-dock-busy-pip {
    position: absolute;
    top: 7px;
    right: calc(50% - 14px);
    width: 6px;
    height: 6px;
    border-radius: 999px;
    background: var(--ph-blue);
  }
</style>
