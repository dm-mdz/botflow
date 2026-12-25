<script lang="ts">
  import './proxy-pool.css';
  import './settings-shared.css';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { formatRpcError } from '../../rpc/error-format';
  import {
    getPrimaryDeviceName,
    hostBridge,
    isControlOnlyHost,
    setRuntimeCoreCredentials,
  } from '../../rpc/host_bridge';
  import { clusterStore } from '../../stores/cluster.svelte';
  import { connStore } from '../../stores/conn.svelte';
  import HarnessInstallCard from './HarnessInstallCard.svelte';
  import ProxyPoolPane from './ProxyPoolPane.svelte';

  interface Props {
    initialSubTab?: 'proxy' | 'harness' | 'accounts';
    onNavigateSection?: (sec: 'usage' | 'files') => void;
  }

  let { initialSubTab = 'proxy', onNavigateSection }: Props = $props();
  let subTab = $state<'proxy' | 'harness'>('proxy');
  let repairingPrimary = $state(false);
  let repairMsg = $state<string | null>(null);

  const controlOnly = $derived(isControlOnlyHost());
  const primaryName = $derived(
    getPrimaryDeviceName() ||
      clusterStore.status.primaryDeviceName ||
      (isEn() ? 'Primary PC' : '主电脑'),
  );

  $effect(() => {
    subTab = !controlOnly && initialSubTab === 'harness' ? 'harness' : 'proxy';
  });

  async function handleRepairPrimary(): Promise<void> {
    if (repairingPrimary) return;
    repairingPrimary = true;
    repairMsg = null;
    try {
      const res = await hostBridge.nativePairPrimary?.();
      if (!res?.ok || !res.authToken) {
        repairMsg = res?.error || (isEn() ? 'QR re-pairing failed' : '重新扫码配对失败');
        return;
      }
      setRuntimeCoreCredentials({
        apiBaseUrl: res.apiBaseUrl,
        wsUrl: res.wsUrl,
        authToken: res.authToken,
        primaryDeviceName: res.primaryDeviceName,
      });
      connStore.reconnectNow();
      const targetName = res.primaryDeviceName || primaryName;
      repairMsg = isEn() ? `Re-paired with primary: ${targetName}` : `已重新配对主电脑：${targetName}`;
    } catch (err) {
      repairMsg = formatRpcError(err, isEn() ? 'QR re-pairing failed' : '重新扫码配对失败');
    } finally {
      repairingPrimary = false;
    }
  }
</script>

<div class="bf-st-stack" data-testid="settings-agent-accounts">
  {#if !controlOnly}
    <div class="bf-pp-tabs" role="tablist" aria-label={t('账号与 API 中转池子页签')}>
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
  {:else}
    <section class="bf-st-card" data-testid="accounts-control-only-notice">
      <div class="bf-st-row">
        <div class="bf-st-meta">
          <span class="bf-st-lbl">
            {isEn() ? 'Primary-hosted Engines (Control-only)' : '主电脑引擎托管（纯控制端）'}
          </span>
          <span class="bf-st-sub">
            {isEn()
              ? 'Control-only tablets do not install local CLI engines; add or sign in to engines on your desktop computer.'
              : '纯控制端不安装本机 CLI 引擎；新增或登录引擎请在对应桌面电脑端操作'}
          </span>
          <span class="bf-st-sub" data-testid="accounts-primary-status">
            {isEn()
              ? `Primary PC: ${primaryName} · ${connStore.status === 'connected' ? 'Connected' : 'Disconnected'}`
              : `当前主电脑：${primaryName} · ${connStore.status === 'connected' ? '已连接' : '未连接'}`}
          </span>
        </div>
        <button
          type="button"
          class="bf-st-sec"
          data-testid="accounts-repair-primary-btn"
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
      </div>
      {#if repairMsg}
        <p class="bf-st-fb" role="status">{repairMsg}</p>
      {/if}
    </section>
  {/if}

  {#if !controlOnly && subTab === 'harness'}
    <HarnessInstallCard />
  {:else}
    {#if !controlOnly}
      <ProxyPoolPane />
    {/if}
    {#if onNavigateSection}
      <button
        type="button"
        class="bf-st-nav-card"
        data-testid="accounts-open-usage-btn"
        onclick={() => onNavigateSection?.('usage')}
      >
        <span class="bf-st-nav-title">{t('用量统计')}</span>
        <span class="bf-st-nav-sub">{t('查看请求、Token 消耗、缓存命中与成本 →')}</span>
      </button>
    {/if}
  {/if}
</div>
