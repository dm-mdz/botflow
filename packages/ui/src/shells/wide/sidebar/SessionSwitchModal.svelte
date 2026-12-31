<script lang="ts">
  import { untrack } from 'svelte';
  import { BF_ERRORS } from '@botflow/core/protocol';
  import { isBotBusy } from '../../../lib/bot_status';
  import { t } from '../../../lib/i18n/index.svelte';
import { isRpcError } from '../../../bindings/actions/rpc_error_helper';
  import {
    workspaceStore,
    type BotItem,
    type SessionSwitchMode,
    type SwitchBotSessionResult,
  } from '../../../bindings/workspace.svelte';
  import { ModalShell } from '../../../components/common';
  import { UiIcon } from '../../../components/common';
  import { findDirectConvId } from './sidebar_menu_builder';

  type BusyStrategy = 'wait' | 'force_cancel';

  interface Props {
    bot: BotItem | null;
    projId?: number;
    onClose: () => void;
    onSwitched?: (result: SwitchBotSessionResult, bot: BotItem) => void;
  }

  let { bot, projId, onClose, onSwitched }: Props = $props();

  let mode = $state<SessionSwitchMode>('handoff');
  let busyStrategy = $state<BusyStrategy>('wait');
  let submitting = $state(false);
  let errorMsg = $state<string | null>(null);
  let lastBotId = 0;

  $effect(() => {
    const id = bot?.id ?? 0;
    if (id !== lastBotId) {
      lastBotId = id;
      untrack(() => { mode = 'handoff'; });
      untrack(() => { busyStrategy = 'wait'; });
      untrack(() => { errorMsg = null; });
      untrack(() => { submitting = false; });
    }
  });

  const liveBot = $derived(bot ? (workspaceStore.getBot(bot.id) ?? bot) : null);
  const botBusy = $derived(liveBot ? isBotBusy(liveBot) : false);
  const willForceCancel = $derived(botBusy && busyStrategy === 'force_cancel');

  const confirmLabel = $derived.by(() => {
    if (submitting) return t('切换中…');
    if (willForceCancel) return t('立即中断并切换');
    return mode === 'clean' ? t('确认干净创建') : t('确认交接更换');
  });

  async function handleConfirm(): Promise<void> {
    if (!liveBot || submitting) return;
    submitting = true;
    errorMsg = null;
    try {
      const resolvedProjId = projId ?? liveBot.projId;
      const convId = findDirectConvId(resolvedProjId, liveBot.id) ?? liveBot.dmConvId ?? 0;
      const forceCancel = botBusy && busyStrategy === 'force_cancel';
      const result = await workspaceStore.switchBotSession(liveBot.id, {
        mode,
        convId,
        clearRedlines: mode === 'clean',
        forceCancel,
        deferAfterTurn: !forceCancel,
      });
      onSwitched?.(result, liveBot);
      onClose();
    } catch (err) {
      errorMsg =
        isRpcError(err) && err.code === BF_ERRORS.BF_CHAT_E_EXEC_OFFLINE
          ? t('执行电脑离线，暂时无法更换 Session')
          : err instanceof Error && err.message
            ? err.message
            : t('更换 Session 失败');
    } finally {
      submitting = false;
    }
  }
</script>

<ModalShell
  open={liveBot !== null}
  title={t('更换 Session')}
  overlayId="session-switch"
  size="md"
  onClose={() => {
    if (!submitting) onClose();
  }}
