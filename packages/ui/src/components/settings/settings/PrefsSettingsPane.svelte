<script lang="ts">
  import './settings_shared.css';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { REGISTERED_SHORTCUTS } from '../../../lib/shortcuts';
  import { formatVoiceHotkeyLabel } from '../../../lib/voice_hotkey';
  import { getHostPlatform, hostBridge, isControlOnlyHost, isTouchTabletHost } from '../../../app/host_platform_adapter';
  import {
    DEFAULT_ZOOM_PCT,
    MAX_ZOOM_PCT,
    MIN_ZOOM_PCT,
    prefsStore,
    type PrefLanguage,
    type ProcessFoldMode,
    type SystemNoticeDisplayMode,
    type ThemeMode,
  } from '../../../bindings/prefs.svelte';
  import AppVersionUpdateCard from './AppVersionUpdateCard.svelte';
  import ClientDiagCard from './ClientDiagCard.svelte';
  import VoiceAsrSettingsCard from './VoiceAsrSettingsCard.svelte';

  const themeOptions = $derived<ReadonlyArray<{ id: ThemeMode; label: string }>>([
    { id: 'system', label: t('跟随系统') },
    { id: 'light', label: t('日间') },
    { id: 'dark', label: t('夜间') },
  ]);

  const processFoldOptions = $derived<ReadonlyArray<{ id: ProcessFoldMode; label: string }>>([
    { id: 'auto', label: t('完成后自动折叠') },
    { id: 'always_fold', label: t('默认折叠（推荐）') },
    { id: 'always_expand', label: t('默认展开') },
  ]);

  const systemNoticeOptions = $derived<
    ReadonlyArray<{ id: SystemNoticeDisplayMode; label: string }>
  >([
    { id: 'expand', label: t('默认展开') },
    { id: 'collapse', label: t('默认折叠（推荐）') },
    { id: 'hide', label: t('隐藏') },
  ]);

  interface Props {
    showVersionCard?: boolean;
  }

  let { showVersionCard }: Props = $props();

  function readPortraitMobile(): boolean {
    if (typeof document !== 'undefined') {
      const rootMode = document.documentElement?.dataset?.shellMode;
      if (rootMode === 'phone_portrait') return true;
      const shellMode = document.querySelector('.bf-app')?.getAttribute('data-shell-mode');
      if (shellMode === 'phone_portrait') return true;
      if (shellMode === 'three_pane') return false;
    }
    if (typeof window !== 'undefined' && typeof window.matchMedia === 'function') {
      if (window.matchMedia('(max-width: 640px)').matches) return true;
      if ((isControlOnlyHost() || isTouchTabletHost()) && window.matchMedia('(orientation: portrait) and (max-width: 819px)').matches) return true;
    }
    return false;
  }

  let isPortraitMobile = $state(readPortraitMobile());
  const isMobileHost = $derived(
    isControlOnlyHost() || isTouchTabletHost() || ['ios', 'ipad', 'android', 'android_tablet', 'harmonyos'].includes(getHostPlatform()),
  );
  const shouldShowVersionCard = $derived(!isMobileHost && (showVersionCard ?? isPortraitMobile));
  const hideDesktopOnlyControls = $derived(isMobileHost || isPortraitMobile);

  $effect(() => {
    if (typeof window === 'undefined' || typeof window.matchMedia !== 'function') return;
    const mq = window.matchMedia('(max-width: 640px)');
    const onChange = (): void => { isPortraitMobile = readPortraitMobile(); };
    mq.addEventListener('change', onChange);
    return () => mq.removeEventListener('change', onChange);
  });

  const LANG_OPTIONS: ReadonlyArray<{ id: PrefLanguage; label: string }> = [
    { id: 'zh-CN', label: '简体中文' }, { id: 'en-US', label: 'English' },
  ];
  const controlOnly = $derived(isControlOnlyHost());
  const isMac = $derived(!controlOnly && hostBridge.windowChromeStyle === 'mac');
  const tapHaptic = (): void => { void hostBridge.triggerHaptic?.('selection')?.catch(() => undefined); };
  const handleToggleTrayIcon = (checked: boolean): void => { tapHaptic(); prefsStore.setShowTrayIcon(checked); };
</script>

