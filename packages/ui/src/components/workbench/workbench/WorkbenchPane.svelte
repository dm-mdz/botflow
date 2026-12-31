<script lang="ts">
  import './workbench_pane.css';
  import { untrack, type Snippet } from 'svelte';
  import { t } from '../../../lib/i18n/index.svelte';
  import { isControlOnlyHost } from '../../../app/host_platform_adapter';
  import { accountStore } from '../../../bindings/account.svelte';
  import { clusterStore } from '../../../bindings/cluster.svelte';
  import { mediaPreviewStore } from '../../../bindings/media_preview.svelte';
  import { prefsStore } from '../../../bindings/prefs.svelte';
  import { remoteDeskStore } from '../../../bindings/remote_desk.svelte';
  import { routerStore, type WorkbenchTab } from '../../../bindings/router.svelte';
  import { workspaceStore, type BotItem } from '../../../bindings/workspace.svelte';
  import { BotAvatar, ErrorFallback, resolveBotHeroStatus, UiIcon } from '../../common';
  import BotComputerLaunchpad from './BotComputerLaunchpad.svelte';
  import BotDevicesTab from './BotDevicesTab.svelte';
  import BotDynamicTab from './BotDynamicTab.svelte';
  import BotLibraryTab from './BotLibraryTab.svelte';
  import BrowserTab from './BrowserTab.svelte';
  import DiffTab from './DiffTab.svelte';
  import MediaPreviewTab from './MediaPreviewTab.svelte';
  import TerminalTab from './TerminalTab.svelte';
  import {
    attachWorkbenchResize,
    clampWorkbenchWidth,
    COMPUTER_TOOLS,
    DRAWER_PILLS,
    isComputerToolTab,
    openWorkbenchBotChat,
    resolveDefaultRemoteDeviceId,
    resolveInitialComputerView,
    resolveInitialSection,
    resolveWorkbenchBot,
    WORKBENCH_MAX_WIDTH,
    WORKBENCH_MIN_WIDTH,
    type ComputerView,
    type DrawerSection,
  } from './workbench_pane_helpers';

  interface Props {
    activeTab?: WorkbenchTab;
    projId?: number | null;
    activeBot?: BotItem | null;
    portraitMode?: boolean;
    hideHeader?: boolean;
    onSelectTab?: (tab: WorkbenchTab) => void;
    onClose?: () => void;
    onOpenRemoteDesk?: (deviceId: string) => void;
    onOpenPreviewUrl?: (url: string, title?: string) => void;
    customTabContent?: Snippet<[WorkbenchTab]>;
  }

  let {
    activeTab,
    projId,
    activeBot = null,
    portraitMode = false,
    hideHeader = false,
    onSelectTab,
    onClose,
    onOpenRemoteDesk,
    onOpenPreviewUrl,
    customTabContent,
  }: Props = $props();

  const resolvedTab = $derived<WorkbenchTab>(activeTab ?? routerStore.workbenchTab);
  const resolvedProjId = $derived<number | null>(
    projId !== undefined
      ? projId
      : routerStore.projId > 0
        ? routerStore.projId
        : (workspaceStore.projects.find((p) => !p.archived)?.id ??
            workspaceStore.projects[0]?.id ??
            null),
  );

  let panelWidth = $state(clampWorkbenchWidth(prefsStore.workbenchWidth || 340));
  let fullscreen = $state(false);
  let dragging = $state(false);
  let detachResize: (() => void) | null = null;
  let section = $state<DrawerSection>(untrack(() => resolveInitialSection(resolvedTab)));
  let computerView = $state<ComputerView>(untrack(() => resolveInitialComputerView(resolvedTab)));
  let remoteTargetDeviceId = $state<string>('');
  let remoteTermDeviceId = $state<string>('');
  let pendingBrowserUrl = $state<string | null>(null);
  let lastObservedTab: WorkbenchTab = untrack(() => resolvedTab);
  let pendingInternalTab: WorkbenchTab | null = null;

  const resolvedBot = $derived(resolveWorkbenchBot(activeBot, resolvedProjId));
  const activeToolMeta = $derived(COMPUTER_TOOLS.find((item) => item.id === computerView) ?? null);
  const heroStatus = $derived(resolveBotHeroStatus(resolvedBot));
  const isCompactTop = $derived(fullscreen || section === 'preview');

  $effect(() => {
    const current = resolvedTab;
    if (current === lastObservedTab) return;
    lastObservedTab = current;
    if (pendingInternalTab !== null && current === pendingInternalTab) {
      pendingInternalTab = null;
      return;
    }
    pendingInternalTab = null;
    untrack(() => {
      if (current === 'preview') section = 'preview';
      else if (current === 'library') section = 'library';
      else if (current === 'computer') {
        section = 'computer';
        computerView = 'home';
      } else if (isComputerToolTab(current)) {
        section = 'computer';
        computerView = current;
      } else {
        section = 'dynamic';
      }
    });
  });

  function notifyHostTab(nextTab: WorkbenchTab): void {
    if (resolvedTab === nextTab) return;
    pendingInternalTab = nextTab;
    if (onSelectTab) onSelectTab(nextTab);
    else routerStore.workbenchTab = nextTab;
  }

  function handleClose(): void {
    fullscreen = false;
    routerStore.workbenchFullscreen = false;
    if (onClose) onClose();
    else routerStore.workbenchOpen = false;
  }

  function stopDrag(): void {
    detachResize?.();
    detachResize = null;
    dragging = false;
  }

  function handleResizeDown(ev: PointerEvent): void {
    if (fullscreen) return;
    stopDrag();
    dragging = true;
    detachResize = attachWorkbenchResize(
      ev,
      panelWidth,
      (w) => {
        panelWidth = w;
        prefsStore.set('workbenchWidth', w);
      },
      stopDrag,
    );
  }

  function handleResizeKey(ev: KeyboardEvent): void {
    if (fullscreen || (ev.key !== 'ArrowLeft' && ev.key !== 'ArrowRight')) return;
    ev.preventDefault();
    const next = clampWorkbenchWidth(panelWidth + (ev.key === 'ArrowLeft' ? 20 : -20));
    panelWidth = next;
    prefsStore.set('workbenchWidth', next);
  }

  function openComputer(view: ComputerView = 'home', opts?: { initialUrl?: string }): void {
    section = 'computer';
    computerView = view;
    if (view === 'browser' && opts?.initialUrl) {
      pendingBrowserUrl = opts.initialUrl;
    }
    if (view === 'remote' && !remoteTargetDeviceId) {
      remoteTargetDeviceId = resolveDefaultRemoteDeviceId();
    }
    if (view !== 'home') notifyHostTab(view);
    else notifyHostTab('computer');
  }

  function launchAfarRemoteDesk(deviceId?: string): void {
    const targetId = resolveDefaultRemoteDeviceId(deviceId);
    remoteTargetDeviceId = targetId;
    if (!targetId) return;
    const node = clusterStore.nodes.find((n) => n.deviceId === targetId);
    void remoteDeskStore
      .openAfarRemoteDesk({
        targetDeviceId: targetId,
        hostDeviceName: node?.name || targetId,
        viewerDeviceId: clusterStore.status.localDeviceId || 'desktop_viewer',
        viewerName: accountStore.accountName || 'BotFlow Desktop',
        viewerFormFactor: isControlOnlyHost() ? 'tablet' : 'desktop',
        presentation: 'mini_centered',
      })
      .catch(() => undefined);
  }

  function openRemoteCanvas(deviceId?: string): void {
    const targetId = resolveDefaultRemoteDeviceId(deviceId);
    if (onOpenRemoteDesk) {
      if (targetId) onOpenRemoteDesk(targetId);
      return;
    }
    launchAfarRemoteDesk(targetId);
    openComputer('devices');
  }

  function openDeviceTerminal(deviceId?: string): void {
    remoteTermDeviceId = (deviceId ?? '').trim();
    openComputer('terminal');
  }

  type VisibleWorkbenchPillId = 'dynamic' | 'library' | 'computer';
  const visibleDrawerPills = DRAWER_PILLS.filter(
    (pill): pill is { id: VisibleWorkbenchPillId; label: string } => pill.id !== 'vault',
  );

  function switchSection(next: VisibleWorkbenchPillId): void {
    section = next;
    if (next === 'computer') {
      computerView = 'home';
      notifyHostTab('computer');
    } else {
      notifyHostTab(next);
    }
  }

  function handleClosePreview(): void {
    mediaPreviewStore.clearWorkbenchFile();
    handleClose();
    if (section === 'preview' && routerStore.workbenchTab === 'preview') {
      section = 'dynamic';
      notifyHostTab('dynamic');
    }
  }

  function handleOpenBotChat(): void {
    if (portraitMode) {
      handleClose();
      return;
    }
    if (!resolvedBot) return;
    if (fullscreen) {
      fullscreen = false;
      routerStore.workbenchFullscreen = false;
    }
    void openWorkbenchBotChat(resolvedBot, resolvedProjId);
  }

  $effect(() => {
    void onOpenPreviewUrl;
  });

  function toggleFullscreen(): void {
    fullscreen = !fullscreen;
    routerStore.workbenchFullscreen = fullscreen;
  }

  $effect(() => () => stopDrag());
