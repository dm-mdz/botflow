<script lang="ts">
  import './browser-tab.css';
  import { rpcClient } from '../../rpc/client';
  import { hostBridge, isControlOnlyHost, type BrowserNavAction } from '../../rpc/host_bridge';
  import { pushRouter, TOPICS } from '../../rpc/push_router';
  import { clusterStore } from '../../stores/cluster.svelte';
  import { overlayGate } from '../../stores/overlay_gate.svelte';
  import { routerStore } from '../../stores/router.svelte';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { fetchBrowserAclRules, type BrowserAclRule } from '../settings/bot-exec-helpers';
  import BrowserAclPanel from './BrowserAclPanel.svelte';
  import BrowserStageView from './BrowserStageView.svelte';
  import BrowserToolbar from './BrowserToolbar.svelte';
  import TakeoverSurface from './TakeoverSurface.svelte';
  import { evaluateBrowserUrlAcl } from './browser-acl-match';
  import { browserCdpSyncStore } from './browser-cdp-sync.svelte';
  import {
    classifyCdpError,
    extractBrowserOrigin,
    formatAclBlockedMessage,
    formatCdpPageInfo,
    isBrowserNavAclCancel,
    normalizeBrowserAddressInput,
    readBrowserAnchorRect,
    type BrowserLoadError,
  } from './browser-tab-helpers';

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
  let humanTakeover = $state(false);
  let takeoverIdleReminder = $state(false);
  let aclPanelOpen = $state(false);
  let aclRules = $state<BrowserAclRule[]>([]);
  let navStatus = $state<string | null>(null);
  let navError = $state(false);
  let aclBlockedMsg = $state<string | null>(null);
  let cdpPageInfo = $state<string | null>(null);
  let snapFailed = $state(false);
  let autofillRefInputEl = $state<HTMLInputElement | null>(null);

  $effect(() => {
    void overlayGate.snapshotDataUrl;
    snapFailed = false;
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
  const isLocked = $derived(autofillLocked ?? overlayGate.browserAutofillLocked);
  const isOverlayActive = $derived(overlayGate.count > 0);
  const shouldMaskStage = $derived(isLocked && !humanTakeover);
  const stageAllowsNativeView = $derived(
    !controlOnly && hasNavigated && !loadError && !aclBlockedMsg && !shouldMaskStage && !aclPanelOpen,
  );

  $effect(() => {
    if (controlOnly) return;
    const activePid = pid;
    const el = anchorEl;
    const allowNative = stageAllowsNativeView;
    const readRect = () => readBrowserAnchorRect(el);
    overlayGate.setBrowserTabVisible(allowNative, activePid, readRect());
    const pushBounds = () => {
      if (stageAllowsNativeView) overlayGate.updateBrowserBounds(activePid, readRect());
    };
    const ro =
      el && typeof ResizeObserver !== 'undefined' ? new ResizeObserver(pushBounds) : null;
    if (el && ro) ro.observe(el);
    if (typeof window !== 'undefined') window.addEventListener('resize', pushBounds);
    return () => {
      ro?.disconnect();
      if (typeof window !== 'undefined') window.removeEventListener('resize', pushBounds);
      overlayGate.setBrowserTabVisible(false, activePid);
      if (autofillRefInputEl) autofillRefInputEl.value = '';
    };
  });

  $effect(() => {
    if (!humanTakeover) {
      takeoverIdleReminder = false;
      return;
    }
    let timer: ReturnType<typeof setTimeout> | null = null;
    const resetTimer = () => {
      takeoverIdleReminder = false;
      if (timer) clearTimeout(timer);
      timer = setTimeout(() => {
        takeoverIdleReminder = true;
      }, 900_000);
    };
    resetTimer();
    if (typeof window !== 'undefined') {
      window.addEventListener('pointerdown', resetTimer);
      window.addEventListener('keydown', resetTimer);
    }
    return () => {
      if (timer) clearTimeout(timer);
      if (typeof window !== 'undefined') {
        window.removeEventListener('pointerdown', resetTimer);
        window.removeEventListener('keydown', resetTimer);
      }
    };
  });

  $effect(() => {
    const activePid = pid;
    return pushRouter.onTopic(TOPICS.TOPIC_TOOL_STATE, (payload) => {
      if (payload.kind !== 'browser_takeover_state') return;
      const evPid = Number(payload.proj_id ?? 0);
      if (evPid > 0 && activePid > 0 && evPid !== activePid) return;
      humanTakeover = Boolean(payload.active);
    });
  });

  async function loadAcl(): Promise<void> {
    try {
      aclRules = await fetchBrowserAclRules(pid);
    } catch {
      aclRules = [];
    }
    void hostBridge.browserViewSetAcl(pid, aclRules).catch(() => undefined);
  }

  $effect(() => {
    void pid;
    void loadAcl();
  });

  $effect(() => {
    const activePid = pid;
    return hostBridge.onBrowserViewEvent((ev) => {
      if (ev.projId !== activePid) return;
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
        const msg = ev.reason
          ? `${ev.url ? `${ev.url} · ` : ''}${ev.reason}`
          : t('访问已被 URL 访问控制拦截');
        setNavError(msg, true);
      } else if (ev.kind === 'fail') {
        pageLoading = false;
        if (aclBlockedMsg && (ev.errorCode === -2 || ev.errorCode === -3 || ev.errorCode === -20)) {
          return;
        }
        hasNavigated = true;
        const desc = ev.errorDescription || t('页面加载失败');
        loadError = { code: ev.errorCode, description: desc, url: ev.url };
        setNavError(
          ev.errorCode !== undefined
            ? t('加载失败 ({code})：{desc}', { code: ev.errorCode, desc })
            : desc,
        );
      }
    });
  });

  $effect(() => {
    const incoming = initialUrl?.trim();
    if (!incoming) return;
    urlInput = incoming;
    onInitialUrlConsumed?.();
    void handleNavigate();
  });

  $effect(() => {
    const cdpNav = browserCdpSyncStore.pendingNav;
    if (!cdpNav) return;
    if (cdpNav.projId > 0 && pid > 0 && cdpNav.projId !== pid) return;
    if (!urlFocused) urlInput = cdpNav.url;
    const isHttp = /^https?:\/\//i.test(cdpNav.url);
    const verdict = evaluateBrowserUrlAcl(cdpNav.url, aclRules);
    if (isHttp && verdict.allowed) {
      hasNavigated = true;
      loadError = null;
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

  async function sendCdp(
    method: string,
    params: Record<string, unknown> = {},
  ): Promise<Record<string, unknown> | null> {
    clearNavError();
    try {
      const res = await rpcClient.call<Record<string, unknown>>('tool.browser.cdp', {
        proj_id: pid,
        method,
        ...(typeof params.url === 'string' ? { url: params.url } : {}),
        params,
      });
      return res ?? null;
    } catch (err) {
      const { message, isAclDenied } = classifyCdpError(
        err,
        typeof params.url === 'string' ? params.url : undefined,
      );
      setNavError(message, isAclDenied);
      return null;
    }
  }

  async function inspectCdpPageInfo(): Promise<void> {
    const res = await sendCdp('Runtime.evaluate', {
      expression: 'JSON.stringify({ title: document.title, url: location.href })',
      returnByValue: true,
    });
    cdpPageInfo = res ? formatCdpPageInfo(res, urlInput) : null;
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

    let latestRules = aclRules;
    try {
      latestRules = await fetchBrowserAclRules(pid);
      aclRules = latestRules;
      void hostBridge.browserViewSetAcl(pid, latestRules).catch(() => undefined);
    } catch {
      // Fallback to cached aclRules when refresh fails.
    }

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
  }

  /**
   * BF-242: humanTakeover calls tool.browser.lock(lock_kind='takeover')
   * and MUST NEVER lock overlayGate.browserAutofillLocked.
   */
  async function toggleHumanTakeover(): Promise<void> {
    clearNavError();
    const next = !humanTakeover;
    humanTakeover = next;
    try {
      await rpcClient.call('tool.browser.lock', {
        proj_id: pid,
        lock_kind: 'takeover',
        active: next,
        origin: extractBrowserOrigin(urlInput),
      });
    } catch (err) {
      setNavError(err instanceof Error ? err.message : '切换人工接管态失败');
    }
  }

  async function triggerAutofill(): Promise<void> {
    clearNavError();
    const refId = (autofillRefInputEl?.value ?? '').trim() || 'vault_default';
    if (autofillRefInputEl) autofillRefInputEl.value = '';
    const origin = extractBrowserOrigin(urlInput);
    if (!origin) {
      setNavError('当前地址无效，无法校验站点来源');
      return;
    }
    overlayGate.setAutofillLocked(true);
    try {
      await rpcClient.callSensitive('tool.browser.autofill', {
        proj_id: pid,
        ref_id: refId,
        expected_origin: origin,
        target_url: urlInput.trim(),
      });
    } catch (err) {
      setNavError(err instanceof Error ? err.message : '代填凭据失败');
    } finally {
      overlayGate.setAutofillLocked(false);
    }
  }
</script>

<section class="bf-browser-tab" aria-label={controlOnly ? (isEn() ? 'Remote Browser Workspace' : '远端浏览器工作区') : '内嵌浏览器工作区'} data-testid="browser-tab">
  {#if controlOnly}
    <div class="bf-nav-status" role="status" data-testid="browser-control-only-banner">
      <span>{isEn() ? 'Tablet control-only client has no local embedded browser; switched to remote compute node takeover view.' : '平板纯控制端无本机内嵌浏览器视图，已切换至远端执行电脑接管画面。'}</span>
      <button type="button" class="bf-nav-act" data-testid="browser-open-remote-takeover-btn" onclick={() => routerStore.openWorkbenchTab('remote')}>
        {isEn() ? 'Open Remote Takeover' : '打开远端接管'}
      </button>
    </div>
    {#if remoteTargetNode}
      <TakeoverSurface projId={pid} targetDeviceId={remoteTargetNode.deviceId} />
    {:else}
      <div class="bf-browser-origin" data-testid="browser-control-only-empty">
        {isEn() ? 'No online desktop compute node available for remote browser preview.' : '当前无在线执行电脑，无法打开远端浏览器视图。'}
      </div>
    {/if}
  {:else}
    <BrowserToolbar
    bind:urlInput
    bind:autofillRefInputEl
    {canGoBack}
    {canGoForward}
    {pageLoading}
    enabledAclCount={aclRules.filter((r) => r.enabled).length}
    {humanTakeover}
    {isLocked}
    onUrlFocusChange={(focused) => (urlFocused = focused)}
    onNavigate={(ev) => void handleNavigate(ev)}
    onNavAction={(action) => void handleNavAction(action)}
    onToggleAclPanel={() => {
      aclPanelOpen = !aclPanelOpen;
      if (aclPanelOpen) void loadAcl();
    }}
    onInspectCdp={() => void inspectCdpPageInfo()}
    onToggleHumanTakeover={() => void toggleHumanTakeover()}
    onTriggerAutofill={() => void triggerAutofill()}
  />

  {#if aclPanelOpen}
    <BrowserAclPanel
      projId={pid}
      rules={aclRules}
      onChanged={loadAcl}
      onError={(msg) => setNavError(msg)}
    />
  {/if}

  {#if humanTakeover && takeoverIdleReminder}
    <div class="bf-takeover-reminder" role="status" data-testid="browser-takeover-reminder">
      <span>{t('已人工接管超过 15 分钟，完成后请点击交还控制权')}</span>
      <button type="button" class="bf-nav-act" onclick={() => void toggleHumanTakeover()}>
        {t('交还控制权')}
      </button>
    </div>
  {/if}
  {#if pageTitle || cdpPageInfo}
    <div class="bf-browser-origin" role="status" data-testid="browser-cdp-info">
      {cdpPageInfo || pageTitle}
    </div>
  {/if}
  {#if navStatus}
    <div
      class="bf-nav-status bf-nav-err"
      class:is-err={navError}
      role="alert"
      data-testid={aclBlockedMsg ? 'browser-acl-blocked-alert' : 'browser-nav-alert'}
    >
      {navStatus}
    </div>
  {/if}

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
