<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import {
    DEFAULT_VOICE_HOTKEY,
    formatVoiceHotkeyLabel,
    keyEventToVoiceHotkey,
    toElectronAccelerator,
    validateVoiceHotkey,
    voiceHotkeyBus,
  } from '../../lib/voice-hotkey';
  import { hostBridge, isControlOnlyHost } from '../../rpc/host_bridge';
  import { prefsStore } from '../../stores/prefs.svelte';

  const controlOnly = $derived(isControlOnlyHost());
  const isMac = $derived(!controlOnly && hostBridge.windowChromeStyle === 'mac');

  let capturing = $state(false);
  let errorMsg = $state<string | null>(null);
  let syncingGlobal = $state(false);

  const hotkeyDisplay = $derived(
    capturing
      ? t('请按下快捷键…')
      : formatVoiceHotkeyLabel(prefsStore.voiceHotkey, isMac),
  );
  const showAltATip = $derived(
    !controlOnly && !prefsStore.voiceHotkeyGlobal && prefsStore.voiceHotkey === DEFAULT_VOICE_HOTKEY,
  );

  async function syncGlobalShortcut(nextAccel: string, enabled: boolean): Promise<void> {
    if (controlOnly) return;
    syncingGlobal = true;
    try {
      if (!enabled || !nextAccel) {
        await hostBridge.setVoiceGlobalShortcut?.(null);
        return;
      }
      const res = await hostBridge.setVoiceGlobalShortcut?.(toElectronAccelerator(nextAccel));
      if (!res?.ok) {
        prefsStore.setVoiceHotkeyGlobal(false);
        const lbl = formatVoiceHotkeyLabel(nextAccel, isMac);
        errorMsg =
          res?.code === 'GLOBAL_SHORTCUT_CONFLICT'
            ? t('快捷键 {label} 已被系统或其他应用占用，已自动回退为仅窗口内生效', { label: lbl })
            : t('后台全局快捷键注册失败，已回退为仅窗口内生效');
      }
    } finally {
      syncingGlobal = false;
    }
  }

  function enterCapture(): void {
    if (capturing) return;
    capturing = true;
    errorMsg = null;
    voiceHotkeyBus.setCaptureMode(true);
    if (!controlOnly && prefsStore.voiceHotkeyGlobal) {
      void hostBridge.setVoiceGlobalShortcut?.(null);
    }
  }

  function exitCapture(resyncGlobal = true): void {
    if (!capturing) return;
    capturing = false;
    voiceHotkeyBus.setCaptureMode(false);
    if (resyncGlobal && !controlOnly && prefsStore.voiceHotkeyGlobal && prefsStore.voiceHotkey) {
      void syncGlobalShortcut(prefsStore.voiceHotkey, true);
    }
  }

  function handleCaptureKeyDown(ev: KeyboardEvent): void {
    if (!capturing) return;
    ev.preventDefault();
    ev.stopPropagation();
    if (ev.repeat) return;

    if (ev.key === 'Escape' && !ev.ctrlKey && !ev.altKey && !ev.metaKey && !ev.shiftKey) {
      errorMsg = null;
      exitCapture(true);
      return;
    }
    if (
      (ev.key === 'Backspace' || ev.key === 'Delete') &&
      !ev.ctrlKey &&
      !ev.altKey &&
      !ev.metaKey &&
      !ev.shiftKey
    ) {
      prefsStore.setVoiceHotkey('');
      errorMsg = null;
      exitCapture(false);
      if (prefsStore.voiceHotkeyGlobal) {
        prefsStore.setVoiceHotkeyGlobal(false);
        void syncGlobalShortcut('', false);
      }
      return;
    }

    const candidate = keyEventToVoiceHotkey(ev);
    if (!candidate) return;
    const verdict = validateVoiceHotkey(candidate, isMac);
    if (!verdict.ok) {
      errorMsg = t(verdict.message);
      return;
    }
    errorMsg = null;
    prefsStore.setVoiceHotkey(verdict.canonical);
    exitCapture(false);
    if (!controlOnly && prefsStore.voiceHotkeyGlobal) {
      void syncGlobalShortcut(verdict.canonical, true);
    }
  }

  function handleResetDefault(): void {
    errorMsg = null;
    if (capturing) exitCapture(false);
    prefsStore.resetVoiceHotkey();
    if (!controlOnly && prefsStore.voiceHotkeyGlobal) {
      void syncGlobalShortcut(DEFAULT_VOICE_HOTKEY, true);
    }
  }

  function handleToggleGlobal(next: boolean): void {
    if (controlOnly || syncingGlobal) return;
    errorMsg = null;
    if (next && !prefsStore.voiceHotkey) {
      errorMsg = t('请先设置语音快捷键后再开启后台全局触发');
      return;
    }
    prefsStore.setVoiceHotkeyGlobal(next);
    void syncGlobalShortcut(prefsStore.voiceHotkey, next);
  }

  $effect(() => () => {
    if (capturing) exitCapture(true);
  });
