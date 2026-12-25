<script lang="ts">
  import './settings-shared.css';
  import './voice-asr-card.css';
  import { tick } from 'svelte';
  import { t } from '../../lib/i18n/index.svelte';
  import { rpcClient } from '../../rpc/client';
  import { isControlOnlyHost } from '../../rpc/host_bridge';
  import { routerStore } from '../../stores/router.svelte';
  import {
    normalizeFallbackDeviceIds,
    normalizeVoiceProxyCandidates,
    normalizeVoiceProxyPolicy,
    voiceAsrConfigStore,
    type RawVoiceAsrConfigResponse,
    type VoiceProxyCandidate,
    type VoiceProxyPolicy,
  } from '../../stores/voice_asr_config.svelte';
  import VoiceHotkeySettingRow from './VoiceHotkeySettingRow.svelte';
  import VoiceMicSelectorSection from './VoiceMicSelectorSection.svelte';
  import VoiceProxyHostSection from './VoiceProxyHostSection.svelte';

  type AsrMode = 'local' | 'cloud';

  const DEFAULT_LOCAL_ENDPOINT = 'http://127.0.0.1:8765/v1/audio/transcriptions';
  const DEFAULT_CLOUD_ENDPOINT = 'https://api.openai.com/v1/audio/transcriptions';

  let enabled = $state(false);
  let mode = $state<AsrMode>('local');
  let endpointUrl = $state(DEFAULT_LOCAL_ENDPOINT);
  let model = $state('');
  let language = $state('auto');
  let formatBullets = $state(true);
  let hasApiKey = $state(false);
  let proxyDeviceId = $state('');
  let proxyPolicy = $state<VoiceProxyPolicy>('auto_failover');
  let fallbackDeviceIds = $state<string[]>([]);
  let activeProxyDeviceId = $state('');
  let proxyCandidates = $state<VoiceProxyCandidate[]>([]);
  let advOpen = $state(false);
  let loading = $state(false);
  let loadError = $state<string | null>(null);
  let configLoaded = $state(false);
  let saving = $state(false);
  let testing = $state(false);
  let feedback = $state<{ ok: boolean; text: string } | null>(null);
  let apiKeyInputEl = $state<HTMLInputElement | null>(null);
  let cardEl = $state<HTMLElement | null>(null);
  let highlighted = $state(false);
  let highlightTimer: ReturnType<typeof setTimeout> | null = null;
  let saveQueue: Promise<void> = Promise.resolve();

  function inferModeFromUrl(url: string): AsrMode {
    const trimmed = url.trim().toLowerCase();
    if (!trimmed) return 'local';
    if (
      /^https?:\/\/(127\.0\.0\.1|localhost|0\.0\.0\.0|\[::1\]|10\.\d+\.\d+\.\d+|192\.168\.\d+\.\d+|172\.(1[6-9]|2\d|3[01])\.\d+\.\d+|[^/]+\.local)([:/]|$)/i.test(
        trimmed,
      )
    ) {
      return 'local';
    }
    return 'cloud';
  }

  async function loadConfig(): Promise<void> {
    loading = true;
    loadError = null;
    try {
      const res = await rpcClient.call<RawVoiceAsrConfigResponse>('voice.asr.config.get', {});
      enabled = res.enabled === true;
      endpointUrl =
        typeof res.endpoint_url === 'string' && res.endpoint_url.trim()
          ? res.endpoint_url.trim()
          : DEFAULT_LOCAL_ENDPOINT;
      mode = res.mode === 'cloud' || res.mode === 'local' ? res.mode : inferModeFromUrl(endpointUrl);
      model =
        typeof res.model === 'string' && res.model.trim()
          ? res.model.trim()
          : mode === 'cloud'
            ? 'whisper-1'
            : '';
      language = typeof res.language === 'string' && res.language.trim() ? res.language.trim() : 'auto';
      formatBullets = res.format_bullets !== false;
      hasApiKey = res.has_api_key === true;
      proxyDeviceId = typeof res.proxy_device_id === 'string' ? res.proxy_device_id.trim() : '';
      proxyPolicy = normalizeVoiceProxyPolicy(res.proxy_policy);
      fallbackDeviceIds = normalizeFallbackDeviceIds(res.fallback_device_ids);
      activeProxyDeviceId =
        typeof res.active_proxy_device_id === 'string' ? res.active_proxy_device_id.trim() : '';
      proxyCandidates = normalizeVoiceProxyCandidates(res.proxy_candidates);
      advOpen = mode === 'cloud' && !hasApiKey;
      configLoaded = true;
      voiceAsrConfigStore.update({
        enabled,
        language,
        formatBullets,
        proxyDeviceId,
        proxyPolicy,
        fallbackDeviceIds,
        activeProxyDeviceId,
        proxyCandidates,
        lastError: null,
      });
    } catch (err) {
      configLoaded = false;
      const reason = err instanceof Error && err.message.trim() ? err.message.trim() : '';
      loadError = reason
        ? t('加载语音输入配置失败：{reason}', { reason })
        : t('加载语音输入配置失败，请重试');
    } finally {
      loading = false;
    }
  }

  $effect(() => {
    void loadConfig();
  });

  $effect(() => {
    if (routerStore.settingsFocusSection !== 'voice-asr') return;
    let alive = true;
    void tick().then(() => {
      if (!alive) return;
      const scrollCard = () => {
        if (!alive || !cardEl) return;
        cardEl.scrollIntoView?.({ behavior: 'smooth', block: 'center' });
      };
      scrollCard();
      if (typeof requestAnimationFrame === 'function') {
        requestAnimationFrame(scrollCard);
      }
      highlighted = true;
      routerStore.clearSettingsFocusSection();
      if (highlightTimer) clearTimeout(highlightTimer);
      highlightTimer = setTimeout(() => {
        highlighted = false;
        highlightTimer = null;
      }, 2200);
    });
    return () => {
      alive = false;
      if (highlightTimer) {
        clearTimeout(highlightTimer);
        highlightTimer = null;
      }
    };
  });

  function switchMode(next: AsrMode): void {
    mode = next;
    if (next === 'local') {
      if (!endpointUrl.trim() || endpointUrl.trim() === DEFAULT_CLOUD_ENDPOINT) {
        endpointUrl = DEFAULT_LOCAL_ENDPOINT;
      }
      if (model.trim() === 'whisper-1') {
        model = '';
      }
    } else if (next === 'cloud') {
      if (!endpointUrl.trim() || endpointUrl.trim() === DEFAULT_LOCAL_ENDPOINT) {
        endpointUrl = DEFAULT_CLOUD_ENDPOINT;
      }
      if (!model.trim()) {
        model = 'whisper-1';
      }
      if (!hasApiKey) {
        advOpen = true;
      }
    }
  }

  function handleToggleEnabled(next: boolean): void {
    if (loading || !configLoaded) return;
    enabled = next;
    if (next && !endpointUrl.trim()) {
      endpointUrl = mode === 'cloud' ? DEFAULT_CLOUD_ENDPOINT : DEFAULT_LOCAL_ENDPOINT;
    }
    if (next && mode === 'cloud' && !hasApiKey) {
      advOpen = true;
    }
    void saveConfig();
  }

  async function saveConfig(opts?: { clearApiKey?: boolean }): Promise<void> {
    if (loading || !configLoaded) return;
    const rawKey = (apiKeyInputEl?.value ?? '').trim();
    const clearApiKey = opts?.clearApiKey === true;
    const run = async (): Promise<void> => {
      saving = true;
      feedback = null;
      const payload: Record<string, unknown> = {
        enabled,
        mode,
        endpoint_url: endpointUrl.trim(),
        model: model.trim(),
        language,
        format_bullets: formatBullets,
        proxy_device_id: proxyDeviceId.trim(),
        proxy_policy: proxyPolicy,
        fallback_device_ids: fallbackDeviceIds,
      };
      if (clearApiKey) {
        payload.clear_api_key = true;
      } else if (rawKey) {
        payload.api_key = rawKey;
      }
      try {
        const res = await rpcClient.callSensitive<{
          has_api_key?: boolean;
          active_proxy_device_id?: string;
        }>(
          'voice.asr.config.set',
          payload,
        );
        if (typeof res.has_api_key === 'boolean') {
          hasApiKey = res.has_api_key;
        } else if (clearApiKey) {
          hasApiKey = false;
        } else if (rawKey) {
          hasApiKey = true;
        }
        if (typeof res.active_proxy_device_id === 'string' && res.active_proxy_device_id.trim()) {
          activeProxyDeviceId = res.active_proxy_device_id.trim();
        }
        feedback = { ok: true, text: t('语音输入配置已保存') };
        voiceAsrConfigStore.update({
          enabled,
          language,
          formatBullets,
          proxyDeviceId,
          proxyPolicy,
          fallbackDeviceIds,
          activeProxyDeviceId,
          proxyCandidates,
          lastError: null,
        });
      } catch (err) {
        feedback = {
          ok: false,
          text: err instanceof Error ? err.message : t('保存语音输入配置失败'),
        };
      } finally {
        if (apiKeyInputEl) apiKeyInputEl.value = '';
        saving = false;
      }
    };
    saveQueue = saveQueue.then(run, run);
    return saveQueue;
  }

  async function handleTestConnection(): Promise<void> {
    if (testing) return;
    testing = true;
    feedback = null;
    try {
      const testParams: Record<string, unknown> = {
        mode,
        endpoint_url: endpointUrl.trim(),
        model: model.trim(),
        language,
      };
      if (proxyDeviceId.trim()) testParams.proxy_device_id = proxyDeviceId.trim();
      const res = await rpcClient.call<{
        ok?: boolean;
        latency_ms?: number;
        message?: string;
        executed_on_device_id?: string;
        failover_used?: boolean;
        failover_from_device_id?: string;
      }>(
        'voice.asr.test',
        testParams,
        { timeoutMs: 15_000 },
      );
      if (res.ok) {
        const ms = Math.max(0, Math.round(Number(res.latency_ms ?? 0)));
        const execId = typeof res.executed_on_device_id === 'string' ? res.executed_on_device_id.trim() : '';
        if (execId) activeProxyDeviceId = execId;
        const execHost = execId ? (proxyCandidates.find((c) => c.device_id === execId)?.name ?? execId) : '';
        const text = res.failover_used && execHost
          ? t('连通 · {ms}ms（已自动切换至 {host}）', { ms, host: execHost })
          : execHost
            ? t('连通 · {ms}ms · {host}', { ms, host: execHost })
            : t('连通 · {ms}ms', { ms });
        feedback = { ok: true, text };
      } else {
        feedback = { ok: false, text: res.message || t('连接失败，请检查服务地址') };
      }
    } catch (err) {
      feedback = {
        ok: false,
        text: err instanceof Error ? err.message : t('连接失败，请检查服务地址'),
      };
    } finally {
      testing = false;
    }
  }
