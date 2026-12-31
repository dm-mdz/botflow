<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import { pushRouter, TOPICS } from '../../bindings/actions/chat_rpc_actions';

  interface Props {
    convId: number;
  }

  interface AcpToastItem {
    id: number;
    code: string;
    level: string;
    message: string;
    allowMute: boolean;
  }

  const RESTART_CODES = new Set([
    'ACP_PROC_RESTART_BOUNDARY',
    'ACP_PROC_RECOVERING',
    'ACP_PROC_RECOVERED',
  ]);
  const CIRCUIT_CODES = new Set([
    'HANDOFF_SAME_BLOCKER_CIRCUIT_OPEN',
    'HANDOFF_HOURLY_CAP_REACHED',
  ]);
  const WATCHED_CODES = new Set([
    ...RESTART_CODES,
    'ACP_WATERMARK_WARN',
    'ACP_WATERMARK_HANDOFF',
    ...CIRCUIT_CODES,
  ]);

  const DEDUPE_WINDOW_MS = 5_000;

  let { convId }: Props = $props();
  let toast = $state<AcpToastItem | null>(null);
  let muteChecked = $state(false);
  let restartMutedForSession = $state(false);
  let seq = 0;
  let hideTimer: ReturnType<typeof setTimeout> | null = null;
  const recentNotices = new Map<string, number>();

  function clearTimer(): void {
    if (hideTimer !== null) {
      clearTimeout(hideTimer);
      hideTimer = null;
    }
  }

  function dismiss(): void {
    clearTimer();
    if (muteChecked && toast?.allowMute) {
      restartMutedForSession = true;
    }
    toast = null;
    muteChecked = false;
  }

  function showToast(item: AcpToastItem): void {
    clearTimer();
    muteChecked = false;
    toast = item;
    const durationMs = CIRCUIT_CODES.has(item.code) || item.level === 'error' ? 8000 : 5000;
    hideTimer = setTimeout(() => {
      dismiss();
    }, durationMs);
  }

  $effect(() => {
    const unsub = pushRouter.onTopic(TOPICS.TOPIC_TURN_STREAM, (payload: unknown) => {
      if (!payload || typeof payload !== 'object') return;
      const raw = payload as Record<string, unknown>;
      if (raw.kind !== 'notice') return;
      const code = typeof raw.code === 'string' ? raw.code.trim() : '';
      const rawLevel = typeof raw.level === 'string' ? raw.level.trim().toLowerCase() : '';
      const isWatched = WATCHED_CODES.has(code);
      const isGeneralAlert = rawLevel === 'warn' || rawLevel === 'error';
      if (!isWatched && !isGeneralAlert) return;
      const evConvId = typeof raw.conv_id === 'number' ? raw.conv_id : 0;
      if (evConvId > 0 && convId > 0 && evConvId !== convId) return;
      const allowMute = RESTART_CODES.has(code);
      if (allowMute && restartMutedForSession) return;
      const fallbackMsg =
        code === 'HANDOFF_SAME_BLOCKER_CIRCUIT_OPEN'
          ? t('连续同卡点已触发熔断，请先介入排查')
          : code === 'HANDOFF_HOURLY_CAP_REACHED'
            ? t('1 小时内换班次数已达上限')
            : '';
      const msg = (typeof raw.message === 'string' ? raw.message.trim() : '') || fallbackMsg;
      if (!msg) return;
      const level = rawLevel || (CIRCUIT_CODES.has(code) ? 'error' : 'info');
      const now = Date.now();
      const dedupeKey = `${evConvId}|${code}|${msg}`;
      const prevAt = recentNotices.get(dedupeKey);
      if (prevAt !== undefined && now - prevAt < DEDUPE_WINDOW_MS) return;
      recentNotices.set(dedupeKey, now);
      if (recentNotices.size > 32) {
        for (const [k, ts] of recentNotices) {
          if (now - ts >= DEDUPE_WINDOW_MS) recentNotices.delete(k);
        }
      }
      showToast({ id: ++seq, code, level, message: msg, allowMute });
    });
    return () => {
      clearTimer();
      unsub();
    };
  });
</script>

{#if toast}
  <aside
    class="bf-acp-toast"
    class:is-warn={toast.level === 'warn'}
    class:is-error={toast.level === 'error'}
    role="status"
    aria-live="polite"
    data-testid="chat-acp-toast"
    data-code={toast.code}
  >
    <div class="bf-acp-toast-row">
      <span class="bf-acp-toast-msg">{toast.message}</span>
      <button type="button" class="bf-acp-toast-close" aria-label="关闭提示" onclick={dismiss}
        >×</button
      >
    </div>
    {#if toast.allowMute}
      <label class="bf-acp-toast-mute">
        <input type="checkbox" bind:checked={muteChecked} />
        <span>本次会话不再提示</span>
      </label>
    {/if}
  </aside>
{/if}

<style>
  .bf-acp-toast {
    position: fixed;
    top: calc(var(--titlebar-h, 48px) + 12px);
    right: 20px;
    z-index: var(--z-toast);
    max-width: min(340px, calc(100vw - 32px));
    padding: 10px 12px;
    border-radius: var(--radius-md);
    border: 1px solid var(--color-border-strong);
    background: var(--color-surface-card);
    color: var(--color-text-primary);
    box-shadow: var(--shadow-float);
    font-size: 0.78rem;
    line-height: 1.4;
    box-sizing: border-box;
  }
  .bf-acp-toast.is-warn {
    border-color: var(--color-warning);
  }
  :global(.bf-chat:has(.bf-drop-menu)) .bf-acp-toast,
  :global(.ph-chat-root:has(.bf-drop-menu)) .bf-acp-toast {
    z-index: var(--z-base);
  }
  .bf-acp-toast.is-error {
    border-color: var(--color-danger);
  }
  .bf-acp-toast-row {
    display: flex;
    align-items: flex-start;
    gap: 8px;
  }
  .bf-acp-toast-msg {
    flex: 1;
  }
  .bf-acp-toast-close {
    border: none;
    background: transparent;
    color: var(--color-text-secondary);
    cursor: pointer;
    font-size: 0.9rem;
    line-height: 1;
    padding: 0 2px;
  }
  .bf-acp-toast-mute {
    margin-top: 6px;
    display: inline-flex;
    align-items: center;
    gap: 5px;
    font-size: 0.72rem;
    color: var(--color-text-secondary);
    cursor: pointer;
  }
</style>