<div class="bf-st-stack" data-testid="settings-prefs-pane">
  <section class="bf-st-card">
    <h4 class="bf-st-card-title">{t('外观与语言')}</h4>

    <div class="bf-st-row">
      <div class="bf-st-meta">
        <span class="bf-st-lbl">{t('主题')}</span>
      </div>
      <div class="bf-seg" role="radiogroup" aria-label={t('外观主题')}>
        {#each themeOptions as opt (opt.id)}
          <button
            type="button"
            class="bf-seg-btn"
            class:is-active={prefsStore.themeMode === opt.id}
            onclick={() => { tapHaptic(); prefsStore.setThemeMode(opt.id); }}
          >
            {opt.label}
          </button>
        {/each}
      </div>
    </div>

    <div class="bf-st-row">
      <div class="bf-st-meta">
        <span class="bf-st-lbl">{t('显示语言')}</span>
      </div>
      <select
        class="bf-st-sel"
        aria-label={t('显示语言')}
        data-testid="settings-language-select"
        value={prefsStore.language}
        onchange={(ev) =>
          prefsStore.setLanguage((ev.currentTarget as HTMLSelectElement).value as PrefLanguage)}
      >
        {#each LANG_OPTIONS as opt (opt.id)}
          <option value={opt.id}>{opt.label}</option>
        {/each}
      </select>
    </div>

    {#if !hideDesktopOnlyControls}
      <div class="bf-st-row">
        <div class="bf-st-meta">
          <span class="bf-st-lbl">{t('界面缩放')}</span>
          <span class="bf-st-sub">{t('快捷键 Ctrl / ⌘ + - / + / 0')}</span>
        </div>
        <div class="bf-font-ctrl" data-testid="settings-zoom">
          <button
            type="button"
            class="bf-st-sec"
            aria-label={t('缩小界面')}
            data-testid="settings-zoom-out"
            disabled={prefsStore.zoomPct <= MIN_ZOOM_PCT}
            onclick={() => prefsStore.stepZoom(-1)}
          >
            -
          </button>
          <span class="bf-font-val" data-testid="settings-zoom-val">{prefsStore.zoomPct}%</span>
          <button
            type="button"
            class="bf-st-sec"
            aria-label={t('放大界面')}
            data-testid="settings-zoom-in"
            disabled={prefsStore.zoomPct >= MAX_ZOOM_PCT}
            onclick={() => prefsStore.stepZoom(1)}
          >
            +
          </button>
          {#if prefsStore.zoomPct !== DEFAULT_ZOOM_PCT}
            <button
              type="button"
              class="bf-st-sec"
              data-testid="settings-zoom-reset"
              onclick={() => prefsStore.resetZoom()}
            >
              {t('重置')}
            </button>
          {/if}
        </div>
      </div>
    {/if}
  </section>

  <section class="bf-st-card">
    <h4 class="bf-st-card-title" data-testid="prefs-behavior-heading">{hideDesktopOnlyControls ? t('输入与交互') : t('输入与桌面行为')}</h4>

    <div class="bf-st-row">
      <div class="bf-st-meta">
        <span class="bf-st-lbl">{t('思考与工具过程')}</span>
        <span class="bf-st-sub">{t('控制思考与工具卡片的默认折叠方式，折叠后随时可点击手动展开')}</span>
      </div>
      <div
        class="bf-seg"
        role="radiogroup"
        aria-label={t('思考与工具过程')}
        data-testid="settings-process-fold-mode"
      >
        {#each processFoldOptions as opt (opt.id)}
          <button
            type="button"
            class="bf-seg-btn"
            class:is-active={prefsStore.processFoldMode === opt.id}
            role="radio"
            aria-checked={prefsStore.processFoldMode === opt.id}
            data-testid="settings-process-fold-{opt.id}"
            onclick={() => { tapHaptic(); prefsStore.setProcessFoldMode(opt.id); }}
          >
            {opt.label}
          </button>
        {/each}
      </div>
    </div>

    <div class="bf-st-row">
      <div class="bf-st-meta">
        <span class="bf-st-lbl">{isEn() ? 'System notices' : '系统通知显示'}</span>
        <span class="bf-st-sub">
          {t('仅影响普通通知，报错与审批始终显示；默认折叠后仍可随时手动点击展开')}
        </span>
      </div>
      <div
        class="bf-seg"
        role="radiogroup"
        aria-label={isEn() ? 'System notices' : '系统通知显示'}
        data-testid="settings-system-notice-mode"
      >
        {#each systemNoticeOptions as opt (opt.id)}
          <button
            type="button"
            class="bf-seg-btn"
            class:is-active={prefsStore.systemNoticeDisplayMode === opt.id}
            role="radio"
            aria-checked={prefsStore.systemNoticeDisplayMode === opt.id}
            data-testid="settings-system-notice-{opt.id}"
            onclick={() => { tapHaptic(); prefsStore.setSystemNoticeDisplayMode(opt.id); }}
          >
            {opt.label}
          </button>
        {/each}
      </div>
    </div>

    <details class="bf-st-fold bf-st-fold-inset" data-testid="prefs-advanced-behavior-fold">
      <summary class="bf-st-fold-sum" data-testid="prefs-advanced-behavior-summary">
        <span class="bf-st-lbl">{t('高级选项')}</span>
        <span class="bf-st-fold-right">
          <span class="bf-st-sub">{hideDesktopOnlyControls ? t('输入时检查拼写') : `${t('输入时检查拼写')} · ${t('显示虚拟伙伴')}`}</span>
          <span class="bf-st-fold-caret" aria-hidden="true"></span>
        </span>
      </summary>
      <div class="bf-st-fold-body">
        <label class="bf-st-row bf-toggle-row">
          <div class="bf-st-meta">
            <span class="bf-st-lbl">{t('输入时检查拼写')}</span>
            <span class="bf-st-sub">{t('标记英文拼写错误')}</span>
          </div>
          <input
            type="checkbox"
            class="bf-st-chk"
            checked={prefsStore.spellcheck}
            onchange={(ev) => { tapHaptic(); prefsStore.setSpellcheck((ev.currentTarget as HTMLInputElement).checked); }}
          />
        </label>

        {#if !hideDesktopOnlyControls}
          <label class="bf-st-row bf-toggle-row" data-testid="prefs-virtual-companion-row">
            <div class="bf-st-meta">
              <span class="bf-st-lbl">{t('显示管理者虚拟伙伴')}</span>
              <span class="bf-st-sub">{t('右下角显示桌面伙伴浮窗')}</span>
            </div>
            <input
              type="checkbox"
              class="bf-st-chk"
              checked={prefsStore.showVirtualCompanion}
              onchange={(ev) => { tapHaptic(); prefsStore.setShowVirtualCompanion((ev.currentTarget as HTMLInputElement).checked); }}
            />
          </label>
        {/if}

        {#if !controlOnly}
          <label class="bf-st-row bf-toggle-row" data-testid="prefs-minimize-tray-row">
            <div class="bf-st-meta">
              <span class="bf-st-lbl">{t('关闭窗口时最小化到系统托盘')}</span>
              <span class="bf-st-sub">{t('关窗时转入后台运行')}</span>
            </div>
            <input
              type="checkbox"
              class="bf-st-chk"
              checked={prefsStore.showTrayIcon}
              onchange={(ev) => handleToggleTrayIcon((ev.currentTarget as HTMLInputElement).checked)}
            />
          </label>
        {/if}
      </div>
    </details>
  </section>

  <VoiceAsrSettingsCard />

  {#if !hideDesktopOnlyControls}
    <section class="bf-st-card">
      <details class="bf-st-fold" data-testid="prefs-shortcuts-fold">
        <summary class="bf-st-fold-sum">
          <span class="bf-st-card-title">{t('键盘快捷键')}</span>
          <span class="bf-st-fold-right">
            <span class="bf-acc-hint">{t('查看快捷键')} ({REGISTERED_SHORTCUTS.length})</span>
            <span class="bf-st-fold-caret" aria-hidden="true"></span>
          </span>
        </summary>
        <ul class="bf-st-list bf-sc-list" data-testid="settings-shortcuts-list">
          {#each REGISTERED_SHORTCUTS as sc (sc.id)}
            <li class="bf-sc-row" data-testid="settings-shortcut-row">
              <span class="bf-sc-label">{t(sc.description)}</span>
              <kbd class="bf-kbd">
                {sc.id === 'voice.toggle'
                  ? formatVoiceHotkeyLabel(prefsStore.voiceHotkey, isMac)
                  : isMac
                    ? sc.macLabel
                    : sc.winLinuxLabel}
              </kbd>
            </li>
          {/each}
        </ul>
      </details>
    </section>
  {/if}

  {#if shouldShowVersionCard}
    <AppVersionUpdateCard />
  {/if}

  <ClientDiagCard />
</div>

<style>
  .bf-toggle-row {
    cursor: pointer;
  }
  .bf-seg {
    display: inline-flex;
    flex-wrap: wrap;
    max-width: 100%;
    padding: 3px;
    border-radius: 10px;
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-subtle);
  }
  .bf-seg-btn {
    padding: 5px 12px;
    border: none;
    border-radius: 7px;
    background: transparent;
    color: var(--color-text-muted);
    font-size: var(--bf-st-fs-caption, 0.75rem);
    cursor: pointer;
  }
  .bf-seg-btn.is-active {
    background: var(--color-accent-subtle);
    color: var(--color-accent);
    font-weight: 600;
  }
  .bf-acc-hint {
    font-size: var(--bf-st-fs-caption, 0.75rem);
    color: var(--color-accent);
  }
  .bf-sc-list {
    margin-top: var(--space-3);
    padding-top: var(--space-2);
    border-top: 1px solid var(--color-border-subtle);
    gap: 6px;
  }
  .bf-sc-row {
    display: flex;
    align-items: center;
    gap: var(--space-2);
    font-size: var(--bf-st-fs-body, 0.8125rem);
  }
  .bf-sc-label {
    flex: 1;
    color: var(--color-text-secondary);
  }
  .bf-kbd {
    padding: 2px 7px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-strong);
    background: var(--color-surface-card);
    color: var(--color-text-primary);
    font-family: var(--font-mono);
    font-size: var(--bf-st-fs-caption, 0.75rem);
  }
  .bf-font-ctrl {
    display: inline-flex;
    align-items: center;
    gap: 6px;
  }
  .bf-font-val {
    min-width: 46px;
    text-align: center;
    font-family: var(--font-mono);
    font-size: var(--bf-st-fs-body, 0.8125rem);
    color: var(--color-text-primary);
  }
</style>
