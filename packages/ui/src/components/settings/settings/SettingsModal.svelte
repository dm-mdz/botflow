<script lang="ts">
  import './settings_shared.css';
  import './settings_modal.css';
  import { untrack } from 'svelte';
  import uiPkg from '../../../../package.json';
  import {
    checkLatestRelease,
    formatAppUpdateErrorLabel,
    type UpdateCheckResult,
  } from '../../../lib/app_updater';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { getHostPlatform, hostBridge, isControlOnlyHost, isTouchTabletHost, readWindowBfHost } from '../../../app/host_platform_adapter';
  import { connStore } from '../../../bindings/conn.svelte';
  import {
    normalizeSettingsTab,
    routerStore,
    type CanonicalSettingsTab,
    type SettingsTab,
  } from '../../../bindings/router.svelte';
  import { vaultStore } from '../../../bindings/vault.svelte';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import type { IconName } from '../../common';
  import { ModalShell } from '../../common';
  import { UiIcon } from '../../common';
  import BotExecPermsPane, { type PermissionsSubTab } from './BotExecPermsPane.svelte';
  import PrefsSettingsPane from './PrefsSettingsPane.svelte';
  import SecuritySettingsPane from './SecuritySettingsPane.svelte';
  import StorageImportPane from './StorageImportPane.svelte';
  import VaultSettingsPane from './VaultSettingsPane.svelte';
  import UsagePane from '../usage/UsagePane.svelte';

  export type SettingsSectionId = CanonicalSettingsTab;
  type ActiveSettingsView = SettingsSectionId | 'quota';

  interface Props {
    open?: boolean;
    projId?: number | null;
    initialSection?: SettingsTab;
    onClose?: () => void;
    onNavigateSection?: (sec: 'usage' | 'files') => void;
  }

  const APP_VERSION = uiPkg.version || '3.1.0';

  const navItems = $derived<
    ReadonlyArray<{ id: SettingsSectionId; label: string; icon: IconName }>
  >([
    { id: 'prefs', label: t('通用'), icon: 'sliders' },
    { id: 'permissions', label: t('模型与权限'), icon: 'bot' },
    { id: 'security', label: t('安全'), icon: 'shield' },
    { id: 'vault', label: t('密码保险箱'), icon: 'lock' },
    { id: 'storage', label: t('数据与备份'), icon: 'database' },
  ]);

  const portraitNavItems = $derived<
    ReadonlyArray<{ id: ActiveSettingsView; label: string; icon: IconName }>
  >([
    ...navItems,
    { id: 'quota', label: isEn() ? 'Account Quota' : '账号额度', icon: 'gauge' },
  ]);

  function readPortraitNarrow(): boolean {
    if (typeof window === 'undefined' || typeof window.matchMedia !== 'function') return false;
    if (window.matchMedia('(max-width: 640px)').matches) return true;
    if ((isControlOnlyHost() || isTouchTabletHost()) && window.matchMedia('(orientation: portrait) and (max-width: 819px)').matches) return true;
    return false;
  }

  function readShellPhonePortrait(): boolean {
    return typeof document !== 'undefined' && document.documentElement?.dataset?.shellMode === 'phone_portrait';
  }

  let { open, projId, initialSection, onClose, onNavigateSection }: Props = $props();

  let isShellPhonePortrait = $state(readShellPhonePortrait());
  $effect(() => {
    if (typeof document === 'undefined' || typeof MutationObserver === 'undefined') return;
    const sync = (): void => { isShellPhonePortrait = readShellPhonePortrait(); };
    sync();
    const obs = new MutationObserver(sync);
    obs.observe(document.documentElement, { attributes: true, attributeFilter: ['data-shell-mode'] });
    return () => obs.disconnect();
  });

  const isOpen = $derived(open !== undefined ? open : routerStore.settingsOpen && !isShellPhonePortrait);
  const resolvedProjId = $derived<number | null>(
    projId !== undefined
      ? projId
      : routerStore.projId > 0
        ? routerStore.projId
        : (workspaceStore.projects[0]?.id ?? null),
  );
  let permsInitialSubTab = $state<PermissionsSubTab>('bots');

  const canCheckAppUpdate = $derived(
    !isControlOnlyHost() && !isTouchTabletHost() && !['ios', 'ipad', 'android', 'android_tablet', 'harmonyos'].includes(getHostPlatform()),
  );
  const isPhoneControlHost = $derived.by(() => {
    const ff = String(readWindowBfHost()?.formFactor ?? '').trim().toLowerCase();
    if (ff === 'phone' || ff === 'tablet') return ff === 'phone';
    const plat = getHostPlatform();
    return plat === 'ios' || plat === 'android' || plat === 'harmonyos';
  });

  let activeSection = $state<ActiveSettingsView>('prefs');
  let isPortraitNarrow = $state(readPortraitNarrow());
  let mobileDetailOpen = $state(false);
  let checkingUpdate = $state(false);
  let updateResult = $state<UpdateCheckResult | null>(null);

  $effect(() => {
    if (typeof window === 'undefined' || typeof window.matchMedia !== 'function') return;
    const mqNarrow = window.matchMedia('(max-width: 640px)');
    const mqPortrait = window.matchMedia('(orientation: portrait) and (max-width: 819px)');
    const onChange = (): void => {
      const next = readPortraitNarrow();
      isPortraitNarrow = next;
      if (!next && activeSection === 'quota') {
        activeSection = 'prefs';
      }
    };
    mqNarrow.addEventListener('change', onChange);
    mqPortrait.addEventListener('change', onChange);
    return () => {
      mqNarrow.removeEventListener('change', onChange);
      mqPortrait.removeEventListener('change', onChange);
    };
  });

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

  let wasOpen = false;

  $effect(() => {
    const currentlyOpen = isOpen;
    if (currentlyOpen && !wasOpen) {
      wasOpen = true;
      untrack(() => {
        const rawTarget = initialSection ?? routerStore.settingsTab;
        const nextSection = normalizeSettingsTab(rawTarget);
        permsInitialSubTab = rawTarget === 'proxy' ? 'proxy' : rawTarget === 'accounts' ? 'harness' : 'bots';
        isPortraitNarrow = readPortraitNarrow();
        activeSection = nextSection;
        mobileDetailOpen = Boolean(initialSection);
      });
    } else if (!currentlyOpen && wasOpen) {
      wasOpen = false;
      untrack(() => {
        mobileDetailOpen = false;
      });
    }
  });

  $effect(() => {
    if (!isOpen) return;
    void vaultStore.version;
    if (connStore.status === 'connected') {
      untrack(() => void vaultStore.refresh().catch(() => undefined));
    }
  });

  const displayNavItems = $derived(isPortraitNarrow ? portraitNavItems : navItems);
  const currentNav = $derived(
    displayNavItems.find((item) => item.id === activeSection) ?? displayNavItems[0],
  );

  function closeModal(): void {
    mobileDetailOpen = false;
    if (onClose) onClose();
    else routerStore.settingsOpen = false;
  }

  function selectSection(id: ActiveSettingsView): void {
    activeSection = id;
    if (id === 'permissions') permsInitialSubTab = 'bots';
    if (isPortraitNarrow) mobileDetailOpen = true;
    if (open === undefined && id !== 'quota') {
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
  <div
    class="bf-set"
    class:is-mobile-portrait={isPortraitNarrow}
    class:is-mobile-detail={isPortraitNarrow && mobileDetailOpen}
    data-testid="settings-modal"
    data-mobile-view={isPortraitNarrow ? (mobileDetailOpen ? 'detail' : 'menu') : 'desktop'}
  >
    <aside class="bf-nav" aria-label={t('设置')} data-testid="settings-mobile-menu">
      <div class="bf-nav-head">
        <h2 class="bf-title">{t('设置')}</h2>
        <button type="button" class="bf-set-x bf-nav-x" aria-label={t('关闭设置')} onclick={closeModal}>×</button>
      </div>
      <div class="bf-set-list" data-portrait-grouped={isPortraitNarrow ? 'true' : undefined}>
        {#each displayNavItems as item (item.id)}
          <button
            type="button"
            class="bf-nb"
            class:is-active={activeSection === item.id}
            data-testid="settings-nav-{item.id}"
            onclick={() => selectSection(item.id)}
          >
            <span class="bf-nb-lead">
              <UiIcon name={item.icon} size={isPortraitNarrow ? 18 : 15} />
              <span>{item.label}</span>
            </span>
            <span class="bf-nb-tail">
              {#if item.id === 'vault'}
                <span class="bf-nb-badge" data-testid="settings-nav-vault-badge">{vaultStore.count}</span>
              {/if}
              <span class="bf-nb-chev" aria-hidden="true">
                <UiIcon name="chevron-right" size={14} />
              </span>
            </span>
          </button>
        {/each}
      </div>
      <div class="bf-ver" data-testid="settings-app-version">
        <div class="bf-ver-top">
          <div class="bf-ver-meta">
            <span class="bf-ver-brand">BotFlow</span>
            <span data-testid="settings-app-edition">
              {isControlOnlyHost()
                ? isPhoneControlHost
                  ? isEn() ? `v${APP_VERSION} · Control-only (Phone)` : `v${APP_VERSION} · 纯控制端（手机）`
                  : isEn() ? `v${APP_VERSION} · Control-only (Tablet)` : `v${APP_VERSION} · 纯控制端（平板）`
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
                {formatAppUpdateErrorLabel(updateResult.errorCode, isEn(), { localFeed: true, networkFallback: t('网络不可达') })}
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

    <section class="bf-body" data-testid="settings-mobile-detail">
      <header class="bf-set-head">
        <div class="bf-set-head-lead">
          <button
            type="button"
            class="bf-set-back"
            aria-label={isEn() ? 'Back to settings menu' : '返回设置菜单'}
            data-testid="settings-mobile-back-btn"
            onclick={() => (mobileDetailOpen = false)}
          >
            <UiIcon name="arrow-left" size={16} />
          </button>
          <h3>{currentNav?.label ?? t('设置')}</h3>
        </div>
        <button type="button" class="bf-set-x" aria-label={t('关闭设置')} onclick={closeModal}>×</button>
      </header>

      <div class="bf-cnt">
        {#if activeSection === 'prefs'}
          <PrefsSettingsPane showVersionCard={isPortraitNarrow && canCheckAppUpdate} />
        {:else if activeSection === 'permissions'}
          <BotExecPermsPane projId={resolvedProjId} initialSubTab={permsInitialSubTab} />
        {:else if activeSection === 'security'}
          <SecuritySettingsPane projId={resolvedProjId} />
        {:else if activeSection === 'vault'}
          <VaultSettingsPane />
        {:else if activeSection === 'quota'}
          <UsagePane />
        {:else}
          <StorageImportPane onNavigateSection={handleNavigate} />
        {/if}
      </div>
    </section>
  </div>
</ModalShell>