</script>

<svelte:window onkeydown={(e) => { if (e.key === 'Escape' && fullscreen) { fullscreen = false; routerStore.workbenchFullscreen = false; } }} />

<aside class="bf-workbench" class:is-fullscreen={fullscreen} class:is-portrait={portraitMode} style:width={fullscreen || portraitMode ? undefined : `${panelWidth}px`} aria-label={t('Bot 私有空间与工作台')} data-testid="workbench-pane">
  {#if !fullscreen && !portraitMode}
    <!-- svelte-ignore a11y_no_noninteractive_tabindex, a11y_no_noninteractive_element_interactions -->
    <div class="bf-resize-handle" class:is-dragging={dragging} role="separator" aria-orientation="vertical" aria-label={t('调整工作台宽度')} aria-valuemin={WORKBENCH_MIN_WIDTH} aria-valuemax={WORKBENCH_MAX_WIDTH} aria-valuenow={panelWidth} tabindex="0" onpointerdown={handleResizeDown} onkeydown={handleResizeKey} data-testid="workbench-resize-handle"></div>
  {/if}

  <div class="bf-wb-inner">
    {#if !hideHeader}
      <header class="bf-wb-top" class:is-compact={isCompactTop}>
        {#if resolvedBot}
          <button type="button" class="bf-wb-bot-btn" title={t('回到与 {name} 的对话', { name: resolvedBot.name })} aria-label={t('回到与 {name} 的对话', { name: resolvedBot.name })} data-testid="workbench-bot-chat-btn" onclick={handleOpenBotChat}>
            <BotAvatar botId={resolvedBot.id} name={resolvedBot.name} vendor={resolvedBot.vendor} status={heroStatus} showStatus={true} size={isCompactTop ? 28 : 56} showProps={true} interactive={!isCompactTop} />
            {#if !isCompactTop}<span class="bf-wb-bot-name">{resolvedBot.name}</span>{/if}
          </button>
        {:else}
          <div class="bf-wb-bot-name">{isCompactTop ? 'Bot' : t('Bot 私有空间')}</div>
        {/if}

        <div class="bf-wb-pills" role="tablist" aria-label={t('Bot 私有视图')}>
          {#each visibleDrawerPills as pill (pill.id)}
            <button type="button" role="tab" class="bf-wb-pill" class:is-active={section === pill.id} aria-selected={section === pill.id} data-testid="wb-pill-{pill.id}" onclick={() => switchSection(pill.id)}>{t(pill.label)}</button>
          {/each}
        </div>

        <div class="bf-wb-top-acts">
          {#if !portraitMode}
            <button type="button" class="bf-wb-act" class:is-on={fullscreen} title={fullscreen ? t('退出全屏 (Esc)') : t('全屏展开')} aria-label={fullscreen ? t('退出全屏') : t('全屏展开')} data-testid="workbench-fullscreen-btn" onclick={toggleFullscreen}>
              <UiIcon name={fullscreen ? 'minimize' : 'maximize'} size={14} />
            </button>
          {/if}
          <button type="button" class="bf-wb-act" title={t('收起右侧抽屉')} aria-label={t('收起工作台')} data-testid={portraitMode ? 'phone-bot-space-close' : undefined} onclick={handleClose}>
            <UiIcon name="x" size={14} />
          </button>
        </div>
      </header>
    {/if}

    {#if section === 'computer' && computerView !== 'home'}
      <div class="bf-wb-toolbar">
        <button type="button" class="bf-wb-back" data-testid="computer-back-btn" onclick={() => openComputer(computerView === 'remote' ? 'devices' : 'home')}>
          <UiIcon name="arrow-left" size={13} />
          <span>{t(computerView === 'remote' ? '远程控制' : (activeToolMeta?.label ?? '电脑'))}</span>
        </button>
        <div class="bf-wb-qbar" role="tablist" aria-label={t('快速切换电脑工具')}>
          {#each COMPUTER_TOOLS as tool (tool.id)}
            <button type="button" role="tab" class="bf-wb-qbtn" class:is-active={computerView === tool.id} aria-selected={computerView === tool.id} title={t(tool.label)} aria-label={t(tool.label)} data-testid="workbench-tab-{tool.id}" onclick={() => openComputer(tool.id)}>
              <UiIcon name={tool.icon} size={14} />
            </button>
          {/each}
        </div>
      </div>
    {/if}

    <div class="bf-wb-body">
      <svelte:boundary>
        {#if customTabContent}
          {@render customTabContent(resolvedTab)}
        {:else if section === 'preview'}
          <MediaPreviewTab file={mediaPreviewStore.workbenchFile} projId={resolvedProjId} onClose={handleClosePreview} />
        {:else if section === 'dynamic'}
          <BotDynamicTab projId={resolvedProjId} bot={resolvedBot} onOpenComputer={openComputer} />
        {:else if section === 'library'}
          <BotLibraryTab projId={resolvedProjId} bot={resolvedBot} />
        {:else if computerView === 'home'}
          <BotComputerLaunchpad bot={resolvedBot} onOpenTool={(tool, opts) => openComputer(tool, opts)} />
        {:else if computerView === 'terminal'}
          <TerminalTab projId={resolvedProjId ?? 0} targetDeviceId={remoteTermDeviceId} />
        {:else if computerView === 'browser'}
          <BrowserTab projId={resolvedProjId ?? 0} initialUrl={pendingBrowserUrl} onInitialUrlConsumed={() => (pendingBrowserUrl = null)} />
        {:else if computerView === 'diff'}
          <DiffTab projId={resolvedProjId} />
        {:else if computerView === 'devices'}
          <BotDevicesTab botId={resolvedBot?.id ?? 0} onOpenRemoteCanvas={openRemoteCanvas} onOpenTerminal={openDeviceTerminal} />
        {:else if computerView === 'remote'}
          <div class="bf-wb-empty" data-testid="workbench-afar-launch-card">
            <p>{t('远程桌面窗口已通过 Afar 独立视图启动')}</p>
            <button type="button" class="bf-wb-back" data-testid="workbench-afar-reopen-btn" onclick={() => launchAfarRemoteDesk(remoteTargetDeviceId)}>
              <UiIcon name="monitor" size={14} />
              <span>{t('打开远程桌面')}</span>
            </button>
          </div>
        {:else}
          <BotComputerLaunchpad bot={resolvedBot} onOpenTool={(tool, opts) => openComputer(tool, opts)} />
        {/if}
        {#snippet failed(err, reset)}
          <ErrorFallback panelName={t('右侧工作台')} error={err} onReset={reset} />
        {/snippet}
      </svelte:boundary>
    </div>
  </div>
</aside>