>
  {#if liveBot}
    <div class="bf-ss-box" data-testid="session-switch-modal">
      <header class="bf-ss-head">
        <div class="bf-ss-title-wrap">
          <UiIcon name="refresh" size={16} />
          <h3>{t('更换 Session')}</h3>
          <span class="bf-ss-bot-pill">{liveBot.name}</span>
        </div>
        <button
          type="button"
          class="bf-ss-x"
          aria-label={t('取消')}
          disabled={submitting}
          onclick={onClose}
        >
          ×
        </button>
      </header>

      <div class="bf-ss-modes" role="radiogroup" aria-label={t('选择更换模式')}>
        <button
          type="button"
          role="radio"
          aria-checked={mode === 'handoff'}
          class="bf-ss-option"
          class:is-selected={mode === 'handoff'}
          data-testid="session-switch-mode-handoff"
          disabled={submitting}
          onclick={() => (mode = 'handoff')}
        >
          <span class="bf-ss-radio" aria-hidden="true"></span>
          <span class="bf-ss-opt-body">
            <span class="bf-ss-opt-top">
              <span class="bf-ss-opt-title">{t('交接更换')}</span>
              <span class="bf-ss-badge">{t('推荐')}</span>
            </span>
            <span class="bf-ss-opt-desc">
              {t('保留核心上下文，按红线交接机制换绑全新 0 压缩 Session，聊天记录保留。')}
            </span>
          </span>
        </button>

        <button
          type="button"
          role="radio"
          aria-checked={mode === 'clean'}
          class="bf-ss-option"
          class:is-selected={mode === 'clean'}
          data-testid="session-switch-mode-clean"
          disabled={submitting}
          onclick={() => (mode = 'clean')}
        >
          <span class="bf-ss-radio" aria-hidden="true"></span>
          <span class="bf-ss-opt-body">
            <span class="bf-ss-opt-top">
              <span class="bf-ss-opt-title">{t('干净创建')}</span>
            </span>
            <span class="bf-ss-opt-desc">
              {t('不交接、清空旧上下文与置顶红线，绑定全新空白 Session，聊天记录保留。')}
            </span>
          </span>
        </button>
      </div>

      {#if botBusy}
        <div class="bf-ss-busy" data-testid="session-switch-busy-section">
          <div class="bf-ss-busy-head">
            <UiIcon name="alert" size={14} />
            <span>{t('该 Bot 正在输出中，请选择切换时机')}</span>
          </div>
          <div class="bf-ss-busy-choices" role="radiogroup" aria-label={t('选择忙态切换时机')}>
            <button
              type="button"
              role="radio"
              aria-checked={busyStrategy === 'wait'}
              class="bf-ss-busy-btn"
              class:is-selected={busyStrategy === 'wait'}
              data-testid="session-switch-busy-wait"
              disabled={submitting}
              onclick={() => (busyStrategy = 'wait')}
            >
              <span class="bf-ss-radio" aria-hidden="true"></span>
              <span class="bf-ss-busy-text">
                <strong>{t('等待本轮完成后切换')}</strong>
                <small>{t('安全默认：等本轮回复自然结束后自动切换')}</small>
              </span>
            </button>
            <button
              type="button"
              role="radio"
              aria-checked={busyStrategy === 'force_cancel'}
              class="bf-ss-busy-btn is-danger-opt"
              class:is-selected={busyStrategy === 'force_cancel'}
              data-testid="session-switch-busy-force"
              disabled={submitting}
              onclick={() => (busyStrategy = 'force_cancel')}
            >
              <span class="bf-ss-radio" aria-hidden="true"></span>
              <span class="bf-ss-busy-text">
                <strong>{t('立即中断当前输出并切换')}</strong>
                <small>{t('立刻取消正在生成的本轮输出并绑定新 Session')}</small>
              </span>
            </button>
          </div>
        </div>
      {/if}

      {#if errorMsg}
        <div class="bf-ss-err" role="alert" data-testid="session-switch-error">{errorMsg}</div>
      {/if}

      <footer class="bf-ss-foot">
        <button
          type="button"
          class="bf-ss-btn"
          data-testid="session-switch-cancel-btn"
          disabled={submitting}
          onclick={onClose}
        >
          {t('取消')}
        </button>
        <button
          type="button"
          class="bf-ss-btn"
          class:is-primary={!willForceCancel}
          class:is-danger={willForceCancel}
          data-testid="session-switch-confirm-btn"
          disabled={submitting}
          onclick={() => void handleConfirm()}
        >
          {confirmLabel}
        </button>
      </footer>
    </div>
  {/if}
</ModalShell>

<style>
  .bf-ss-box { display: flex; flex-direction: column; gap: var(--space-3); padding: var(--space-4); }
  .bf-ss-head { display: flex; align-items: center; justify-content: space-between; gap: var(--space-2); }
  .bf-ss-title-wrap { display: inline-flex; align-items: center; gap: 8px; min-width: 0; color: var(--color-text-primary); }
  .bf-ss-title-wrap h3 { margin: 0; font-size: 0.96rem; font-weight: 600; }
  .bf-ss-bot-pill {
    font-size: 0.74rem; padding: 1px 7px; border-radius: var(--radius-pill);
    background: var(--color-surface-elevated); border: 1px solid var(--color-border-subtle);
    color: var(--color-text-secondary); max-width: 180px; overflow: hidden; text-overflow: ellipsis; white-space: nowrap;
  }
  .bf-ss-x { width: 26px; height: 26px; border: none; border-radius: var(--radius-sm); background: transparent; color: var(--color-text-muted); font-size: 1.1rem; cursor: pointer; }
  .bf-ss-modes { display: flex; flex-direction: column; gap: 8px; }
  .bf-ss-option {
    width: 100%; display: flex; align-items: flex-start; gap: 10px; padding: 10px 12px; text-align: left;
    border-radius: var(--radius-md); border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-elevated); color: var(--color-text-primary); cursor: pointer;
    transition: border-color 0.14s ease, background 0.14s ease;
  }
  .bf-ss-option:hover:not(:disabled) { border-color: var(--color-border-strong); }
  .bf-ss-option.is-selected { border-color: var(--color-accent); background: var(--color-accent-subtle); }
  .bf-ss-radio {
    width: 14px; height: 14px; margin-top: 2px; border-radius: var(--radius-pill); flex-shrink: 0;
    border: 1.5px solid var(--color-border-strong); background: var(--color-surface-card);
  }
  .is-selected > .bf-ss-radio { border-color: var(--color-accent); border-width: 4px; }
  .is-danger-opt.is-selected > .bf-ss-radio { border-color: var(--color-danger); }
  .bf-ss-opt-body { display: flex; flex-direction: column; gap: 3px; min-width: 0; }
  .bf-ss-opt-top { display: inline-flex; align-items: center; gap: 6px; }
  .bf-ss-opt-title { font-size: 0.86rem; font-weight: 600; color: var(--color-text-primary); }
  .bf-ss-badge { font-size: 0.66rem; padding: 0 5px; border-radius: var(--radius-pill); background: var(--color-accent); color: var(--color-text-inverse); }
  .bf-ss-opt-desc { font-size: 0.76rem; line-height: 1.45; color: var(--color-text-secondary); }
  .bf-ss-busy {
    display: flex; flex-direction: column; gap: 8px; padding: 10px 12px; border-radius: var(--radius-md);
    border: 1px solid var(--color-warning); background: var(--color-warning-subtle);
  }
  .bf-ss-busy-head { display: inline-flex; align-items: center; gap: 6px; font-size: 0.78rem; font-weight: 600; color: var(--color-warning); }
  .bf-ss-busy-choices { display: flex; flex-direction: column; gap: 6px; }
  .bf-ss-busy-btn {
    width: 100%; display: flex; align-items: flex-start; gap: 8px; padding: 7px 10px; text-align: left;
    border-radius: var(--radius-sm); border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-card); color: var(--color-text-primary); cursor: pointer;
  }
  .bf-ss-busy-btn.is-selected { border-color: var(--color-accent); }
  .bf-ss-busy-btn.is-danger-opt.is-selected { border-color: var(--color-danger); }
  .bf-ss-busy-text { display: flex; flex-direction: column; gap: 2px; }
  .bf-ss-busy-text strong { font-size: 0.78rem; font-weight: 600; }
  .bf-ss-busy-text small { font-size: 0.72rem; color: var(--color-text-secondary); }
  .bf-ss-err { padding: 7px 10px; border-radius: var(--radius-sm); background: var(--color-danger-subtle); color: var(--color-danger); font-size: 0.76rem; }
  .bf-ss-foot { display: flex; justify-content: flex-end; gap: var(--space-2); }
  .bf-ss-btn {
    padding: 6px 14px; border-radius: var(--radius-sm); border: 1px solid var(--color-border-strong);
    background: var(--color-surface-elevated); color: var(--color-text-primary); font-size: 0.8rem; cursor: pointer;
  }
  .bf-ss-btn.is-primary { border-color: var(--color-accent); background: var(--color-accent); color: var(--color-text-inverse); font-weight: 600; }
  .bf-ss-btn.is-danger { border-color: var(--color-danger); background: var(--color-danger); color: var(--color-text-inverse); font-weight: 600; }
  .bf-ss-btn:disabled { opacity: 0.6; cursor: default; }
</style>
