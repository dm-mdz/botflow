<script lang="ts">
  import './title_bar.css';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { formatRpcError } from '../../bindings/actions/rpc_error_helper';
  import {
    getPrimaryDeviceName,
    getWindowChromeStyle,
    hostBridge,
    isControlOnlyHost,
  } from '../../app/host_platform_adapter';
  import { clusterStore } from '../../bindings/cluster.svelte';
  import { connStore, type ConnStatus } from '../../bindings/conn.svelte';
  import { controlPrimaryRedirector } from '../../bindings/control_primary_redirector.svelte';
  import { routerStore, type WorkbenchTab } from '../../bindings/router.svelte';
  import { todosStore } from '../../bindings/todos.svelte';
  import { workspaceStore } from '../../bindings/workspace.svelte';
  import UiIcon from './UiIcon.svelte';

  interface Props {
    title?: string;
    sidebarOpen?: boolean;
    showSidebarToggle?: boolean;
    workbenchOpen?: boolean;
    showWorkbenchToggle?: boolean;
    connState?: ConnStatus;
    onToggleSidebar?: () => void;
    onToggleWorkbench?: () => void;
    onOpenWorkbenchTab?: (tab: WorkbenchTab) => void;
    onBack?: () => void;
    onForward?: () => void;
    onOpenPairGuide?: () => void;
  }

  let p: Props = $props();
  let maximized = $state(false);
  let fullScreen = $state(false);
  let handingBack = $state(false);
  let takeoverErr = $state<string | null>(null);
  let repairingPrimary = $state(false);
  let repairErr = $state<string | null>(null);

  const controlOnly = $derived(isControlOnlyHost());
  const chromeStyle = $derived(getWindowChromeStyle());
  const isMac = $derived(!controlOnly && chromeStyle === 'mac');
  const isWin = $derived(!controlOnly && chromeStyle === 'win');
  const primaryDeviceLabel = $derived(
    (clusterStore.status.primaryDeviceId ? clusterStore.status.primaryDeviceName : '') ||
      getPrimaryDeviceName() ||
      clusterStore.status.primaryDeviceName ||
      (isEn() ? 'Primary PC' : '主电脑'),
  );
  const localConnectedNodeName = $derived.by(() => {
    const localNode = clusterStore.nodes.find(
      (n) => n.isLocal || (clusterStore.status.localDeviceId !== '' && n.deviceId === clusterStore.status.localDeviceId),
    );
    return localNode?.name || primaryDeviceLabel;
  });
  const isFollowerAttached = $derived(controlPrimaryRedirector.isFollowerAttached);
  const isRedirectingPrimary = $derived(controlPrimaryRedirector.redirecting);
  const controlPillLabel = $derived(
    isRedirectingPrimary
      ? t('正在切回主设备…')
      : isFollowerAttached
        ? `${localConnectedNodeName} · ${isEn() ? 'Follower' : '从机'}`
        : primaryDeviceLabel,
  );

  const conn = $derived<ConnStatus>(p.connState ?? connStore.status);
  const label = $derived(
    p.title ?? (routerStore.projId > 0 ? workspaceStore.getProject(routerStore.projId)?.name : undefined) ?? 'BotFlow',
  );
  const offline = $derived(conn !== 'connected' || connStore.coreState === 'restarting' || connStore.coreState === 'tripped');
  const connLabel = $derived(
    connStore.coreState === 'tripped'
      ? t('核心熔断')
      : connStore.coreState === 'restarting'
        ? t('重启中')
        : conn === 'reconnecting'
          ? t('重连中')
          : t('已断开'),
  );
  const showRestartCoreBtn = $derived(
    !controlOnly &&
      connStore.hasCoreRestart &&
      (connStore.coreState === 'tripped' || conn === 'offline' || connStore.reconnectCount >= 2),
  );
  const activeTakeover = $derived(todosStore.items.find((item) => item.kind === 'takeover') ?? null);

  function winCtrl(action: 'minimize' | 'toggleMaximize' | 'close'): void {
    if (action === 'toggleMaximize') {
      maximized = !maximized;
      void hostBridge.windowChromeAction(maximized ? 'maximize' : 'unmaximize');
      return;
    }
    void hostBridge.windowChromeAction(action);
  }

  function nav(dir: -1 | 1): void {
    if (dir < 0) {
      if (p.onBack) p.onBack();
      else routerStore.goBack();
    } else {
      if (p.onForward) p.onForward();
      else routerStore.goForward();
    }
  }

  $effect(() => {
    return hostBridge.onFullscreenChange((fs) => {
      fullScreen = fs;
    });
  });

  async function handleRepairPrimary(): Promise<void> {
    if (repairingPrimary) return;
    repairingPrimary = true;
    repairErr = null;
    try {
      const res = await hostBridge.nativePairPrimary?.();
      if (!res?.ok || !res.authToken) {
        repairErr = res?.error || (isEn() ? 'QR re-pairing failed' : '重新扫码配对失败');
        return;
      }
      if (res.apiBaseUrl) {
        const wsUrl =
          res.wsUrl ||
          `${res.apiBaseUrl.replace(/^http/i, 'ws').replace(/\/+$/, '')}/ws`;
        await controlPrimaryRedirector.switchControlHostEndpoint(
          {
            apiBaseUrl: res.apiBaseUrl,
            wsUrl,
            authToken: res.authToken,
            primaryDeviceId: res.primaryDeviceId,
            primaryDeviceName: res.primaryDeviceName,
            spkiFingerprint: res.spkiFingerprint,
          },
          { source: 'repair', forceHostSwitch: true },
        );
      } else {
        connStore.reconnectNow();
      }
    } catch (err) {
      repairErr = formatRpcError(err, isEn() ? 'QR re-pairing failed' : '重新扫码配对失败');
    } finally {
      repairingPrimary = false;
    }
  }

  async function handleHandBack(todoId: string | number): Promise<void> {
    if (handingBack) return;
    handingBack = true;
    takeoverErr = null;
    try {
      await todosStore.answer(todoId, 'hand_back');
    } catch (err) {
      takeoverErr = formatRpcError(err, t('交还失败'));
    } finally {
      handingBack = false;
    }
  }
