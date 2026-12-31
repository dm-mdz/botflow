<script lang="ts">
  import './plugin_frame_pane.css';
  import { untrack } from 'svelte';
  import { t } from '../../../lib/i18n/index.svelte';
  import { hostBridge, isControlOnlyHost } from '../../../app/host_platform_adapter';
  import { pluginsStore } from '../../../bindings/plugins.svelte';
  import { prefsStore } from '../../../bindings/prefs.svelte';
  import { routerStore } from '../../../bindings/router.svelte';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import PluginFrameHeader from './PluginFrameHeader.svelte';
  import PluginFrameStateCard from './PluginFrameStateCard.svelte';
  import { togglePluginFromHost, toPluginViewItem } from './plugin_actions';
  import { launchPluginViaControlRpc, launchPluginViaDesktopHost } from './plugin_frame_launcher';
  import {
    buildPluginContextMessage,
    buildPluginEmbedUrl,
    canDispatchPluginContext,
    computePluginSandbox,
    derivePluginFrameFlags,
    isValidPluginReadyEvent,
    probeLoopbackHealth,
    resolvePluginIframeOrigin,
    resolvePluginStateCardKind,
  } from './plugin_frame_security';

  interface Props {
    pluginId?: string | null;
    projId?: number | string | null;
    onOpenExternal?: (url: string) => void;
  }

  let { pluginId, projId, onOpenExternal }: Props = $props();

  const resolvedPluginId = $derived(pluginId ?? routerStore.activePluginId ?? '');
  const resolvedProjId = $derived(
    projId !== undefined ? projId : (routerStore.projId > 0 ? routerStore.projId : null),
  );

  let status = $state<'checking' | 'online' | 'offline'>('checking');
  let reloadSeq = $state(0);
  let ctrlErr = $state<string | null>(null);
  let ctrlBusy = $state(false);
  let pluginReady = $state(false);
  let launchedUrls = $state<Record<string, string>>({});
  let iframeEl: HTMLIFrameElement | undefined = $state();
  let probeEpoch = 0;
  let lastSentSig = '';
  let lastPluginId = '';
  let launchingPluginId: string | null = null;
  let autoLaunchedPluginId: string | null = null;

  const manifest = $derived(pluginsStore.getById(resolvedPluginId));
  const rawPlugin = $derived(manifest ? toPluginViewItem(manifest) : null);
  const plugin = $derived.by(() => {
    if (!rawPlugin) return null;
    const dynamicUrl = launchedUrls[rawPlugin.id];
    if (!dynamicUrl || dynamicUrl === rawPlugin.url) return rawPlugin;
    let dynamicOrigin = rawPlugin.origin;
    try { dynamicOrigin = new URL(dynamicUrl).origin; } catch (err) { void err; }
    return { ...rawPlugin, url: dynamicUrl, defaultUrl: dynamicUrl, origin: dynamicOrigin };
  });
  const activePluginId = $derived(plugin?.id ?? '');
  const activePluginEnabled = $derived(Boolean(plugin?.enabled));
  const activePluginUrl = $derived(plugin?.url ?? '');
  const activePluginDefaultUrl = $derived(plugin?.defaultUrl ?? '');
  const activePluginHealthPath = $derived(plugin?.healthPath ?? '');
  const activePluginMode = $derived(plugin?.mode ?? '');
  const activePluginStatus = $derived(plugin?.status ?? '');
  const activePluginHasCommand = $derived(Boolean(plugin?.hasCommand));
  const activePluginVerified = $derived(Boolean(plugin?.verified));
  const activePluginConnectionMode = $derived(plugin?.connectionMode ?? '');
  const controlOnly = $derived(isControlOnlyHost());
  const hasHostLauncher = $derived(
    typeof window !== 'undefined' && typeof window.bfHost?.pluginLaunch === 'function',
  );
  const needsControlRpcLaunch = $derived(controlOnly || !hasHostLauncher);
  const isManagedCommandLoopback = $derived(
    Boolean(plugin && plugin.mode === 'loopback' && plugin.hasCommand && plugin.enabled && plugin.trusted),
  );
  const activeProject = $derived(
    resolvedProjId !== null && resolvedProjId !== undefined
      ? (workspaceStore.projects.find((p) => String(p.id) === String(resolvedProjId)) ?? null)
      : null,
  );
  const currentTheme = $derived<'light' | 'dark'>(prefsStore.theme === 'dark' ? 'dark' : 'light');
  const iframeSrc = $derived(
    plugin && plugin.url
      ? buildPluginEmbedUrl(plugin.url, { theme: currentTheme, projId: resolvedProjId, reloadSeq })
      : '',
  );
  const originCheck = $derived(
    plugin ? resolvePluginIframeOrigin(plugin.url) : { ok: false as const, reason: t('插件不存在') },
  );
  const effectiveOriginOk = $derived(
    originCheck.ok ||
      (isManagedCommandLoopback && !plugin?.url) ||
      (controlOnly && Boolean(plugin && plugin.enabled && plugin.trusted && !launchedUrls[plugin.id])),
  );
  const expectedOrigin = $derived(originCheck.ok ? originCheck.origin : null);
  const sandboxAttr = $derived(
    plugin ? computePluginSandbox(plugin.mode, plugin.permissions, originCheck.ok) : 'allow-scripts',
  );
  const canSendContext = $derived(plugin !== null && canDispatchPluginContext(plugin, expectedOrigin));
  const frameFlags = $derived(derivePluginFrameFlags(plugin, ctrlBusy));
  const stateCardKind = $derived(resolvePluginStateCardKind(effectiveOriginOk, frameFlags, status, false));
  const contextSig = $derived(
    `${activeProject?.id ?? resolvedProjId ?? ''}|${activeProject?.name ?? ''}|${activeProject?.workspacePath ?? ''}|${currentTheme}|${prefsStore.lang}`,
  );

  function postContextNow(): void {
    const curId = activePluginId;
    if (!curId || !canSendContext || !expectedOrigin || !iframeEl?.contentWindow) return;
    lastSentSig = contextSig;
    iframeEl.contentWindow.postMessage(
      buildPluginContextMessage({
        pluginId: curId,
        projId: activeProject ? String(activeProject.id) : resolvedProjId ? String(resolvedProjId) : null,
        projName: activeProject?.name ?? null,
        projPath: activeProject?.workspacePath?.trim() ? activeProject.workspacePath : null,
        theme: currentTheme,
        locale: prefsStore.lang,
      }),
      expectedOrigin,
    );
  }

  async function launchManagedPlugin(targetId: string, fallbackUrl: string, myEpoch: number): Promise<void> {
    if (launchingPluginId === targetId) return;
    launchingPluginId = targetId;
    autoLaunchedPluginId = targetId;
    ctrlBusy = true;
    ctrlErr = null;
    status = 'checking';
    try {
      const isCurrent = () => myEpoch === probeEpoch;
      const outcome = needsControlRpcLaunch
        ? await launchPluginViaControlRpc(targetId, isCurrent)
        : await launchPluginViaDesktopHost(targetId, fallbackUrl, isCurrent);
      if (outcome.stale || !isCurrent()) return;
      if (!outcome.ok || !outcome.url) {
        ctrlErr = outcome.error ?? t('启动本机托管服务失败：{err}', { err: 'unknown' });
        status = 'offline';
        return;
      }
      launchedUrls = { ...launchedUrls, [targetId]: outcome.url };
      status = 'online';
      reloadSeq += 1;
    } finally {
      if (launchingPluginId === targetId) {
        launchingPluginId = null;
        ctrlBusy = false;
      }
    }
  }

  async function probePlugin(
    targetId: string,
    url: string,
    healthPath: string,
    mode: string,
    allowAutoLaunch: boolean,
  ): Promise<void> {
    if (controlOnly) {
      const myEpoch = ++probeEpoch;
      status = 'checking';
      await launchManagedPlugin(targetId, url, myEpoch);
      return;
    }
    if (mode === 'static') {
      status = 'online';
      return;
    }
    const myEpoch = ++probeEpoch;
    status = 'checking';
    if (allowAutoLaunch && hasHostLauncher && autoLaunchedPluginId !== targetId) {
      await launchManagedPlugin(targetId, url, myEpoch);
      return;
    }
    if (url && resolvePluginIframeOrigin(url).ok) {
      const next = await probeLoopbackHealth(url, healthPath);
      if (myEpoch !== probeEpoch) return;
      if (next === 'online') {
        status = 'online';
        return;
      }
    }
    if (allowAutoLaunch && autoLaunchedPluginId !== targetId) {
      await launchManagedPlugin(targetId, url, myEpoch);
      return;
    }
    if (myEpoch === probeEpoch) status = 'offline';
  }

  $effect(() => {
    if (resolvedPluginId === lastPluginId) return;
    lastPluginId = resolvedPluginId;
    untrack(() => { ctrlErr = null; });
    autoLaunchedPluginId = null;
  });

  $effect(() => {
    const curId = activePluginId;
    const curUrl = activePluginUrl;
    const curDefaultUrl = activePluginDefaultUrl;
    const curHealthPath = activePluginHealthPath;
    const curMode = activePluginMode;
    const curStatus = activePluginStatus;
    const curHasCommand = activePluginHasCommand;
    const curVerified = activePluginVerified;
    const curConnMode = activePluginConnectionMode;
    const originOk = effectiveOriginOk;
    const managedLoopback = isManagedCommandLoopback;
    const manifestBlocked = Boolean(
      curId && (curStatus === 'untrusted' || curStatus === 'invalid' || curStatus === 'failed' || curStatus === 'stopped'),
    );
    const manifestHostVerified = Boolean(
      !controlOnly &&
        curId &&
        curMode === 'loopback' &&
        !curHasCommand &&
        curStatus === 'running' &&
        curVerified &&
        (curConnMode === 'remote' || curUrl === curDefaultUrl),
    );
    if (!curId || !originOk || curStatus === 'starting' || manifestBlocked) {
      untrack(() => { pluginReady = false; });
      return;
    }
    if (launchingPluginId === curId) return;
    if (untrack(() => launchedUrls[curId] === curUrl && status === 'online')) return;
    untrack(() => { pluginReady = false; });
    if (manifestHostVerified) {
      probeEpoch += 1;
      untrack(() => { status = 'online'; });
      return;
    }
    void probePlugin(curId, curUrl, curHealthPath, curMode, managedLoopback);
    return () => {
      if (launchingPluginId !== curId) probeEpoch += 1;
      pluginReady = false;
    };
  });

  $effect(() => {
    const curId = activePluginId;
    const curEnabled = activePluginEnabled;
    const curOrigin = expectedOrigin;
    if (typeof window === 'undefined' || !curId || !curEnabled || !curOrigin) return;
    const onMessage = (ev: MessageEvent): void => {
      const win = iframeEl?.contentWindow ?? null;
      if (isValidPluginReadyEvent(ev, win, curOrigin)) {
        pluginReady = true;
        if (canSendContext) postContextNow();
      }
    };
    window.addEventListener('message', onMessage);
    return () => {
      window.removeEventListener('message', onMessage);
      pluginReady = false;
    };
  });

  $effect(() => {
    if (pluginReady && canSendContext && contextSig !== lastSentSig) postContextNow();
  });

  async function handleEnablePlugin(): Promise<void> {
    if (!plugin || ctrlBusy) return;
    ctrlBusy = true;
    ctrlErr = null;
    try {
      const res = await togglePluginFromHost(plugin.id, true);
      if (!res.ok) {
        ctrlErr = res.error ?? t('启用插件失败');
        return;
      }
      autoLaunchedPluginId = null;
      reloadSeq += 1;
    } finally {
      ctrlBusy = false;
    }
  }

  function handleRefresh(): void {
    if (!plugin) return;
    ctrlErr = null;
    autoLaunchedPluginId = null;
    pluginReady = false;
    if (controlOnly || isManagedCommandLoopback) {
      void launchManagedPlugin(plugin.id, plugin.url, ++probeEpoch);
      return;
    }
    reloadSeq += 1;
    void probePlugin(plugin.id, plugin.url, plugin.healthPath, plugin.mode, false);
  }

  function handleOpenExternal(url: string): void {
    if (onOpenExternal) onOpenExternal(url);
    else void hostBridge.openPathSafe(url);
  }
