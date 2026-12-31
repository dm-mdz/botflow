<script lang="ts">
  import { t } from '../../../lib/i18n/index.svelte';
  import type { AsrMode } from './voice_asr_card_helpers';

  interface Props {
    advOpen: boolean;
    mode: AsrMode;
    model: string;
    language: string;
    formatBullets: boolean;
    hasApiKey: boolean;
    disabled: boolean;
    apiKeyInputEl?: HTMLInputElement | null;
    onClearApiKey: () => void;
  }

  let {
    advOpen = $bindable(),
    mode,
    model = $bindable(),
    language = $bindable(),
    formatBullets = $bindable(),
    hasApiKey,
    disabled,
    apiKeyInputEl = $bindable(null),
    onClearApiKey,
  }: Props = $props();
</script>

<details class="bf-asr-adv" data-testid="settings-asr-advanced" bind:open={advOpen}>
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
        <span class="bf-st-sub">{t('转写后自动断句整理')}</span>
      </div>
      <input type="checkbox" class="bf-st-chk" data-testid="settings-asr-bullets-toggle" bind:checked={formatBullets} />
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
              {disabled}
              onclick={onClearApiKey}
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
