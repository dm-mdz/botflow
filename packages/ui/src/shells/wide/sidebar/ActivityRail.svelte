<script lang="ts">
  import { t } from '../../../lib/i18n/index.svelte';
  import { accountStore } from '../../../bindings/account.svelte';
  import { chatStore } from '../../../bindings/chat.svelte';
  import { pluginsStore } from '../../../bindings/plugins.svelte';
  import { prefsStore, type RailSide } from '../../../bindings/prefs.svelte';
  import { routerStore, type SettingsTab } from '../../../bindings/router.svelte';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import { AccountAvatar } from '../../../components/common';
  import { UiIcon } from '../../../components/common';
  import { resolvePluginIcon } from '../../../components/settings';
  import ActivityRailBrandBtn from './ActivityRailBrandBtn.svelte';
  import ProfileMenu from './ProfileMenu.svelte';
  import QuotaPopover from './QuotaPopover.svelte';
  import {
    buildRailLeadSlides,
    createRailDragController,
    sortRailNav,
    sortRailPlugins,
    type PrimaryPageSection,
    type PrimarySection,
    type RailDropIndicator,
    type RailLeadSlide,
    type RailNavItem,
    type RailZone,
  } from './rail_items';
  import './activity_rail.css';

  interface Props {
    activeSection?: PrimarySection;
    activeProjId?: number | null;
    homeProjScope?: number | null;
    activePluginId?: string | null;
    railSide?: RailSide;
    companionEnabled?: boolean;
    onSelectHome?: () => void;
    onSelectProjectHome?: (projId: number) => void;
    onSelectChat?: () => void;
    onSelectSection?: (section: PrimaryPageSection) => void;
    onSelectPlugin?: (pluginId: string) => void;
    onOpenAccount?: () => void;
    onOpenSettings?: (tab?: SettingsTab) => void;
    onToggleCompanion?: (next: boolean) => void;
    onQuit?: () => void;
  }

  let {
    activeSection,
    activeProjId,
    activePluginId,
    railSide,
    companionEnabled,
    onSelectHome,
    onSelectChat,
    onSelectSection,
    onSelectPlugin,
    onOpenAccount,
    onOpenSettings,
    onToggleCompanion,
    onQuit,
  }: Props = $props();

  let openPopup = $state<'quota' | 'profile' | null>(null);
  let quotaBtnEl: HTMLButtonElement | undefined = $state();
  let profileBtnEl: HTMLButtonElement | undefined = $state();
  let dragZone = $state<RailZone | null>(null);
  let dragId = $state<string | null>(null);
  let dropIndicator = $state<RailDropIndicator | null>(null);

  const effectiveSection = $derived<PrimarySection>(activeSection ?? routerStore.activePane);
  const effectiveProjId = $derived.by<number | null>(() => {
    const cand = activeProjId !== undefined ? activeProjId : routerStore.projId || null;
    if (cand && workspaceStore.getProject(cand)) return cand;
    return workspaceStore.projects.find((p) => !p.archived)?.id ?? workspaceStore.projects[0]?.id ?? null;
  });
  const effectivePluginId = $derived(activePluginId !== undefined ? activePluginId : routerStore.activePluginId);
  const effectiveCompanion = $derived(companionEnabled ?? prefsStore.showCompanion);

  const navItems = $derived(sortRailNav(prefsStore.railPrimaryOrder));
  const pluginItems = $derived(sortRailPlugins(pluginsStore.enabledPlugins, prefsStore.railPluginOrder));
  const accountLoggedIn = $derived(accountStore.enrolled);

  const leadSlides = $derived<RailLeadSlide[]>(
    buildRailLeadSlides(workspaceStore.projects, (pid) => workspaceStore.botsByProject(pid)),
  );

  const currentProject = $derived(
    effectiveProjId ? (workspaceStore.getProject(effectiveProjId) ?? null) : null,
  );
  const managerBot = $derived.by(() => {
    if (!effectiveProjId) return null;
    const bots = workspaceStore.botsByProject(effectiveProjId);
    const mgrId = currentProject?.managerBotId;
    return (
      (mgrId ? bots.find((b) => b.id === mgrId) : null) ??
      bots.find((b) => b.isManager) ??
      bots[0] ??
      null
    );
  });

  function closePopups(): void { openPopup = null; }
  const railDnd = createRailDragController({
    getZoneIds: (zone) => (zone === 'primary' ? navItems.map((it) => it.id) : pluginItems.map((it) => it.id)),
    getDragZone: () => dragZone,
    setDragZone: (z) => { dragZone = z; },
    getDragId: () => dragId,
    setDragId: (id) => { dragId = id; },
    getIndicator: () => dropIndicator,
    setIndicator: (ind) => { dropIndicator = ind; },
    onCommitOrder: (zone, next) => {
      if (zone === 'primary') prefsStore.setRailPrimaryOrder(next);
      else prefsStore.setRailPluginOrder(next);
    },
  });

  function handleBrandClick(): void {
    closePopups();
    if (onSelectHome) {
      onSelectHome();
    } else {
      routerStore.homeScopeAll = true;
      routerStore.navigate('home');
    }
  }

  function handlePrimaryClick(item: RailNavItem): void {
    closePopups();
    if (item.kind === 'chat') {
      if (effectiveSection === 'chat') {
        prefsStore.setSidebarOpen(!prefsStore.sidebarOpen);
        return;
      }
      if (!prefsStore.sidebarOpen) prefsStore.setSidebarOpen(true);
      if (onSelectChat) {
        onSelectChat();
        return;
      }
      routerStore.homeScopeAll = false;
      if (routerStore.convId <= 0 && effectiveProjId) {
        const targetBot = managerBot ?? workspaceStore.botsByProject(effectiveProjId)[0] ?? null;
        if (targetBot) {
          const convId = chatStore.resolveDirectConvId(
            targetBot.id, effectiveProjId, targetBot.dmConvId, targetBot.name,
          );
          routerStore.projId = effectiveProjId;
          routerStore.selectedBotId = targetBot.id;
          routerStore.convId = convId;
          void chatStore.loadHistory(convId).catch(() => undefined);
        }
      }
      routerStore.navigate('chat');
    } else if (item.section) {
      if (onSelectSection) onSelectSection(item.section);
      else routerStore.navigate(item.section);
    }
  }

  function handlePluginClick(pluginId: string): void {
    closePopups();
    if (onSelectPlugin) onSelectPlugin(pluginId);
    else {
      routerStore.activePluginId = pluginId;
      routerStore.navigate('plugin');
    }
  }

  function isNavActive(item: RailNavItem): boolean {
    if (item.kind === 'chat') return effectiveSection === 'chat';
    return item.section ? effectiveSection === item.section : false;
  }

  function isPluginActive(pluginId: string): boolean {
    return effectiveSection === 'plugin' && effectivePluginId === pluginId;
  }

  const effectiveRailSide = $derived<RailSide>(railSide ?? prefsStore.railSide);