</script>

<div class="bf-st-col bf-net-field" data-testid="settings-voice-hotkey-section">
  <div class="bf-st-row">
    <div class="bf-st-meta">
      <span class="bf-st-lbl">{t('语音快捷键')}</span>
      <span class="bf-st-sub">
        {controlOnly
          ? t('外接键盘在窗口内可按 ⌥A 切换语音输入')
          : t('默认窗口内全局生效（含输入框聚焦态），点击录入框可自定义组合键，Esc 取消、Backspace 清空')}
      </span>
    </div>
    {#if !controlOnly}
      <div class="bf-st-inline">
        <button
          type="button"
          class="bf-st-sec bf-vhk-capture"
          class:is-capturing={capturing}
          data-testid="settings-voice-hotkey-input"
          aria-pressed={capturing}
          onclick={() => (capturing ? exitCapture(true) : enterCapture())}
          onblur={() => exitCapture(true)}
          onkeydown={handleCaptureKeyDown}
        >
          {hotkeyDisplay}
        </button>
        <button
          type="button"
          class="bf-st-sec"
          data-testid="settings-voice-hotkey-reset"
          disabled={prefsStore.voiceHotkey === DEFAULT_VOICE_HOTKEY}
          onclick={handleResetDefault}
        >
          {t('恢复默认')}
        </button>
      </div>
    {/if}
  </div>

  {#if errorMsg}
    <span class="bf-st-err" role="alert" data-testid="settings-voice-hotkey-error">{errorMsg}</span>
  {:else if showAltATip}
    <span class="bf-st-sub" data-testid="settings-voice-hotkey-alt-a-tip">
      {t('若微信/QQ 等软件已占用系统级 Alt+A，可点击上方改绑其他组合（如 Alt+V）')}
    </span>
  {/if}

  {#if !controlOnly}
    <label class="bf-st-row bf-asr-toggle">
      <div class="bf-st-meta">
        <span class="bf-st-lbl">{t('允许窗口后台全局触发')}</span>
        <span class="bf-st-sub">
          {t('开启后即使切换至其他应用也能唤起 BotFlow 语音输入；若与系统或微信截图冲突将自动提示')}
        </span>
      </div>
      <input
        type="checkbox"
        class="bf-st-chk"
        data-testid="settings-voice-hotkey-global"
        checked={prefsStore.voiceHotkeyGlobal}
        disabled={syncingGlobal || !prefsStore.voiceHotkey}
        onchange={(ev) => handleToggleGlobal((ev.currentTarget as HTMLInputElement).checked)}
      />
    </label>
  {/if}
</div>

<style>
  .bf-vhk-capture {
    min-width: 112px;
    font-family: var(--font-mono, ui-monospace, monospace);
    text-align: center;
  }
  .bf-vhk-capture.is-capturing {
    border-color: var(--color-accent);
    color: var(--color-accent);
  }
</style>
