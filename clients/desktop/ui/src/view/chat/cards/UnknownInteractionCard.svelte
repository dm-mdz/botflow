<script lang="ts">
  import './chat-approval-cards.css';
  import { t } from '../../../lib/i18n/index.svelte';
  import type {
    InteractionHostContext,
    InteractionReceipt,
    InteractionRequest,
  } from '../../../lib/interaction-registry';
  import UiIcon from '../../common/UiIcon.svelte';

  interface Props {
    request: InteractionRequest;
    context: InteractionHostContext;
    onReceipt: (receipt: InteractionReceipt) => Promise<void>;
  }

  let { request, onReceipt }: Props = $props();
  let busy = $state(false);
  let errorMsg = $state<string | null>(null);

  async function submit(action: 'allow_once' | 'deny'): Promise<void> {
    if (busy) return;
    busy = true;
    errorMsg = null;
    try {
      await onReceipt({
        requestId: request.id,
        kind: request.kind,
        action,
      });
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : t('提交失败');
    } finally {
      busy = false;
    }
  }
</script>

<div
  class="bf-ap-card"
  data-interaction-kind={request.kind}
  data-interaction-fallback="true"
  data-testid="unknown-interaction-card-{request.id}"
>
  <div class="bf-ap-head">
    <span class="bf-ap-ico">
      <UiIcon name="blocks" size={14} />
    </span>
    <span class="bf-ap-kind">{request.title || t('待处理交互')}</span>
    <span class="bf-ap-badge">{request.rawKind || request.kind}</span>
  </div>

  {#if request.detail}
    <p class="bf-ap-sub">{request.detail}</p>
  {:else}
    <p class="bf-ap-sub">{t('收到新类型交互请求，可安全拒绝或确认放行。')}</p>
  {/if}

  {#if errorMsg}
    <p class="bf-ap-err" role="alert">{errorMsg}</p>
  {/if}

  <div class="bf-ap-actions">
    <button
      type="button"
      class="bf-ap-btn is-danger"
      disabled={busy}
      data-testid="unknown-interaction-deny-{request.id}"
      onclick={() => void submit('deny')}
    >
      {t('拒绝')}
    </button>
    <button
      type="button"
      class="bf-ap-btn is-primary"
      disabled={busy}
      data-testid="unknown-interaction-allow-{request.id}"
      onclick={() => void submit('allow_once')}
    >
      {t('确认')}
    </button>
  </div>
</div>