</script>

<header class="bf-tb bf-tb-flx" data-testid="title-bar">
  <div
    class="bf-tb-g bf-tb-flx bf-tb-nd bf-tb-pl"
    class:is-mac-inset={isMac && !fullScreen}
    class:is-tablet-inset={controlOnly}
    data-testid="titlebar-nav-left"
  >
    {#if p.showSidebarToggle !== false}
      <button
        type="button"
        class="bf-tb-b bf-tb-ib"
        class:is-on={p.sidebarOpen}
        title={p.sidebarOpen ? t('收起左侧边栏') : t('展开左侧边栏')}
        aria-label={t('侧边栏')}
        data-testid="toggle-sidebar-btn"
        onclick={() => p.onToggleSidebar?.()}
      >
        <UiIcon name="panel-left" size={16} />
      </button>
    {/if}
    <button
      type="button"
      class="bf-tb-b bf-tb-ib"
      title={t('后退')}
      aria-label={t('后退')}
      onclick={() => nav(-1)}
    >
      <UiIcon name="arrow-left" size={15} />
    </button>
    <button
      type="button"
      class="bf-tb-b bf-tb-ib"
      title={t('前进')}
      aria-label={t('前进')}
      onclick={() => nav(1)}
    >
      <UiIcon name="arrow-right" size={15} />
    </button>
  </div>

  <div class="bf-tb-ctr bf-tb-flx">
    <span>{label}</span>
    {#if controlOnly}
      <span
        class="bf-tb-dot"
        class:is-reconnecting={offline && conn === 'reconnecting'}
        class:is-offline={offline && conn !== 'reconnecting'}
        class:is-follower={!offline && (isFollowerAttached || isRedirectingPrimary)}
        aria-label={offline ? connLabel : isFollowerAttached ? t('从设备') : t('核心在线')}
        data-testid="titlebar-status-dot"
      ></span>
      {#if !offline}
        <button
          type="button"
          class="bf-tb-subtle bf-tb-subtle-btn"
          class:is-follower={isFollowerAttached || isRedirectingPrimary}
          data-testid="titlebar-primary-pill"
          onclick={() => (p.onOpenPairGuide ? p.onOpenPairGuide() : routerStore.openPairGuide())}
        >
          {controlPillLabel}
        </button>
      {:else if p.onOpenPairGuide}
        <button
          type="button"
          class="bf-tb-subtle bf-tb-subtle-btn"
          data-testid="titlebar-control-only-badge"
          onclick={() => p.onOpenPairGuide?.()}
        >
          {conn === 'reconnecting'
            ? t('重连中')
            : isEn()
              ? 'Not paired'
              : '未连接'}
        </button>
      {:else}
        <span class="bf-tb-subtle" data-testid="titlebar-control-only-badge">
          {conn === 'reconnecting'
            ? t('重连中')
            : isEn()
              ? 'Not paired'
              : '未连接'}
        </span>
      {/if}
    {:else if offline}
      <span class="bf-tb-pill bf-tb-bw" data-testid="titlebar-conn-badge">{connLabel}</span>
    {:else}
      <span class="bf-tb-dot" aria-label={t('核心在线')}></span>
    {/if}
  </div>

  <div
    class="bf-tb-g bf-tb-flx bf-tb-nd"
    class:bf-tb-pr={!isWin}
    data-testid="titlebar-nav-right"
  >
    {#if routerStore.browserFloating}
      <button
        type="button"
        class="bf-tb-b bf-tb-bb"
        data-testid="return-floating-browser-btn"
        onclick={() => routerStore.returnFloatingBrowser()}
      >
        <UiIcon name="globe" size={13} />
        <span>{t('归还内置浏览器')}</span>
      </button>
    {/if}
    {#if p.showWorkbenchToggle}
      <button
        type="button"
        class="bf-tb-b bf-tb-ib"
        class:is-on={p.workbenchOpen}
        title={p.workbenchOpen ? t('收起右侧工作台') : t('展开右侧工作台')}
        aria-label={p.workbenchOpen ? t('收起右侧工作台') : t('展开右侧工作台')}
        aria-pressed={Boolean(p.workbenchOpen)}
        data-testid="toggle-workbench-btn"
        onclick={() => p.onToggleWorkbench?.()}
      >
        <UiIcon name="panel-right" size={16} />
      </button>
    {/if}
    {#if isWin}
      {#if p.showWorkbenchToggle || routerStore.browserFloating}
        <span class="bf-tb-sep" aria-hidden="true" data-testid="titlebar-win-sep"></span>
      {/if}
      <div class="bf-tb-wc bf-tb-flx" data-testid="window-controls">
        <button
          type="button"
          class="bf-tb-wb"
          aria-label={t('最小化')}
          title={t('最小化')}
          data-testid="win-min-btn"
          onclick={() => winCtrl('minimize')}
        >
          <UiIcon name="win-minimize" size={12} />
        </button>
        <button
          type="button"
          class="bf-tb-wb"
          aria-label={maximized ? t('还原') : t('最大化')}
          title={maximized ? t('还原') : t('最大化')}
          data-testid="win-max-btn"
          onclick={() => winCtrl('toggleMaximize')}
        >
          <UiIcon name={maximized ? 'win-restore' : 'win-maximize'} size={12} />
        </button>
        <button
          type="button"
          class="bf-tb-wb bf-tb-wx"
          aria-label={t('关闭')}
          title={t('关闭')}
          data-testid="win-close-btn"
          onclick={() => winCtrl('close')}
        >
          <UiIcon name="x" size={12} />
        </button>
      </div>
    {/if}
  </div>
</header>

{#if offline && connStore.bannerMessage}
  <div class="bf-tb-bn bf-tb-flx bf-tb-bw" role="status" data-testid="disconnect-banner">
    <span>{connStore.bannerMessage}</span>
    <button
      type="button"
      class="bf-tb-b bf-tb-bb"
      data-testid="titlebar-reconnect-btn"
      onclick={() => connStore.reconnectNow()}
    >
      {t('重新连接')}
    </button>
    {#if controlOnly}
      <button
        type="button"
        class="bf-tb-b bf-tb-bb"
        data-testid="titlebar-repair-primary-btn"
        disabled={repairingPrimary}
        onclick={() => void handleRepairPrimary()}
      >
        {repairingPrimary
          ? isEn()
            ? 'Pairing...'
            : '配对中…'
          : isEn()
            ? 'Re-pair QR'
            : '重新扫码配对'}
      </button>
    {/if}
    {#if showRestartCoreBtn}
      <button
        type="button"
        class="bf-tb-b bf-tb-bb"
        data-testid="titlebar-restart-core-btn"
        disabled={connStore.restartingCore}
        onclick={() => void connStore.restartCore()}
      >
        {connStore.restartingCore ? t('重启中…') : t('重启核心')}
      </button>
    {/if}
    {#if repairErr}
      <span class="bf-tb-be" role="alert" data-testid="titlebar-repair-err">{repairErr}</span>
    {/if}
    {#if connStore.coreRestartError}
      <span class="bf-tb-be" role="alert" data-testid="titlebar-restart-err">{connStore.coreRestartError}</span>
    {/if}
  </div>
{/if}
{#if activeTakeover}
  <div class="bf-tb-bn bf-tb-flx bf-tb-bt" role="status" data-testid="floating-takeover-bar">
    <span>{t('正在接管：{title}', { title: activeTakeover.title })}</span>
    <button type="button" class="bf-tb-b bf-tb-bb" onclick={() => p.onOpenWorkbenchTab?.('browser')}>
      {t('定位浏览器')}
    </button>
    <button
      type="button"
      class="bf-tb-b bf-tb-bb"
      data-testid="floating-handback-btn"
      disabled={handingBack}
      onclick={() => void handleHandBack(activeTakeover.id)}
    >
      {handingBack ? t('交还中…') : t('交还')}
    </button>
    {#if takeoverErr}<span class="bf-tb-be" role="alert">{takeoverErr}</span>{/if}
  </div>
{/if}

<style>
  .bf-tb-bb { min-height: 26px; }
</style>
