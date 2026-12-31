<script lang="ts">
  import { untrack } from 'svelte';
  import './settings_shared.css';
  import './proxy_pool.css';
  import { t } from '../../../lib/i18n/index.svelte';
  import { acctUsageStore } from '../../../bindings/acct_usage.svelte';

  interface Props {
    onReload: () => Promise<void>;
    onFeedback: (msg: string | null) => void;
    onError: (msg: string | null) => void;
    onEnabledChange?: (enabled: boolean) => void;
  }

  let { onReload, onFeedback, onError, onEnabledChange }: Props = $props();

  let enabledDraft = $state(false);
  let portDraft = $state(0);
  let cbFailsDraft = $state(3);
  let cbCooldownDraft = $state(30000);
  let failover429Draft = $state(true);
  let failover5xxDraft = $state(true);
  let maxHopsDraft = $state(2);
  let savingCfg = $state(false);

  $effect(() => {
    const c = acctUsageStore.proxyConfig;
    untrack(() => { enabledDraft = c.enabled; });
    untrack(() => { portDraft = c.listenPort; });
    untrack(() => { cbFailsDraft = c.defaultCbFails; });
    untrack(() => { cbCooldownDraft = c.defaultCbCooldownMs; });
    untrack(() => { failover429Draft = c.failoverOn429; });
    untrack(() => { failover5xxDraft = c.failoverOn5xx; });
    untrack(() => { maxHopsDraft = c.maxFailoverHops; });
    onEnabledChange?.(c.enabled);
  });

  async function persistConfig(nextEnabled: boolean): Promise<void> {
    if (savingCfg) return;
    savingCfg = true;
    onFeedback(null);
    onError(null);
    try {
      await acctUsageStore.setProxyConfig(nextEnabled, Number(portDraft), {
        defaultCbFails: Number(cbFailsDraft),
        defaultCbCooldownMs: Number(cbCooldownDraft),
        failoverOn429: failover429Draft,
        failoverOn5xx: failover5xxDraft,
        maxFailoverHops: Number(maxHopsDraft),
      });
      onFeedback(t('聚合代理配置已保存并生效'));
    } catch (err) {
      onError(err instanceof Error ? err.message : t('保存代理配置失败'));
      const c = acctUsageStore.proxyConfig;
      enabledDraft = c.enabled;
      portDraft = c.listenPort;
      cbFailsDraft = c.defaultCbFails;
      cbCooldownDraft = c.defaultCbCooldownMs;
      failover429Draft = c.failoverOn429;
      failover5xxDraft = c.failoverOn5xx;
      maxHopsDraft = c.maxFailoverHops;
      onEnabledChange?.(c.enabled);
    } finally {
      savingCfg = false;
    }
  }

  async function handleToggleEnabled(nextEnabled: boolean): Promise<void> {
    enabledDraft = nextEnabled;
    onEnabledChange?.(nextEnabled);
    await persistConfig(nextEnabled);
  }

  async function handleSaveConfig(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    await persistConfig(enabledDraft);
  }
</script>

<form class="bf-st-card" data-testid="proxy-config-form" onsubmit={handleSaveConfig}>
  <div class="bf-st-row">
    <div class="bf-st-meta">
      <span class="bf-st-card-title">{t('本地 API 中转代理池')}</span>
      <span class="bf-st-sub">{t('多上游选路、模型映射与熔断容灾')}</span>
    </div>
    <div class="bf-st-inline">
      <span
        class="bf-pp-badge"
        class:is-ok={acctUsageStore.proxyConfig.listening}
        data-testid="proxy-listening-badge"
      >
        {acctUsageStore.proxyConfig.listening
          ? t('监听中 :{port}', { port: acctUsageStore.proxyConfig.listenPort })
          : enabledDraft || acctUsageStore.proxyConfig.enabled
            ? t('已启用（未监听）')
            : t('已停用')}
      </span>
      <label class="bf-pp-chk">
        <input
          type="checkbox"
          class="bf-st-chk"
          data-testid="proxy-enabled-checkbox"
          checked={enabledDraft}
          disabled={savingCfg}
          onchange={(ev) => void handleToggleEnabled((ev.currentTarget as HTMLInputElement).checked)}
        />
        <span>{t('启用本地聚合代理')}</span>
      </label>
    </div>
  </div>

  {#if enabledDraft}
    <details class="bf-st-fold bf-st-fold-inset" data-testid="proxy-advanced-fold">
      <summary class="bf-st-fold-sum" data-testid="proxy-advanced-summary">
        <span class="bf-st-lbl">{t('高级选项')}</span>
        <span class="bf-st-fold-right">
          <span class="bf-st-sub">{t('路由策略')}</span>
          <span class="bf-st-fold-caret" aria-hidden="true"></span>
        </span>
      </summary>
      <div class="bf-st-fold-body">
        <div class="bf-pp-checks">
          <label class="bf-pp-chk">
            <input type="checkbox" bind:checked={failover429Draft} />
            <span>{t('429 自动换路')}</span>
          </label>
          <label class="bf-pp-chk">
            <input type="checkbox" bind:checked={failover5xxDraft} />
            <span>{t('5xx 自动换路')}</span>
          </label>
        </div>

        <div class="bf-pp-grid">
          <label class="bf-pp-field">
            <span>{t('监听端口（0=自动）')}</span>
            <input
              type="number"
              min="0"
              max="65535"
              class="bf-st-in"
              data-testid="proxy-port-input"
              bind:value={portDraft}
            />
          </label>
          <label class="bf-pp-field">
            <span>{t('默认熔断阈值 (1–20)')}</span>
            <input
              type="number"
              min="1"
              max="20"
              class="bf-st-in"
              data-testid="proxy-cbfails-input"
              bind:value={cbFailsDraft}
            />
          </label>
          <label class="bf-pp-field">
            <span>{t('默认熔断冷却 (ms)')}</span>
            <input
              type="number"
              min="1000"
              max="600000"
              class="bf-st-in"
              data-testid="proxy-cbcool-input"
              bind:value={cbCooldownDraft}
            />
          </label>
          <label class="bf-pp-field">
            <span>{t('最大换路跳数 (0–16)')}</span>
            <input
              type="number"
              min="0"
              max="16"
              class="bf-st-in"
              data-testid="proxy-maxhops-input"
              bind:value={maxHopsDraft}
            />
          </label>
        </div>

        <div class="bf-st-inline">
          <button
            type="submit"
            class="bf-st-pri"
            data-testid="proxy-config-save-btn"
            disabled={savingCfg}
          >
            {savingCfg ? t('保存中…') : t('保存代理配置')}
          </button>
          <button type="button" class="bf-st-sec" onclick={() => void onReload()}>
            {t('刷新状态')}
          </button>
        </div>
      </div>
    </details>
  {/if}
</form>