</script>

<section
  bind:this={cardEl}
  id="settings-voice-asr-card"
  class="bf-st-card"
  class:bf-asr-highlight={highlighted}
  data-testid="settings-asr-card"
>
  <div class="bf-st-row">
    <div class="bf-st-meta">
      <h4 class="bf-st-card-h">{t('语音输入（ASR）')}</h4>
      <span class="bf-st-sub">
        {isControlOnlyHost()
          ? t('支持主设备、局域网或云端 OpenAI 兼容语音转写接口，发送栏一键语音转文字')
          : t('支持本机、局域网或云端 OpenAI 兼容语音转写接口，发送栏一键语音转文字')}
      </span>
    </div>
    <div class="bf-st-inline bf-asr-hdr-ctl">
      {#if configLoaded && !enabled}
        <span class="bf-asr-off" data-testid="settings-asr-off-badge">{t('已关闭')}</span>
      {/if}
      <label class="bf-st-inline bf-asr-toggle">
        <span class="bf-st-sub">{t('启用语音输入')}</span>
        <input
          type="checkbox"
          class="bf-st-chk"
          data-testid="settings-asr-enabled-toggle"
          checked={enabled}
          disabled={loading || !configLoaded}
          onchange={(ev) => handleToggleEnabled((ev.currentTarget as HTMLInputElement).checked)}
        />
      </label>
    </div>
  </div>

  {#if loadError}
    <div class="bf-asr-load-err" role="alert" data-testid="settings-asr-load-error">
      <span class="bf-st-err">{loadError}</span>
      <button
        type="button"
        class="bf-st-sec"
        data-testid="settings-asr-retry-btn"
        disabled={loading}
        onclick={() => void loadConfig()}
      >
        {loading ? t('加载中…') : t('重试')}
      </button>
    </div>
  {/if}

  {#if enabled}
    <div class="bf-st-row">
      <span class="bf-st-lbl">{t('服务模式')}</span>
      <div class="bf-asr-seg" role="radiogroup" aria-label={t('语音服务模式')}>
        <button
          type="button"
          class="bf-asr-seg-btn"
          class:is-active={mode === 'local'}
          data-testid="settings-asr-mode-local"
          onclick={() => switchMode('local')}
        >
          {t('本地 / 局域网')}
        </button>
        <button
          type="button"
          class="bf-asr-seg-btn"
          class:is-active={mode === 'cloud'}
          data-testid="settings-asr-mode-cloud"
          onclick={() => switchMode('cloud')}
        >
          {t('云端服务')}
        </button>
      </div>
    </div>

    <label class="bf-st-col bf-net-field">
      <span>{t('服务地址')}</span>
      <input
        type="url"
        class="bf-st-in"
        data-testid="settings-asr-endpoint"
        placeholder={mode === 'local' ? DEFAULT_LOCAL_ENDPOINT : DEFAULT_CLOUD_ENDPOINT}
        bind:value={endpointUrl}
      />
      {#if mode === 'local'}
        <span class="bf-st-sub">
          {isControlOnlyHost()
            ? t('可填主设备或局域网地址，例如 http://192.168.1.x:8765/v1/audio/transcriptions')
            : t('可填本机或局域网地址，例如 http://192.168.1.x:8765/v1/audio/transcriptions')}
        </span>
      {/if}
    </label>

    <VoiceMicSelectorSection />

    <VoiceProxyHostSection
      {proxyDeviceId}
      {proxyPolicy}
      {activeProxyDeviceId}
      {proxyCandidates}
      disabled={saving || loading || !configLoaded}
      onChangeProxyDevice={(nextId) => { proxyDeviceId = nextId; }}
      onChangeProxyPolicy={(nextPolicy) => { proxyPolicy = nextPolicy; }}
    />

    <VoiceHotkeySettingRow />

    <details
      class="bf-asr-adv"
      data-testid="settings-asr-advanced"
      bind:open={advOpen}
    >
      <summary class="bf-asr-adv-sum">{t('高级设置')}</summary>
      <div class="bf-asr-adv-body">
        <div class="bf-asr-grid">
          <label class="bf-st-col bf-net-field">
            <span>{t('模型名称')}</span>
            <input
              type="text"
              class="bf-st-in"
              data-testid="settings-asr-model"
              placeholder={mode === 'local' ? t('留空自动使用服务端默认模型（如 qwen3-asr-1.7b-yiwei）') : 'whisper-1'}
              bind:value={model}
            />
          </label>

          <label class="bf-st-col bf-net-field">
            <span>{t('识别语言')}</span>
            <select class="bf-st-sel" data-testid="settings-asr-language" bind:value={language}>
              <option value="auto">{t('自动识别')}</option>
              <option value="zh">{t('中文')}</option>
              <option value="en">English</option>
            </select>
          </label>
        </div>

        <label class="bf-st-row bf-asr-toggle">
          <div class="bf-st-meta">
            <span class="bf-st-lbl">{t('要点化整理')}</span>
            <span class="bf-st-sub">{t('将口语化语音转写结果自动做轻度断句与分点排版')}</span>
          </div>
          <input
            type="checkbox"
            class="bf-st-chk"
            data-testid="settings-asr-bullets-toggle"
            bind:checked={formatBullets}
          />
        </label>

        {#if mode === 'cloud' || hasApiKey}
          <div class="bf-st-col bf-net-field">
            <div class="bf-st-row">
              <span>{t('云端 API Key')}</span>
              {#if hasApiKey}
                <button
                  type="button"
                  class="bf-st-sec"
                  data-testid="settings-asr-clear-key-btn"
                  disabled={saving || loading || !configLoaded}
                  onclick={() => void saveConfig({ clearApiKey: true })}
                >
                  {t('清除密钥')}
                </button>
              {/if}
            </div>
            <input
              bind:this={apiKeyInputEl}
              type="password"
              autocomplete="off"
              class="bf-st-in"
              data-testid="settings-asr-api-key"
              placeholder={hasApiKey ? t('已由内核保险箱托管 · 输入新 Key 覆盖') : t('可选：输入云端服务 API Key')}
            />
          </div>
        {/if}
      </div>
    </details>

    <div class="bf-st-row">
      <div class="bf-st-inline">
        <button
          type="button"
          class="bf-st-sec"
          data-testid="settings-asr-test-btn"
          disabled={testing || !endpointUrl.trim()}
          onclick={() => void handleTestConnection()}
        >
          {testing ? t('测试中…') : t('测试连接')}
        </button>
        <button
          type="button"
          class="bf-st-pri"
          data-testid="settings-asr-save-btn"
          disabled={saving || loading || !configLoaded}
          onclick={() => void saveConfig()}
        >
          {saving ? t('保存中…') : t('保存配置')}
        </button>
      </div>
      {#if feedback}
        <span
          class={feedback.ok ? 'bf-asr-ok' : 'bf-st-err'}
          role="status"
          data-testid="settings-asr-feedback"
        >
          {feedback.text}
        </span>
      {/if}
    </div>
  {:else if feedback && !feedback.ok}
    <span class="bf-st-err" role="status" data-testid="settings-asr-feedback">
      {feedback.text}
    </span>
  {/if}
</section>
