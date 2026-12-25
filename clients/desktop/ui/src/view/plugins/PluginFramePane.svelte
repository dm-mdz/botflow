<script lang="ts">
  import { untrack } from 'svelte';
  import { clientDiagRing, extractDiagErr } from '../../lib/client-diag-ring';
  import { t } from '../../lib/i18n/index.svelte';
import './plugin-frame-pane.css';
  import { rpcClient } from '../../rpc/client';
  import { getCoreEndpoints, hostBridge, isControlOnlyHost } from '../../rpc/host_bridge';
  import { pluginsStore } from '../../stores/plugins.svelte';
  import { prefsStore } from '../../stores/prefs.svelte';
  import { routerStore } from '../../stores/router.svelte';
  import { workspaceStore } from '../../stores/workspace.svelte';
  import PluginFrameHeader from './PluginFrameHeader.svelte';
  import PluginFrameStateCard from './PluginFrameStateCard.svelte';
  import { togglePluginFromHost, toPluginViewItem } from './plugin-actions';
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
  } from './plugin-frame-security';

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
    try {
      dynamicOrigin = new URL(dynamicUrl).origin;
    } catch {
      // keep existing origin if parsing fails
    }
    return {
      ...rawPlugin,
      url: dynamicUrl,
      defaultUrl: dynamicUrl,
      origin: dynamicOrigin,
    };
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
  const currentTheme = $derived<'light' | 'dark'>(
    prefsStore.theme === 'dark' ? 'dark' : 'light',
  );
  const iframeSrc = $derived(
    plugin && plugin.url
      ? buildPluginEmbedUrl(plugin.url, {
          theme: currentTheme,
          projId: resolvedProjId,
          reloadSeq,
        })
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
    plugin
      ? computePluginSandbox(plugin.mode, plugin.permissions, originCheck.ok)
      : 'allow-scripts',
  );
  const canSendContext = $derived(
    plugin !== null && canDispatchPluginContext(plugin, expectedOrigin),
  );
  const frameFlags = $derived(derivePluginFrameFlags(plugin, ctrlBusy));
  const stateCardKind = $derived(
    resolvePluginStateCardKind(effectiveOriginOk, frameFlags, status, false),
  );
  const contextSig = $derived(
    `${activeProject?.id ?? resolvedProjId ?? ''}|${activeProject?.name ?? ''}|${activeProject?.workspacePath ?? ''}|${currentTheme}|${prefsStore.lang}`,
  );

  function formatLaunchError(rawError: string, targetId: string): string {
    if (/ENOENT|not found|cannot find|no such file|spawn|未安装/i.test(rawError)) {
      if (targetId.toLowerCase().includes('dao')) {
        return t('未检测到本机 dao 引擎，请先安装 dao CLI 并确认在 PATH 中后点击重试');
      }
      return t('未检测到插件所需的本机可执行程序，请先完成安装并确认在 PATH 中后点击重试');
    }
    return t('启动本机托管服务失败：{err}', { err: rawError });
  }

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

  async function launchManagedPlugin(
    targetId: string,
    fallbackUrl: string,
    myEpoch: number,
  ): Promise<void> {
    if (launchingPluginId === targetId) return;
    launchingPluginId = targetId;
    autoLaunchedPluginId = targetId;
    ctrlBusy = true;
    ctrlErr = null;
    status = 'checking';
    try {
      if (needsControlRpcLaunch) {
        let res: { entryUrl?: string; origin?: string; proxy_entry_path?: string; error?: string };
        try {
          res = await rpcClient.call('tool.plugin.launch', { plugin_id: targetId });
        } catch (err) {
          if (myEpoch !== probeEpoch) return;
          const { rc, err_name } = extractDiagErr(err, 'PLUGIN_LAUNCH_FAIL');
          clientDiagRing.record('CLI_WS', 3, 'RPC_FAIL', { method: 'tool.plugin.launch', rc, err_name }, { coalesceKey: `tool.plugin.launch:${rc}` });
          ctrlErr = formatLaunchError(err instanceof Error ? err.message : String(err), targetId); status = 'offline'; return;
        }
        if (myEpoch !== probeEpoch) return;
        if (res?.error) { ctrlErr = formatLaunchError(res.error, targetId); status = 'offline'; return; }
        const proxyPath = String(res?.proxy_entry_path ?? '').trim();
        let baseUrl = '';
        if (proxyPath.startsWith('/plugin/')) {
          try { baseUrl = new URL(proxyPath, getCoreEndpoints().apiBaseUrl).toString(); } catch { baseUrl = ''; }
        } else {
          clientDiagRing.record('CLI_WS', 4, 'PRIMARY_REDIRECT_FAIL', { method: 'tool.plugin.launch', reason: 'missing_proxy_path', err_name: 'NO_PROXY_PATH' }, { coalesceKey: `b3a_plugin_origin_${targetId}` });
          const direct = String(res?.entryUrl ?? '').trim();
          if (direct && resolvePluginIframeOrigin(direct).ok) baseUrl = direct;
        }
        const check = baseUrl ? resolvePluginIframeOrigin(baseUrl) : { ok: false as const, reason: '' };
        if (!check.ok) {
          clientDiagRing.record('CLI_WS', 4, 'PRIMARY_REDIRECT_FAIL', { method: 'tool.plugin.launch', reason: 'origin_denied', err_name: 'ORIGIN_DENIED' }, { coalesceKey: `b3a_plugin_origin_${targetId}` });
          ctrlErr = formatLaunchError('invalid launch endpoint', targetId); status = 'offline'; return;
        }
        launchedUrls = { ...launchedUrls, [targetId]: baseUrl };
        pluginsStore.patchEndpoint(targetId, baseUrl, check.origin);
        status = 'online'; reloadSeq += 1;
        return;
      }
      const res = await hostBridge.pluginLaunch(targetId);
      if (myEpoch !== probeEpoch) return;
      if (res.error) { ctrlErr = formatLaunchError(res.error, targetId); status = 'offline'; return; }
      const nextUrl = res.entryUrl?.trim() || (res.port ? `http://127.0.0.1:${res.port}/` : fallbackUrl);
      const nextCheck = nextUrl ? resolvePluginIframeOrigin(nextUrl) : { ok: false as const, reason: '' };
      if (!nextCheck.ok) { ctrlErr = formatLaunchError('invalid launch endpoint', targetId); status = 'offline'; return; }
      launchedUrls = { ...launchedUrls, [targetId]: nextUrl };
      pluginsStore.patchEndpoint(targetId, nextUrl, res.origin?.trim() || nextCheck.origin);
      await pluginsStore.refresh().catch(() => undefined);
      if (myEpoch !== probeEpoch) return;
      status = 'online'; reloadSeq += 1;
    } catch (err) {
      if (myEpoch !== probeEpoch) return;
      const msg = err instanceof Error ? err.message : String(err);
      ctrlErr = formatLaunchError(msg, targetId);
      status = 'offline';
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
    ctrlErr = null;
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
      curId &&
        (curStatus === 'untrusted' ||
          curStatus === 'invalid' ||
          curStatus === 'failed' ||
          curStatus === 'stopped'),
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
      pluginReady = false;
      return;
    }
    if (launchingPluginId === curId) return;
    if (
      untrack(() => launchedUrls[curId] === curUrl && status === 'online')
    ) {
      return;
    }
    pluginReady = false;
    if (manifestHostVerified) {
      probeEpoch += 1;
      status = 'online';
      return;
    }
    void probePlugin(
      curId,
      curUrl,
      curHealthPath,
      curMode,
      managedLoopback,
    );
    return () => {
      if (launchingPluginId !== curId) {
        probeEpoch += 1;
      }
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
    void probePlugin(
      plugin.id,
      plugin.url,
      plugin.healthPath,
      plugin.mode,
      false,
    );
  }

  function handleOpenExternal(url: string): void {
    if (onOpenExternal) {
      onOpenExternal(url);
      return;
    }
    void hostBridge.openPathSafe(url);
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
        <iframe
          bind:this={iframeEl}
          class="bf-pf-iframe"
          data-testid="plugin-frame-iframe"
          src={iframeSrc}
          sandbox={sandboxAttr}
          title={plugin.label}
        ></iframe>
      {:else}
        <PluginFrameStateCard kind="starting" pluginId={resolvedPluginId} {plugin} />
      {/if}
    </div>
  {/if}
</section>
