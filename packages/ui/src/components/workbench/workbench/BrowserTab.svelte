<script lang="ts">
  import { untrack } from 'svelte';
  import './browser_tab.css';
  import { hostBridge, isControlOnlyHost, type BrowserNavAction } from '../../../app/host_platform_adapter';
  import { browserStore, matchVaultItemsForUrl } from '../../../bindings/browser_store.svelte';
  import { clusterStore } from '../../../bindings/cluster.svelte';
  import { overlayGate } from '../../../bindings/overlay_gate.svelte';
  import { vaultStore } from '../../../bindings/vault.svelte';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import type { BrowserAclRule } from '../../settings';
  import BrowserAclPanel from './BrowserAclPanel.svelte';
  import BrowserControlOnlyView from './BrowserControlOnlyView.svelte';
  import BrowserStageView from './BrowserStageView.svelte';
  import BrowserStatusBanners from './BrowserStatusBanners.svelte';
  import BrowserTabStrip from './BrowserTabStrip.svelte';
  import BrowserToolbar from './BrowserToolbar.svelte';
  import { evaluateBrowserUrlAcl } from './browser_acl_match';
  import { browserCdpSyncStore } from './browser_cdp_sync.svelte';
  import {
    classifyCdpError,
    extractBrowserOrigin,
    formatAclBlockedMessage,
    formatCdpPageInfo,
    isBrowserNavAclCancel,
    normalizeBrowserAddressInput,
    type BrowserLoadError,
  } from './browser_tab_helpers';
  import { attachBrowserBoundsSync, attachTakeoverIdleWatcher } from './browser_tab_lifecycle';

  interface Props {
    projId?: number | null;
    autofillLocked?: boolean;
    initialUrl?: string | null;
    onInitialUrlConsumed?: () => void;
  }

  let { projId = 0, autofillLocked, initialUrl = null, onInitialUrlConsumed }: Props = $props();

  let anchorEl = $state<HTMLDivElement | null>(null);
  let urlInput = $state('');
  let urlFocused = $state(false);
  let canGoBack = $state(false);
  let canGoForward = $state(false);
  let pageLoading = $state(false);
  let pageTitle = $state('');
  let hasNavigated = $state(false);
  let loadError = $state<BrowserLoadError | null>(null);
  let takeoverIdleReminder = $state(false);
  let resolvingHandback = $state(false);
  let aclPanelOpen = $state(false);
  let aclRules = $state<BrowserAclRule[]>([]);
  let navStatus = $state<string | null>(null);
  let navError = $state(false);
  let aclBlockedMsg = $state<string | null>(null);
  let cdpPageInfo = $state<string | null>(null);
  let snapFailed = $state(false);
  let selectedVaultRef = $state('');

  $effect(() => {
    void overlayGate.snapshotDataUrl;
    untrack(() => { snapFailed = false; });
  });

  const controlOnly = $derived(isControlOnlyHost());
  const remoteTargetNode = $derived.by(() => {
    const computeNodes = clusterStore.getDesktopComputeNodes();
    return (
      computeNodes.find((n) => n.online && n.deviceId && n.deviceId !== 'dev_local') ??
      computeNodes.find((n) => n.deviceId && n.deviceId !== 'dev_local') ??
      null
    );
  });
  const pid = $derived(typeof projId === 'number' && Number.isFinite(projId) ? projId : 0);
  const tabs = $derived(browserStore.getTabs(pid));
  const activeTabId = $derived(browserStore.getActiveTabId(pid));
  const takeoverState = $derived(browserStore.getTakeoverState(pid));
  const humanTakeover = $derived(takeoverState.active);
  const matchedVaultItems = $derived(matchVaultItemsForUrl(urlInput, vaultStore.items));
  const isLocked = $derived(autofillLocked ?? overlayGate.browserAutofillLocked);
  const isOverlayActive = $derived(overlayGate.count > 0);
  const shouldMaskStage = $derived(isLocked && !humanTakeover);
  const stageAllowsNativeView = $derived(
    !controlOnly && hasNavigated && !loadError && !aclBlockedMsg && !shouldMaskStage && !aclPanelOpen,
  );

  $effect(() => {
    browserStore.ensureSubscribed();
    if (!vaultStore.loaded && !vaultStore.loading) void vaultStore.refresh().catch(() => undefined);
  });

  $effect(() => {
    if (controlOnly) return;
    const allow = stageAllowsNativeView;
    return attachBrowserBoundsSync({
      pid,
      el: anchorEl,
      allowNative: () => allow && stageAllowsNativeView,
      onCleanup: () => { selectedVaultRef = ''; },
    });
  });

  $effect(() => {
    if (!humanTakeover) {
      untrack(() => { takeoverIdleReminder = false; });
      return;
    }
    return attachTakeoverIdleWatcher((show) => { takeoverIdleReminder = show; });
  });

  async function loadAcl(): Promise<void> {
    if (controlOnly) {
      aclRules = [];
      return;
    }
    try {
      aclRules = await browserStore.loadAcl(pid);
    } catch {
      aclRules = [];
    }
  }

  $effect(() => {
    void pid;
    if (controlOnly) return;
    void loadAcl();
    void browserStore.refreshTabs(pid).catch(() => undefined);
  });

  $effect(() => {
    const activePid = pid;
    return hostBridge.onBrowserViewEvent((ev) => {
      if (ev.projId !== activePid) return;
      if (ev.kind === 'tab_opened' || ev.kind === 'tabs_changed') {
        browserStore.syncTabsFromEvent(ev);
        if (ev.url && !urlFocused) urlInput = ev.url;
        if (ev.kind === 'tab_opened') hasNavigated = true;
        return;
      }
      if (typeof ev.canGoBack === 'boolean') canGoBack = ev.canGoBack;
      if (typeof ev.canGoForward === 'boolean') canGoForward = ev.canGoForward;
      if (ev.kind === 'navigate') {
        if (ev.url && !urlFocused) urlInput = ev.url;
        hasNavigated = true;
        loadError = null;
        clearNavError();
      } else if (ev.kind === 'loading') {
        pageLoading = Boolean(ev.loading);
        if (ev.url && !urlFocused) urlInput = ev.url;
      } else if (ev.kind === 'title') {
        pageTitle = ev.title ?? '';
      } else if (ev.kind === 'acl_blocked') {
        pageLoading = false;
        loadError = null;
        const msg = ev.reason ? `${ev.url ? `${ev.url} · ` : ''}${ev.reason}` : t('访问已被 URL 访问控制拦截');
        setNavError(msg, true);
      } else if (ev.kind === 'fail') {
        pageLoading = false;
        if (aclBlockedMsg && (ev.errorCode === -2 || ev.errorCode === -3 || ev.errorCode === -20)) return;
        hasNavigated = true;
        const desc = ev.errorDescription || t('页面加载失败');
        loadError = { code: ev.errorCode, description: desc, url: ev.url };
        setNavError(ev.errorCode !== undefined ? t('加载失败 ({code})：{desc}', { code: ev.errorCode, desc }) : desc);
      }
    });
  });

  $effect(() => {
    if (controlOnly) return;
    const incoming = initialUrl?.trim();
    if (!incoming) return;
    untrack(() => { urlInput = incoming; });
    onInitialUrlConsumed?.();
    void handleNavigate();
  });

  $effect(() => {
    const cdpNav = browserCdpSyncStore.pendingNav;
    if (!cdpNav) return;
    if (cdpNav.projId > 0 && pid > 0 && cdpNav.projId !== pid) return;
    if (!urlFocused) untrack(() => { urlInput = cdpNav.url; });
    const verdict = evaluateBrowserUrlAcl(cdpNav.url, aclRules);
    if (/^https?:\/\//i.test(cdpNav.url) && verdict.allowed) {
      untrack(() => { hasNavigated = true; });
      untrack(() => { loadError = null; });
      clearNavError();
    }
    browserCdpSyncStore.markConsumed(cdpNav.token);
  });

  function setNavError(msg: string, isAclBlocked = false): void {
    navStatus = msg;
    navError = true;
    aclBlockedMsg = isAclBlocked ? msg : null;
  }

  function clearNavError(): void {
    navStatus = null;
    navError = false;
    aclBlockedMsg = null;
  }

  async function inspectCdpPageInfo(): Promise<void> {
    clearNavError();
    try {
      const res = await browserStore.sendCdp(pid, 'Runtime.evaluate', {
        expression: 'JSON.stringify({ title: document.title, url: location.href })',
        returnByValue: true,
      });
      cdpPageInfo = res ? formatCdpPageInfo(res, urlInput) : null;
    } catch (err) {
      const { message, isAclDenied } = classifyCdpError(err);
      setNavError(message, isAclDenied);
      cdpPageInfo = null;
    }
  }

  async function handleNavAction(action: Exclude<BrowserNavAction, 'navigate'>): Promise<void> {
    clearNavError();
    const res = await hostBridge.browserViewAction(pid, action);
    if (typeof res.canGoBack === 'boolean') canGoBack = res.canGoBack;
    if (typeof res.canGoForward === 'boolean') canGoForward = res.canGoForward;
    if (res.url && !urlFocused) urlInput = res.url;
    if (!res.ok) setNavError(res.error ?? t('浏览器导航操作失败'));
  }

  async function handleNavigate(ev?: SubmitEvent): Promise<void> {
    ev?.preventDefault();
    clearNavError();
    loadError = null;
    const raw = urlInput.trim();
    if (!raw) return;
    const target = normalizeBrowserAddressInput(raw);
    urlInput = target;
    const latestRules = await browserStore.loadAcl(pid);
    aclRules = latestRules;
    const verdict = evaluateBrowserUrlAcl(target, latestRules);
    if (!verdict.allowed) {
      setNavError(formatAclBlockedMessage(target, verdict.reason, verdict.matchedPattern), true);
      return;
    }
    pageLoading = true;
    const navRes = await hostBridge.browserViewAction(pid, 'navigate', target);
    pageLoading = false;
    if (typeof navRes.canGoBack === 'boolean') canGoBack = navRes.canGoBack;
    if (typeof navRes.canGoForward === 'boolean') canGoForward = navRes.canGoForward;
    if (!navRes.ok) {
      const errText = navRes.error ?? t('地址拦截：仅允许 http/https 链接');
      if (isBrowserNavAclCancel(navRes.code, Boolean(aclBlockedMsg))) {
        if (!aclBlockedMsg) setNavError(errText, true);
        return;
      }
      loadError = { description: errText, url: target };
      setNavError(errText);
      return;
    }
    hasNavigated = true;
    void browserStore.refreshTabs(pid).catch(() => undefined);
    overlayGate.focusBrowserView(pid, activeTabId);
  }

  async function toggleHumanTakeover(): Promise<void> {
    clearNavError();
    try {
      await browserStore.setTakeoverLock(pid, !humanTakeover, extractBrowserOrigin(urlInput));
    } catch (err) {
      setNavError(err instanceof Error ? err.message : '切换人工接管态失败');
    }
  }

  async function handleAtomicHandback(): Promise<void> {
    if (resolvingHandback) return;
    clearNavError();
    resolvingHandback = true;
    try {
      await browserStore.resolveTakeoverAtomic(pid, {
        todoId: takeoverState.todoId,
        origin: extractBrowserOrigin(urlInput),
      });
    } catch (err) {
      setNavError(err instanceof Error ? err.message : (isEn() ? 'Failed to hand back browser to AI' : '交回 AI 失败'));
    } finally {
      resolvingHandback = false;
    }
  }

  async function triggerAutofill(): Promise<void> {
    clearNavError();
    const refId = selectedVaultRef.trim() || matchedVaultItems[0]?.ref_id || 'vault_default';
    selectedVaultRef = '';
    const origin = extractBrowserOrigin(urlInput);
    if (!origin) return void setNavError('当前地址无效，无法校验站点来源');
    overlayGate.setAutofillLocked(true);
    try {
      await browserStore.triggerAutofill(pid, refId, origin, urlInput.trim());
    } catch (err) {
      setNavError(err instanceof Error ? err.message : '代填凭据失败');
    } finally {
      overlayGate.setAutofillLocked(false);
    }
  }
