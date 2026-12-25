<script lang="ts">
  import './settings-modal.css';
  import { untrack } from 'svelte';
  import uiPkg from '../../../package.json';
  import {
    checkLatestRelease,
    type AppUpdateErrorCode,
    type UpdateCheckResult,
  } from '../../lib/app-updater';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { hostBridge, isControlOnlyHost, isTouchTabletHost } from '../../rpc/host_bridge';
  import { connStore } from '../../stores/conn.svelte';
  import {
    normalizeSettingsTab,
    routerStore,
    type CanonicalSettingsTab,
  } from '../../stores/router.svelte';
  import { vaultStore } from '../../stores/vault.svelte';
  import { workspaceStore } from '../../stores/workspace.svelte';
  import type { IconName } from '../common/icon-paths';
  import ModalShell from '../common/ModalShell.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import AgentAccountsPane from './AgentAccountsPane.svelte';
  import BotExecPermsPane from './BotExecPermsPane.svelte';
  import PrefsSettingsPane from './PrefsSettingsPane.svelte';
  import SecuritySettingsPane from './SecuritySettingsPane.svelte';
  import StorageImportPane from './StorageImportPane.svelte';
  import VaultSettingsPane from './VaultSettingsPane.svelte';

  export type SettingsSectionId = CanonicalSettingsTab;

  interface Props {
    open?: boolean;
    projId?: number | null;
    initialSection?: SettingsSectionId;
    onClose?: () => void;
    onNavigateSection?: (sec: 'usage' | 'files') => void;
  }

  const APP_VERSION = uiPkg.version || '3.0.0';

  const navItems = $derived<
    ReadonlyArray<{ id: SettingsSectionId; label: string; icon: IconName }>
  >([
    { id: 'prefs', label: t('通用'), icon: 'sliders' },
    { id: 'accounts', label: t('模型与账号'), icon: 'layers' },
    { id: 'permissions', label: t('Bot 模型与权限'), icon: 'bot' },
    { id: 'security', label: t('安全'), icon: 'shield' },
    { id: 'vault', label: t('密码保险箱'), icon: 'lock' },
    { id: 'storage', label: t('数据与备份'), icon: 'database' },
  ]);

  let { open, projId, initialSection, onClose, onNavigateSection }: Props = $props();

  const isOpen = $derived(open ?? routerStore.settingsOpen);
  const resolvedProjId = $derived<number | null>(
    projId !== undefined
      ? projId
      : routerStore.projId > 0
        ? routerStore.projId
        : (workspaceStore.projects[0]?.id ?? null),
  );
  const accountsInitialSubTab = $derived<'proxy' | 'harness'>('proxy');

  const canCheckAppUpdate = $derived(!isTouchTabletHost());

  let activeSection = $state<SettingsSectionId>('prefs');
  let checkingUpdate = $state(false);
  let updateResult = $state<UpdateCheckResult | null>(null);

  async function handleCheckUpdate(): Promise<void> {
    if (!canCheckAppUpdate || checkingUpdate) return;
    checkingUpdate = true;
    try {
      updateResult = await checkLatestRelease(APP_VERSION, {
        hostCheckFn: (repo) => hostBridge.checkAppUpdate(repo),
      });
    } finally {
      checkingUpdate = false;
    }
  }

  async function handleOpenReleaseUrl(): Promise<void> {
    const url = updateResult?.releaseUrl;
    if (!url) return;
    await hostBridge.openExternalPath(url).catch(() => undefined);
  }

  function getUpdateErrorLabel(code?: AppUpdateErrorCode): string {
    switch (code) {
      case 'not-found':
        return isEn() ? 'No release published yet' : '暂无已发布版本';
      case 'rate-limited':
        return isEn() ? 'Rate limited' : '请求过于频繁';
      case 'login-required':
        return isEn() ? 'Login required for local release feed' : '需要登录本地版本源';
      case 'invalid-version':
        return isEn() ? 'Invalid release version' : '版本号格式无效';
      case 'redirect-blocked':
        return isEn() ? 'Release redirect blocked' : '更新源跳转已拦截';
      case 'config':
        return isEn() ? 'Invalid update source config' : '更新源配置无效';
      case 'ipc-unavailable':
        return isEn() ? 'Update channel unavailable' : '更新通道不可用';
      default:
        return t('网络不可达');
    }
  }

  $effect(() => {
    if (isOpen) {
      activeSection = initialSection ?? normalizeSettingsTab(routerStore.settingsTab);
      void vaultStore.version;
      if (connStore.status === 'connected') {
        untrack(() => void vaultStore.refresh().catch(() => undefined));
      }
    }
  });

  const currentNav = $derived(navItems.find((item) => item.id === activeSection) ?? navItems[0]);

  function closeModal(): void {
    if (onClose) onClose();
    else routerStore.settingsOpen = false;
  }

  function selectSection(id: SettingsSectionId): void {
    activeSection = id;
    if (open === undefined) {
      routerStore.settingsTab = id;
    }
  }

  function handleNavigate(sec: 'usage' | 'files'): void {
    if (onNavigateSection) {
      onNavigateSection(sec);
    } else {
      routerStore.navigate(sec);
    }
    closeModal();
  }
