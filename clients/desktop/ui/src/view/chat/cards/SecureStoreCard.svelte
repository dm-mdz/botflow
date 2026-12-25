<script lang="ts">
  import './chat-approval-cards.css';
  import type {
    InteractionHostContext,
    InteractionReceipt,
    InteractionRequest,
  } from '../../../lib/interaction-registry';
  import { routerStore } from '../../../stores/router.svelte';
  import type { TodoItem } from '../../../stores/todos.svelte';
  import UiIcon from '../../common/UiIcon.svelte';

  interface Props {
    todo?: TodoItem;
    request?: InteractionRequest;
    context?: InteractionHostContext;
    onReceipt?: (receipt: InteractionReceipt) => Promise<void>;
  }

  let { todo, request, onReceipt }: Props = $props();

  const effectiveTodo = $derived(todo ?? request?.todo);

  function handleOpenSecureModal(): void {
    if (!effectiveTodo) return;
    if (request && onReceipt) {
      void onReceipt({
        requestId: request.id,
        kind: request.kind,
        action: 'open_modal',
      });
      return;
    }
    routerStore.openSecureStoreModal(effectiveTodo.id);
  }
</script>

{#if effectiveTodo}
  {@const keyText = `凭据键：${effectiveTodo.vaultKey || `todo_${effectiveTodo.id}`}`}
  <div
    class="bf-ap-card is-compact"
    data-interaction-kind={request?.kind ?? 'secure_input'}
    data-testid="secure-store-card-{effectiveTodo.id}"
  >
    <div class="bf-ap-head">
      <span class="bf-ap-ico is-accent">
        <UiIcon name="key" size={12} />
      </span>
      <span class="bf-ap-kind">{effectiveTodo.title}</span>
      <span class="bf-ap-inline-code" title={keyText}>{keyText}</span>
      <span class="bf-ap-badge is-accent">Secure Store</span>
    </div>

    <div class="bf-ap-row2">
      <span
        class="bf-ap-sub bf-ap-row2-copy"
        title="密码直入系统保险箱（0x04 敏感帧），不落聊天记录与模型上下文"
      >
        密码直入系统保险箱（0x04 敏感帧），不落聊天记录与模型上下文
      </span>
      <div class="bf-ap-actions">
        <button
          type="button"
          class="bf-ap-btn is-accent"
          data-testid="secure-store-open-{effectiveTodo.id}"
          onclick={handleOpenSecureModal}
        >
          安全录入凭据
        </button>
      </div>
    </div>
  </div>
{/if}
