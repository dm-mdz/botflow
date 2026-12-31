<script lang="ts">
  interface Props {
    panelName?: string;
    error: unknown;
    onReset: () => void;
  }

  let { panelName = '面板', error, onReset }: Props = $props();

  const message = $derived.by(() => {
    if (error instanceof Error && error.message.trim().length > 0) {
      return error.message;
    }
    if (typeof error === 'string' && error.trim().length > 0) {
      return error;
    }
    return '组件渲染遇到异常，已隔离以保护其他区域正常运行。';
  });

  $effect(() => {
    console.error(`[BotFlow:boundary:${panelName}] ${message}`);
  });
</script>

<section
  class="bf-error-fallback"
  role="alert"
  aria-live="assertive"
  data-testid="error-fallback"
  data-panel={panelName}
>
  <div class="bf-error-icon" aria-hidden="true">!</div>
  <h3 class="bf-error-title">{panelName}加载异常</h3>
  <p class="bf-error-detail">{message}</p>
  <button type="button" class="bf-error-retry" onclick={onReset}>重新加载</button>
</section>

<style>
  .bf-error-fallback {
    display: flex;
    flex-direction: column;
    align-items: center;
    justify-content: center;
    gap: var(--space-2);
    height: 100%;
    min-height: 160px;
    padding: var(--space-5);
    text-align: center;
    background: var(--color-surface-elevated);
    border: 1px solid var(--color-border-subtle);
    border-radius: var(--radius-md);
    color: var(--color-text-primary);
  }

  .bf-error-icon {
    width: 32px;
    height: 32px;
    border-radius: var(--radius-pill);
    display: inline-flex;
    align-items: center;
    justify-content: center;
    background: var(--color-danger-subtle);
    color: var(--color-danger);
    font-weight: 700;
    font-size: 0.95rem;
  }

  .bf-error-title {
    margin: 0;
    font-size: 0.95rem;
    font-weight: 600;
    color: var(--color-text-primary);
  }

  .bf-error-detail {
    margin: 0;
    max-width: 320px;
    font-size: 0.82rem;
    color: var(--color-text-secondary);
    line-height: 1.5;
    word-break: break-word;
  }

  .bf-error-retry {
    margin-top: var(--space-2);
    padding: var(--space-2) var(--space-4);
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-strong);
    background: var(--color-surface-card);
    color: var(--color-text-primary);
    cursor: pointer;
    font-size: 0.82rem;
    font-weight: 500;
  }

  .bf-error-retry:hover {
    background: var(--color-surface-hover);
  }
</style>