</script>

<ModalShell open={isOpen} title={t('设置')} overlayId="settings-modal" size="lg" onClose={closeModal}>
  <div class="bf-set" data-testid="settings-modal">
    <aside class="bf-nav" aria-label={t('设置')}>
      <h2 class="bf-title">{t('设置')}</h2>
      <div class="bf-list">
        {#each navItems as item (item.id)}
          <button
            type="button"
            class="bf-nb"
            class:is-active={activeSection === item.id}
            data-testid="settings-nav-{item.id}"
            onclick={() => selectSection(item.id)}
          >
            <span class="bf-nb-lead">
              <UiIcon name={item.icon} size={15} />
              <span>{item.label}</span>
            </span>
            {#if item.id === 'vault'}
              <span class="bf-nb-badge" data-testid="settings-nav-vault-badge">{vaultStore.count}</span>
            {/if}
          </button>
        {/each}
      </div>
      <div class="bf-ver" data-testid="settings-app-version">
        <div class="bf-ver-top">
          <div class="bf-ver-meta">
            <strong>BotFlow</strong>
            <span data-testid="settings-app-edition">
              {isControlOnlyHost()
                ? isEn()
                  ? `v${APP_VERSION} · Control-only (Tablet)`
                  : `v${APP_VERSION} · 纯控制端（平板）`
                : t('v{version} · 本地桌面版', { version: APP_VERSION })}
            </span>
          </div>
          {#if canCheckAppUpdate}
            <button
              type="button"
              class="bf-ver-icon-btn"
              class:is-spin={checkingUpdate}
              data-testid="settings-check-update-btn"
              aria-label={t('检查更新')}
              title={checkingUpdate ? t('检查中…') : t('检查更新')}
              disabled={checkingUpdate}
              onclick={() => void handleCheckUpdate()}
            >
              <UiIcon name="refresh" size={14} />
              <span class="bf-ver-tip" role="tooltip" data-testid="settings-check-update-tip">
                {checkingUpdate ? t('检查中…') : t('检查更新')}
              </span>
            </button>
          {/if}
        </div>
        {#if canCheckAppUpdate && updateResult}
          {#if updateResult.status === 'up-to-date'}
            <span class="bf-upd-ok" data-testid="settings-update-status">{t('已是最新版本')}</span>
          {:else if updateResult.status === 'update-available'}
            <div class="bf-upd-box" data-testid="settings-update-status">
              <div class="bf-upd-row">
                <span class="bf-upd-new">
                  {t('发现新版本 v{version}', { version: updateResult.latestVersion ?? '' })}
                </span>
                {#if updateResult.releaseUrl}
                  <button
                    type="button"
                    class="bf-upd-link"
                    data-testid="settings-update-download-btn"
                    onclick={() => void handleOpenReleaseUrl()}
                  >
                    {t('前往下载')}
                  </button>
                {/if}
              </div>
              {#if updateResult.notes}
                <p class="bf-upd-notes" title={updateResult.notes}>{updateResult.notes}</p>
              {/if}
            </div>
          {:else}
            <div class="bf-upd-row bf-upd-err" data-testid="settings-update-status">
              <span class="bf-upd-err-msg" title={updateResult.error ?? ''}>
                {getUpdateErrorLabel(updateResult.errorCode)}
              </span>
              <span class="bf-upd-actions">
                {#if updateResult.errorCode === 'login-required' && updateResult.provider && updateResult.releaseUrl}
                  <button
                    type="button"
                    class="bf-upd-link"
                    data-testid="settings-update-open-releases-btn"
                    onclick={() => void handleOpenReleaseUrl()}
                  >
                    {isEn() ? 'Open releases' : '打开版本页'}
                  </button>
                {/if}
                <button
                  type="button"
                  class="bf-upd-link"
                  data-testid="settings-update-retry-btn"
                  onclick={() => void handleCheckUpdate()}
                >
                  {t('重试')}
                </button>
              </span>
            </div>
          {/if}
        {/if}
      </div>
    </aside>

    <section class="bf-body">
      <header class="bf-head">
        <h3>{currentNav?.label ?? t('设置')}</h3>
        <button type="button" class="bf-x" aria-label={t('关闭设置')} onclick={closeModal}>×</button>
      </header>

      <div class="bf-cnt">
        {#if activeSection === 'prefs'}
          <PrefsSettingsPane />
        {:else if activeSection === 'accounts'}
          <AgentAccountsPane
            initialSubTab={accountsInitialSubTab}
            onNavigateSection={handleNavigate}
          />
        {:else if activeSection === 'permissions'}
          <BotExecPermsPane projId={resolvedProjId} />
        {:else if activeSection === 'security'}
          <SecuritySettingsPane projId={resolvedProjId} />
        {:else if activeSection === 'vault'}
          <VaultSettingsPane />
        {:else}
          <StorageImportPane onNavigateSection={handleNavigate} />
        {/if}
      </div>
    </section>
  </div>
</ModalShell>
