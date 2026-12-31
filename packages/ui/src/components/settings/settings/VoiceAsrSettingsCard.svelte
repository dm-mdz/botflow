<script lang="ts">
  import './settings_shared.css';
  import './voice_asr_card.css';
  import { tick } from 'svelte';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { callSettingsRpc, callSettingsSensitiveRpc } from '../../../bindings/actions/settings_rpc_actions';
  import { probeNativeAsr } from '../../../bindings/actions/voice_native_asr';
  import { isControlOnlyHost } from '../../../app/host_platform_adapter';
  import { prefsStore } from '../../../bindings/prefs.svelte';
  import { routerStore } from '../../../bindings/router.svelte';
  import {
    voiceAsrConfigStore, type RawVoiceAsrConfigResponse, type VoiceProxyCandidate, type VoiceProxyPolicy,
  } from '../../../bindings/voice_asr_config.svelte';
  import VoiceAsrAdvancedSection from './VoiceAsrAdvancedSection.svelte';
  import VoiceHotkeySettingRow from './VoiceHotkeySettingRow.svelte';
  import VoiceMicSelectorSection from './VoiceMicSelectorSection.svelte';
  import VoiceProxyHostSection from './VoiceProxyHostSection.svelte';
  import {
    DEFAULT_CLOUD_ENDPOINT, DEFAULT_LOCAL_ENDPOINT, formatVoiceAsrTestFeedback, parseLoadedVoiceAsrConfig, type AsrMode,
  } from './voice_asr_card_helpers';

  let enabled = $state(false);
  let mode = $state<AsrMode>('local');
  let endpointUrl = $state(DEFAULT_LOCAL_ENDPOINT);
  let model = $state('');
  let language = $state('auto');
  let formatBullets = $state(true);
  let preferredMic = $state('');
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
  let nativeProbe = $state<Awaited<ReturnType<typeof probeNativeAsr>> | null>(null);
  let remoteConfigOpen = $state(false);
  let hasSavedRemoteUrl = $state(false);

  const nativeSupported = $derived(Boolean(nativeProbe?.supported));
  const nativeActive = $derived(nativeSupported && prefsStore.voiceNativeAsrEnabled);
  const voiceMasterEnabled = $derived(enabled || nativeActive);
  const showRemoteForm = $derived(enabled || (nativeSupported && remoteConfigOpen));
  const nativePermDenied = $derived(Boolean(nativeProbe && !nativeProbe.supported && nativeProbe.reason === 'PERMISSION_DENIED'));

  function formatNativeAsrEngineLabel(engine: string): string {
    if (engine === 'harmony_core_speech' || engine === 'ohos_core_speech') return t('鸿蒙 Core Speech Kit（端侧流式）');
    if (engine === 'apple_speech_analyzer' || engine === 'apple_sf_speech') return t('Apple Speech（端侧流式）');
    if (engine === 'android_speech_recognizer' || engine === 'android_speech') return t('Android 系统流式语音');
    return t('系统原生流式语音');
  }

  function syncStore(): void {
    voiceAsrConfigStore.update({
      enabled, language, formatBullets, preferredMic, proxyDeviceId,
      proxyPolicy, fallbackDeviceIds, activeProxyDeviceId, proxyCandidates, lastError: null,
    });
  }

  async function loadConfig(): Promise<void> {
    loading = true;
    loadError = null;
    try {
      const res = await callSettingsRpc<RawVoiceAsrConfigResponse>('voice.asr.config.get', {});
      hasSavedRemoteUrl = Boolean(typeof res.endpoint_url === 'string' && res.endpoint_url.trim());
      const parsed = parseLoadedVoiceAsrConfig(res);
      enabled = parsed.enabled;
      mode = parsed.mode;
      endpointUrl = parsed.endpointUrl;
      model = parsed.model;
      language = parsed.language;
      formatBullets = parsed.formatBullets;
      preferredMic = parsed.preferredMic;
      hasApiKey = parsed.hasApiKey;
      proxyDeviceId = parsed.proxyDeviceId;
      proxyPolicy = parsed.proxyPolicy;
      fallbackDeviceIds = parsed.fallbackDeviceIds;
      activeProxyDeviceId = parsed.activeProxyDeviceId;
      proxyCandidates = parsed.proxyCandidates;
      advOpen = parsed.advOpen;
      configLoaded = true;
      syncStore();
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

  $effect(() => { void loadConfig(); });

  $effect(() => {
    let alive = true;
    void probeNativeAsr().then((res) => {
      if (alive) nativeProbe = res;
    });
    return () => { alive = false; };
  });

  $effect(() => {
    if (routerStore.settingsFocusSection !== 'voice-asr') return;
    let alive = true;
    void tick().then(() => {
      if (!alive) return;
      const scrollCard = () => { if (alive && cardEl) cardEl.scrollIntoView?.({ behavior: 'smooth', block: 'center' }); };
      scrollCard();
      if (typeof requestAnimationFrame === 'function') requestAnimationFrame(scrollCard);
      highlighted = true;
      routerStore.clearSettingsFocusSection();
      if (highlightTimer) clearTimeout(highlightTimer);
      highlightTimer = setTimeout(() => { highlighted = false; highlightTimer = null; }, 2200);
    });
    return () => {
      alive = false;
      if (highlightTimer) { clearTimeout(highlightTimer); highlightTimer = null; }
    };
  });

  function switchMode(next: AsrMode): void {
    mode = next;
    if (next === 'local') {
      if (!endpointUrl.trim() || endpointUrl.trim() === DEFAULT_CLOUD_ENDPOINT) endpointUrl = DEFAULT_LOCAL_ENDPOINT;
      if (model.trim() === 'whisper-1') model = '';
    } else {
      if (!endpointUrl.trim() || endpointUrl.trim() === DEFAULT_LOCAL_ENDPOINT) endpointUrl = DEFAULT_CLOUD_ENDPOINT;
      if (!model.trim()) model = 'whisper-1';
      if (!hasApiKey) advOpen = true;
    }
  }

  function enableRemoteAsr(autoSave = true): void {
    if (!endpointUrl.trim()) endpointUrl = mode === 'cloud' ? DEFAULT_CLOUD_ENDPOINT : DEFAULT_LOCAL_ENDPOINT;
    if (mode === 'cloud' && !hasApiKey) advOpen = true;
    if (loading || !configLoaded) return;
    enabled = true;
    if (autoSave) void saveConfig();
  }

  function handleToggleNative(next: boolean): void {
    if (next) {
      prefsStore.setVoiceAsrPreferredEngine('native');
      prefsStore.setVoiceNativeAsrEnabled(true);
      return;
    }
    prefsStore.setVoiceAsrPreferredEngine('remote');
    remoteConfigOpen = true;
  }

  function handleToggleRemote(next: boolean): void {
    remoteConfigOpen = next;
    if (next) return;
    if (enabled && configLoaded && !loading) {
      enabled = false;
      void saveConfig();
    }
  }

  function handleToggleEnabled(next: boolean): void {
    if (!next) {
      remoteConfigOpen = false;
      if (nativeActive) prefsStore.setVoiceNativeAsrEnabled(false);
      if (enabled && configLoaded && !loading) {
        enabled = false;
        void saveConfig();
      }
      return;
    }
    if (nativeSupported) {
      if (prefsStore.voiceAsrPreferredEngine === 'remote') {
        remoteConfigOpen = true;
        if (hasSavedRemoteUrl) enableRemoteAsr(true);
        return;
      }
      prefsStore.setVoiceNativeAsrEnabled(true);
      return;
    }
    enableRemoteAsr(true);
  }

  async function saveConfig(opts?: { clearApiKey?: boolean; activateRemote?: boolean }): Promise<void> {
    if (loading || !configLoaded) return;
    if (opts?.activateRemote) {
      const trimmedUrl = endpointUrl.trim();
      if (nativeSupported && !trimmedUrl) {
        feedback = { ok: false, text: isEn() ? 'Please enter a remote ASR server URL' : '请先填写远程语音服务地址' };
        return;
      }
      if (!enabled) {
        enabled = true;
        if (!trimmedUrl) endpointUrl = mode === 'cloud' ? DEFAULT_CLOUD_ENDPOINT : DEFAULT_LOCAL_ENDPOINT;
      }
    }
    const rawKey = (apiKeyInputEl?.value ?? '').trim();
    const clearApiKey = opts?.clearApiKey === true;
    const activateRemote = opts?.activateRemote === true;
    const run = async (): Promise<void> => {
      saving = true;
      feedback = null;
      const effectiveMic = (voiceAsrConfigStore.preferredMic || preferredMic).trim();
      const payload: Record<string, unknown> = {
        enabled, mode, endpoint_url: endpointUrl.trim(), model: model.trim(), language,
        format_bullets: formatBullets, preferred_mic: effectiveMic, proxy_device_id: proxyDeviceId.trim(),
        proxy_policy: proxyPolicy, fallback_device_ids: fallbackDeviceIds,
      };
      preferredMic = effectiveMic;
      if (clearApiKey) payload.clear_api_key = true;
      else if (rawKey) payload.api_key = rawKey;
      try {
        const res = await callSettingsSensitiveRpc<{ has_api_key?: boolean; active_proxy_device_id?: string }>(
          'voice.asr.config.set',
          payload,
        );
        if (typeof res.has_api_key === 'boolean') hasApiKey = res.has_api_key;
        else if (clearApiKey) hasApiKey = false;
        else if (rawKey) hasApiKey = true;
        if (typeof res.active_proxy_device_id === 'string' && res.active_proxy_device_id.trim()) {
          activeProxyDeviceId = res.active_proxy_device_id.trim();
        }
        hasSavedRemoteUrl = Boolean(endpointUrl.trim());
        if (activateRemote && nativeSupported && enabled) prefsStore.setVoiceAsrPreferredEngine('remote');
        feedback = { ok: true, text: t('语音输入配置已保存') };
        syncStore();
      } catch (err) {
        feedback = { ok: false, text: err instanceof Error ? err.message : t('保存语音输入配置失败') };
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
      const testParams: Record<string, unknown> = { mode, endpoint_url: endpointUrl.trim(), model: model.trim(), language };
      if (proxyDeviceId.trim()) testParams.proxy_device_id = proxyDeviceId.trim();
      const res = await callSettingsRpc<{ ok?: boolean; latency_ms?: number; message?: string; executed_on_device_id?: string; failover_used?: boolean }>('voice.asr.test', testParams, { timeoutMs: 15_000 });
      const formatted = formatVoiceAsrTestFeedback(res, proxyCandidates);
      if (formatted.activeProxyId) activeProxyDeviceId = formatted.activeProxyId;
      feedback = { ok: formatted.ok, text: formatted.text };
    } catch (err) {
      feedback = { ok: false, text: err instanceof Error ? err.message : t('连接失败，请检查服务地址') };
    } finally {
      testing = false;
    }
  }
</script>

<section bind:this={cardEl} id="settings-voice-asr-card" class="bf-st-card" class:bf-asr-highlight={highlighted} data-testid="settings-asr-card">
  <div class="bf-st-row bf-asr-hdr-row">
    <div class="bf-st-meta">
      <h4 class="bf-st-card-h">{t('语音输入（ASR）')}</h4>
      <span class="bf-st-sub">{isControlOnlyHost() ? t('支持主设备、局域网或云端语音转写') : t('支持本机、局域网或云端语音转写')}</span>
    </div>
    <div class="bf-st-inline bf-asr-hdr-ctl">
      {#if nativeActive}
        <span class="bf-asr-ok bf-asr-native-badge" data-testid="settings-asr-native-active-badge">{t('系统原生已开启')}</span>
      {:else if configLoaded && !enabled}
        <span class="bf-asr-off" data-testid="settings-asr-off-badge">{t('已关闭')}</span>
      {/if}
      <label class="bf-st-inline bf-asr-toggle">
        <span class="bf-st-sub">{t('启用语音输入')}</span>
        <input
          type="checkbox" class="bf-st-chk" data-testid="settings-asr-enabled-toggle"
          checked={voiceMasterEnabled} disabled={!nativeSupported && (loading || !configLoaded)}
          onchange={(ev) => handleToggleEnabled((ev.currentTarget as HTMLInputElement).checked)}
        />
      </label>
    </div>
  </div>

  {#if nativeSupported}
    <div class="bf-asr-native" data-testid="settings-asr-native-section">
      <div class="bf-st-row bf-asr-native-row">
        <div class="bf-st-meta">
          <span class="bf-st-lbl">{t('系统原生流式语音')}</span>
          <span class="bf-st-sub" data-testid="settings-asr-native-engine">{t('当前引擎：{engine} · 免配置服务地址', { engine: formatNativeAsrEngineLabel(nativeProbe?.engine ?? '') })}</span>
        </div>
        <label class="bf-st-inline bf-asr-toggle">
          <span class="bf-st-sub">{t('优先使用系统原生流式语音（推荐）')}</span>
          <input type="checkbox" class="bf-st-chk" data-testid="settings-asr-native-toggle" checked={prefsStore.voiceNativeAsrEnabled} onchange={(ev) => handleToggleNative((ev.currentTarget as HTMLInputElement).checked)} />
        </label>
      </div>
      <div class="bf-st-row bf-asr-native-row">
        <div class="bf-st-meta">
          <span class="bf-st-sub">{isEn() ? 'Remote / LAN ASR fallback server' : '远程 / 局域网语音服务（兜底或替代）'}</span>
        </div>
        <label class="bf-st-inline bf-asr-toggle">
          <span class="bf-st-sub">{isEn() ? 'Configure remote ASR' : '配置远程转写服务'}</span>
          <input type="checkbox" class="bf-st-chk" data-testid="settings-asr-remote-toggle" checked={enabled || remoteConfigOpen} onchange={(ev) => handleToggleRemote((ev.currentTarget as HTMLInputElement).checked)} />
        </label>
      </div>
      <p class="bf-st-sub bf-asr-native-hint">{t('若无法收音，请前往「系统设置 → 应用权限 → 麦克风 / 语音识别」开启权限')}</p>
    </div>
  {:else if nativePermDenied}
    <div class="bf-asr-perm-warn" role="alert" data-testid="settings-asr-native-perm-hint">
      <span class="bf-st-err">{t('系统麦克风或语音识别权限未开启，请前往「系统设置 → 应用权限 → 麦克风 / 语音识别」开启权限后重试')}</span>
    </div>
  {/if}

  {#if loadError}
    <div class="bf-asr-load-err" role="alert" data-testid="settings-asr-load-error">
      <span class="bf-st-err">{loadError}</span>
      <button type="button" class="bf-st-sec" data-testid="settings-asr-retry-btn" disabled={loading} onclick={() => void loadConfig()}>{loading ? t('加载中…') : t('重试')}</button>
    </div>
  {/if}

  {#if showRemoteForm}
    <div class="bf-st-row">
      <span class="bf-st-lbl">{t('服务模式')}</span>
      <div class="bf-asr-seg" role="radiogroup" aria-label={t('语音服务模式')}>
        <button type="button" class="bf-asr-seg-btn" class:is-active={mode === 'local'} data-testid="settings-asr-mode-local" onclick={() => switchMode('local')}>{t('本地 / 局域网')}</button>
        <button type="button" class="bf-asr-seg-btn" class:is-active={mode === 'cloud'} data-testid="settings-asr-mode-cloud" onclick={() => switchMode('cloud')}>{t('云端服务')}</button>
      </div>
    </div>

    <label class="bf-st-col bf-net-field">
      <span>{t('服务地址')}</span>
      <input type="url" class="bf-st-in" data-testid="settings-asr-endpoint" placeholder={mode === 'local' ? DEFAULT_LOCAL_ENDPOINT : DEFAULT_CLOUD_ENDPOINT} bind:value={endpointUrl} />
      {#if mode === 'local'}
        <span class="bf-st-sub">{isControlOnlyHost() ? t('例如 http://192.168.1.x:8765/v1/audio/transcriptions') : t('例如 http://127.0.0.1:8765/v1/audio/transcriptions')}</span>
      {/if}
    </label>

    {#if !isControlOnlyHost()}
      <VoiceMicSelectorSection />
    {/if}

    <VoiceProxyHostSection
      {proxyDeviceId} {proxyPolicy} {activeProxyDeviceId} {proxyCandidates}
      disabled={saving || loading || !configLoaded}
      onChangeProxyDevice={(nextId) => { proxyDeviceId = nextId; }}
      onChangeProxyPolicy={(nextPolicy) => { proxyPolicy = nextPolicy; }}
    />

    <VoiceHotkeySettingRow />

    <VoiceAsrAdvancedSection
      bind:advOpen {mode} bind:model bind:language bind:formatBullets {hasApiKey}
      disabled={saving || loading || !configLoaded} bind:apiKeyInputEl
      onClearApiKey={() => void saveConfig({ clearApiKey: true })}
    />

    <div class="bf-st-row">
      <div class="bf-st-inline">
        <button type="button" class="bf-st-sec" data-testid="settings-asr-test-btn" disabled={testing || !endpointUrl.trim()} onclick={() => void handleTestConnection()}>
          {testing ? t('测试中…') : t('测试连接')}
        </button>
        <button type="button" class="bf-st-pri" data-testid="settings-asr-save-btn" disabled={saving || loading || !configLoaded} onclick={() => void saveConfig({ activateRemote: true })}>
          {saving ? t('保存中…') : t('保存配置')}
        </button>
      </div>
      {#if feedback}
        <span class={feedback.ok ? 'bf-asr-ok' : 'bf-st-err'} role="status" data-testid="settings-asr-feedback">
          {feedback.text}
        </span>
      {/if}
    </div>
  {:else if feedback && !feedback.ok}
    <span class="bf-st-err" role="status" data-testid="settings-asr-feedback">{feedback.text}</span>
  {/if}
</section>