</script>

<section class="bf-browser-tab" aria-label={controlOnly ? (isEn() ? 'Remote Browser Workspace' : '远端浏览器工作区') : '内嵌浏览器工作区'} data-testid="browser-tab">
  {#if controlOnly}
    <BrowserControlOnlyView projId={pid} {remoteTargetNode} {initialUrl} {onInitialUrlConsumed} />
  {:else}
    <BrowserTabStrip
      {tabs}
      {activeTabId}
      onSwitchTab={(tid) => void browserStore.switchTab(pid, tid)}
      onCloseTab={(tid) => void browserStore.closeTab(pid, tid)}
      onCreateTab={() => void browserStore.createTab(pid)}
    />
    <BrowserToolbar
      bind:urlInput
      bind:selectedVaultRef
      vaultItems={matchedVaultItems}
      {canGoBack}
      {canGoForward}
      {pageLoading}
      enabledAclCount={aclRules.filter((r) => r.enabled).length}
      {humanTakeover}
      {isLocked}
      onUrlFocusChange={(focused) => (urlFocused = focused)}
      onNavigate={(ev) => void handleNavigate(ev)}
      onNavAction={(action) => void handleNavAction(action)}
      onToggleAclPanel={() => { aclPanelOpen = !aclPanelOpen; if (aclPanelOpen) void loadAcl(); }}
      onInspectCdp={() => void inspectCdpPageInfo()}
      onToggleHumanTakeover={() => void toggleHumanTakeover()}
      onTriggerAutofill={() => void triggerAutofill()}
    />
    {#if aclPanelOpen}
      <BrowserAclPanel projId={pid} rules={aclRules} onChanged={loadAcl} onError={(msg) => setNavError(msg)} />
    {/if}
    <BrowserStatusBanners
      {humanTakeover}
      takeoverReason={takeoverState.reason ?? ''}
      {resolvingHandback}
      {takeoverIdleReminder}
      {pageTitle}
      {cdpPageInfo}
      {navStatus}
      {navError}
      {aclBlockedMsg}
      onAtomicHandback={() => void handleAtomicHandback()}
    />
    <BrowserStageView
      bind:anchorEl
      {isLocked}
      {humanTakeover}
      {aclBlockedMsg}
      {shouldMaskStage}
      {isOverlayActive}
      snapshotDataUrl={overlayGate.snapshotDataUrl}
      {snapFailed}
      {loadError}
      {pageLoading}
      {hasNavigated}
      {pageTitle}
      onSnapError={() => (snapFailed = true)}
      onRetry={() => void handleNavigate()}
    />
  {/if}
</section>