</script>

<nav class="bf-rail" data-rail-side={effectiveRailSide} aria-label={t('主导航栏')}>
  <div class="bf-rail-pin-top" data-testid="rail-pinned-brand">
    <ActivityRailBrandBtn
      {leadSlides}
      {effectiveProjId}
      isHomeActive={effectiveSection === 'home'}
      onBrandClick={handleBrandClick}
    />
  </div>

  <div class="bf-rail-scroll" data-testid="rail-scroll-region">
    <div class="bf-grp bf-rail-top-grp">

    <div class="bf-rail-zone" role="group" data-testid="rail-primary-zone" {...railDnd.zoneBindings('primary')}>
      {#each navItems as item (item.id)}
        {@const active = isNavActive(item)}
        <button
          type="button"
          class="bf-btn"
          class:is-active={active}
          class:is-dragging={dragZone === 'primary' && dragId === item.id}
          class:is-drop-before={dropIndicator?.zone === 'primary' && dropIndicator.targetId === item.id && dropIndicator.position === 'before'}
          class:is-drop-after={dropIndicator?.zone === 'primary' && dropIndicator.targetId === item.id && dropIndicator.position === 'after'}
          title={t(item.label)}
          aria-label={t(item.label)}
          data-testid="rail-{item.id}-btn"
          {...railDnd.itemBindings('primary', item.id)}
          onclick={() => handlePrimaryClick(item)}
        >
          <UiIcon name={item.icon} size={18} filled={active} />
        </button>
      {/each}
    </div>

    {#if pluginItems.length > 0}
      <div class="bf-rail-sep" role="separator" aria-orientation="horizontal" data-testid="rail-plugin-divider"></div>

      <div class="bf-rail-zone" role="group" data-testid="rail-plugin-zone" {...railDnd.zoneBindings('plugin')}>
        {#each pluginItems as plugin (plugin.id)}
          {@const active = isPluginActive(plugin.id)}
          {@const iconName = resolvePluginIcon(plugin.id)}
          <button
            type="button"
            class="bf-btn"
            class:is-active={active}
            class:is-dragging={dragZone === 'plugin' && dragId === plugin.id}
            class:is-drop-before={dropIndicator?.zone === 'plugin' && dropIndicator.targetId === plugin.id && dropIndicator.position === 'before'}
            class:is-drop-after={dropIndicator?.zone === 'plugin' && dropIndicator.targetId === plugin.id && dropIndicator.position === 'after'}
            title={t(plugin.name)}
            aria-label={t(plugin.name)}
            data-testid="rail-plugin-{plugin.id}-btn"
            {...railDnd.itemBindings('plugin', plugin.id)}
            onclick={() => handlePluginClick(plugin.id)}
          >
            {#if iconName === 'dao'}
              <span class="bf-rail-wordmark" aria-hidden="true">dao</span>
            {:else if iconName === 'dao-code' || iconName === 'dao-video' || iconName === 'dao-novel' || iconName === 'dao-ops' || iconName === 'dao-botflow'}
              <UiIcon name={iconName} size={20} strokeWidth={active ? 1.85 : 1.5} />
            {:else}
              <UiIcon name={iconName} size={18} filled={active} />
            {/if}
          </button>
        {/each}
      </div>
    {/if}
  </div>

  <div class="bf-grp bf-rail-bottom-grp">
    <button
      bind:this={quotaBtnEl}
      type="button"
      class="bf-btn"
      class:is-active={openPopup === 'quota'}
      title={t('账号额度')}
      aria-label={t('账号额度')}
      aria-expanded={openPopup === 'quota'}
      data-testid="rail-quota-btn"
      onclick={() => (openPopup = openPopup === 'quota' ? null : 'quota')}
    >
      <UiIcon name="pie-chart" size={18} filled={openPopup === 'quota'} />
    </button>

    <button
      bind:this={profileBtnEl}
      type="button"
      class="bf-avatar-btn"
      class:is-active={openPopup === 'profile'}
      title={accountLoggedIn ? `${accountStore.accountName} · ${t('个人与设置')}` : t('个人与设置')}
      aria-label={t('个人与设置')}
      aria-expanded={openPopup === 'profile'}
      data-testid="rail-user-btn"
      onclick={() => (openPopup = openPopup === 'profile' ? null : 'profile')}
    >
      <AccountAvatar size={30} bareInitial={true} />
      {#if accountLoggedIn}
        <span class="bf-avatar-dot" data-testid="rail-user-online-dot"></span>
      {/if}
    </button>
  </div>
  </div>
</nav>

<QuotaPopover
  open={openPopup === 'quota'}
  triggerEl={quotaBtnEl ?? null}
  onClose={closePopups}
  onOpenUsage={() => (onSelectSection ? onSelectSection('usage') : routerStore.navigate('usage'))}
  onOpenSettings={() => (onOpenSettings ? onOpenSettings('accounts') : routerStore.openSettings('accounts'))}
/>
<ProfileMenu
  open={openPopup === 'profile'}
  triggerEl={profileBtnEl ?? null}
  companionEnabled={effectiveCompanion}
  onClose={closePopups}
  onToggleCompanion={(next) => {
    if (onToggleCompanion) onToggleCompanion(next);
    else prefsStore.setShowCompanion(next);
  }}
  onOpenAccount={() => (onOpenAccount ? onOpenAccount() : (routerStore.accountLoginOpen = true))}
  onOpenSettings={() => (onOpenSettings ? onOpenSettings('prefs') : routerStore.openSettings('prefs'))}
  {onQuit}
/>