</script>

<section class="bf-pf" data-testid="plugin-frame-pane">
  {#if !plugin}
    <div class="bf-pf-body">
      <PluginFrameStateCard kind="not-found" pluginId={resolvedPluginId} plugin={null} />
    </div>
  {:else}
    <PluginFrameHeader
      {plugin}
      isOnline={status === 'online' && !frameFlags.isBlockedState && !frameFlags.isStartingState}
      isOffline={status === 'offline' || frameFlags.isBlockedState}
      onRefresh={handleRefresh}
      onOpenExternal={handleOpenExternal}
    />
    <div class="bf-pf-body">
      {#if stateCardKind}
        <PluginFrameStateCard
          kind={stateCardKind}
          pluginId={resolvedPluginId}
          {plugin}
          originReason={originCheck.ok ? '' : originCheck.reason}
          {ctrlErr}
          {ctrlBusy}
          onStart={() => void handleEnablePlugin()}
          onRefresh={handleRefresh}
          onReloadWindow={() => window.location.reload()}
          onReloadList={() => void pluginsStore.refresh()}
        />
      {:else if iframeSrc}
        <iframe bind:this={iframeEl} class="bf-pf-iframe" data-testid="plugin-frame-iframe" src={iframeSrc} sandbox={sandboxAttr} title={plugin.label}></iframe>
      {:else}
        <PluginFrameStateCard kind="starting" pluginId={resolvedPluginId} {plugin} />
      {/if}
    </div>
  {/if}
</section>
