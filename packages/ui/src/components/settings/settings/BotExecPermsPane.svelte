<script lang="ts">
  import './proxy_pool.css';
  import { untrack } from 'svelte';
  import { t } from '../../../lib/i18n/index.svelte';
  import { isControlOnlyHost } from '../../../app/host_platform_adapter';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import BotModelSubTab from './BotModelSubTab.svelte';
  import HarnessInstallCard from './HarnessInstallCard.svelte';
  import ProxyPoolPane from './ProxyPoolPane.svelte';

  export type PermissionsSubTab = 'bots' | 'proxy' | 'harness';

  interface Props {
    projId?: number | null;
    initialSubTab?: PermissionsSubTab;
  }

  let { projId = null, initialSubTab = 'bots' }: Props = $props();
  let pickedProjId = $state<number | null>(null);
  let subTab = $state<PermissionsSubTab>('bots');

  const controlOnly = $derived(isControlOnlyHost());
  const activeProjects = $derived(workspaceStore.projects.filter((p) => !p.archived));

  $effect(() => {
    const nextProjId = projId ?? null;
    untrack(() => {
      pickedProjId = nextProjId;
    });
  });

  $effect(() => {
    const nextSubTab: PermissionsSubTab = controlOnly ? 'bots' : (initialSubTab ?? 'bots');
    untrack(() => {
      subTab = nextSubTab;
    });
  });

  const selectedProjId = $derived.by<number | null>(() => {
    if (pickedProjId && pickedProjId > 0) {
      if (activeProjects.length === 0 || activeProjects.some((p) => p.id === pickedProjId)) {
        return pickedProjId;
      }
    }
    if (projId && projId > 0) {
      if (activeProjects.length === 0 || activeProjects.some((p) => p.id === projId)) {
        return projId;
      }
    }
    return activeProjects[0]?.id ?? workspaceStore.projects[0]?.id ?? null;
  });

  function handleProjSelect(ev: Event): void {
    const val = Number((ev.currentTarget as HTMLSelectElement).value);
    pickedProjId = Number.isSafeInteger(val) && val > 0 ? val : null;
  }
</script>

<div class="bf-bep" data-testid="settings-bot-exec-perms">
  {#if !controlOnly}
    <div class="bf-pp-tabs" role="tablist" aria-label={t('模型与权限子页签')}>
      <button
        type="button"
        role="tab"
        class="bf-pp-tab"
        class:is-active={subTab === 'bots'}
        aria-selected={subTab === 'bots'}
        data-testid="permissions-tab-bots"
        onclick={() => (subTab = 'bots')}
      >
        {t('Bot 配置')}
      </button>
      <button
        type="button"
        role="tab"
        class="bf-pp-tab"
        class:is-active={subTab === 'proxy'}
        aria-selected={subTab === 'proxy'}
        data-testid="accounts-tab-proxy"
        onclick={() => (subTab = 'proxy')}
      >
        {t('API 中转池')}
      </button>
      <button
        type="button"
        role="tab"
        class="bf-pp-tab"
        class:is-active={subTab === 'harness'}
        aria-selected={subTab === 'harness'}
        data-testid="accounts-tab-harness"
        onclick={() => (subTab = 'harness')}
      >
        {t('本地引擎')}
      </button>
    </div>
  {/if}

  {#if !controlOnly && subTab === 'proxy'}
    <ProxyPoolPane />
  {:else if !controlOnly && subTab === 'harness'}
    <HarnessInstallCard />
  {:else}
    <div class="bf-panel">
      <BotModelSubTab projId={selectedProjId}>
        {#snippet toolbarLead()}
          <select
            class="bf-proj-sel"
            aria-label={t('选择项目')}
            data-testid="bot-rules-proj-select"
            value={selectedProjId ? String(selectedProjId) : ''}
            onclick={(ev) => ev.stopPropagation()}
            onchange={handleProjSelect}
          >
            {#if activeProjects.length > 0}
              {#each activeProjects as proj (proj.id)}
                <option value={String(proj.id)}>{proj.name}</option>
              {/each}
            {:else if selectedProjId}
              <option value={String(selectedProjId)}>{t('项目 #{id}', { id: selectedProjId })}</option>
            {:else}
              <option value="">{t('当前未选择项目')}</option>
            {/if}
          </select>
        {/snippet}
      </BotModelSubTab>
    </div>
  {/if}
</div>

<style>
  .bf-bep {
    display: flex;
    flex-direction: column;
    gap: var(--space-3);
    min-width: 0;
  }
  .bf-proj-sel {
    min-height: 30px;
    padding: 3px 10px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-card);
    color: var(--color-text-primary);
    font-size: var(--bf-st-fs-card, 0.84rem);
    font-weight: 600;
    max-width: 220px;
    min-width: 0;
  }
  .bf-panel {
    display: flex;
    flex-direction: column;
  }
  :global(html[data-shell-mode='phone_portrait']) .bf-proj-sel,
  :global(.ph-subpage) .bf-proj-sel {
    flex: 1 1 0;
    max-width: none;
    min-height: 36px;
  }
  @media (max-width: 760px) {
    .bf-proj-sel {
      flex: 1 1 0;
      max-width: none;
      min-height: 36px;
    }
  }
</style>
