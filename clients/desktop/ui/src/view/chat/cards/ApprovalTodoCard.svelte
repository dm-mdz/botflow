<script lang="ts">
  import './chat-approval-cards.css';
  import { t } from '../../../lib/i18n/index.svelte';
  import type {
    InteractionHostContext,
    InteractionReceipt,
    InteractionRequest,
  } from '../../../lib/interaction-registry';
  import { chatStore } from '../../../stores/chat.svelte';
  import { todosStore, type TodoItem } from '../../../stores/todos.svelte';
  import { workspaceStore } from '../../../stores/workspace.svelte';
  import UiIcon from '../../common/UiIcon.svelte';
  import type { IconName } from '../../common/icon-paths';

  interface Props {
    todo?: TodoItem;
    request?: InteractionRequest;
    context?: InteractionHostContext;
    onReceipt?: (receipt: InteractionReceipt) => Promise<void>;
  }

  let { todo, request, onReceipt }: Props = $props();
  let busy = $state(false);
  let errorMsg = $state<string | null>(null);

  const effectiveTodo = $derived(todo ?? request?.todo);
  const effectiveKind = $derived(request?.kind ?? 'acp_perm');
  const isHighRisk = $derived(
    Boolean(
      effectiveTodo?.dangerous ||
        effectiveTodo?.allowAlwaysDisabled ||
        effectiveTodo?.payloadJson?.allow_always_disabled === true ||
        effectiveTodo?.payloadJson?.danger_level === 'high' ||
        effectiveTodo?.scopePattern?.startsWith('admin_op:'),
    ),
  );

  const kindMeta = $derived.by(
    (): { icon: IconName; label: string; badge: string; tone: 'warn' | 'danger' } => {
      if (effectiveKind === 'mcp_tool' && isHighRisk) {
        return {
          icon: 'shield-alert',
          label: t('高危管理审批'),
          badge: t('需人工确认'),
          tone: 'danger',
        };
      }
      if (effectiveKind === 'mcp_tool') {
        return { icon: 'plug', label: t('MCP 工具审批'), badge: t('工具调用'), tone: 'warn' };
      }
      if (effectiveKind === 'elicitation') {
        return { icon: 'help', label: t('需要你确认'), badge: t('补充确认'), tone: 'warn' };
      }
      if (isHighRisk) {
        return {
          icon: 'shield-alert',
          label: t('高危操作审批'),
          badge: t('需人工确认'),
          tone: 'danger',
        };
      }
      return { icon: 'shield', label: t('执行审批'), badge: t('需要你批准'), tone: 'warn' };
    },
  );

  const sourceBotName = $derived.by(() => {
    const item = effectiveTodo;
    if (!item) return null;
    if (item.botName?.trim()) return item.botName.trim();
    if (item.botId && item.botId > 0) {
      return workspaceStore.getBot(item.botId)?.name ?? null;
    }
    if (item.convId && item.convId > 0) {
      const conv = chatStore.getConversation(item.convId);
      if (conv && conv.memberBotIds.length === 1 && conv.memberBotIds[0]) {
        return workspaceStore.getBot(conv.memberBotIds[0])?.name ?? null;
      }
    }
    return null;
  });

  function formatSafeError(err: unknown): string {
    const raw = err instanceof Error ? err.message : '';
    if (!raw || /\b(?:DM|BF)_[A-Z0-9_]+\b/.test(raw)) return t('提交审批失败');
    return raw;
  }

  async function answer(action: 'allow_once' | 'allow_always' | 'deny'): Promise<void> {
    if (!effectiveTodo || busy) return;
    if (isHighRisk && action === 'allow_always') return;
    busy = true;
    errorMsg = null;
    try {
      if (request && onReceipt) {
        await onReceipt({
          requestId: request.id,
          kind: request.kind,
          action,
        });
      } else {
        await todosStore.answer(effectiveTodo.id, action);
      }
    } catch (err) {
      errorMsg = formatSafeError(err);
    } finally {
      busy = false;
    }
  }
</script>

{#if effectiveTodo}
  {@const summaryText = effectiveTodo.commandText || effectiveTodo.title}
  {@const subDetail =
    effectiveTodo.detail && effectiveTodo.detail !== summaryText ? effectiveTodo.detail : ''}
  <div
    class="bf-ap-card is-compact"
    class:is-high-risk={isHighRisk}
    data-interaction-kind={effectiveKind}
    data-high-risk={isHighRisk ? 'true' : 'false'}
    data-testid="approval-card-{effectiveTodo.id}"
  >
    <div class="bf-ap-head">
      <span
        class="bf-ap-ico"
        class:is-warn={kindMeta.tone === 'warn'}
        class:is-danger={kindMeta.tone === 'danger'}
      >
        <UiIcon name={kindMeta.icon} size={12} />
      </span>
      <span class="bf-ap-kind">{kindMeta.label}</span>
      {#if sourceBotName}
        <span
          class="bf-ap-bot"
          data-testid="approval-source-bot-{effectiveTodo.id}"
          title={sourceBotName}
        >
          <UiIcon name="bot" size={11} />
          <span>{sourceBotName}</span>
        </span>
      {/if}
      <span class="bf-ap-inline-code" title={summaryText}>{summaryText}</span>
      <span
        class="bf-ap-badge"
        class:is-warn={kindMeta.tone === 'warn'}
        class:is-danger={kindMeta.tone === 'danger'}
      >
        {kindMeta.badge}
      </span>
    </div>

    {#if errorMsg}
      <p class="bf-ap-err" role="alert">{errorMsg}</p>
    {/if}

    <div class="bf-ap-row2">
      <span class="bf-ap-sub bf-ap-row2-copy" title={subDetail || summaryText}>
        {subDetail}
      </span>
      <div class="bf-ap-actions">
        <button
          type="button"
          class="bf-ap-btn is-danger"
          disabled={busy}
          data-testid="approval-deny-{effectiveTodo.id}"
          onclick={() => void answer('deny')}
        >
          {t('拒绝')}
        </button>
        {#if !isHighRisk}
          <button
            type="button"
            class="bf-ap-btn"
            disabled={busy}
            data-testid="approval-always-{effectiveTodo.id}"
            onclick={() => void answer('allow_always')}
          >
            {t('总是允许')}
          </button>
        {/if}
        <button
          type="button"
          class="bf-ap-btn is-primary"
          disabled={busy}
          data-testid="approval-allow-{effectiveTodo.id}"
          onclick={() => void answer('allow_once')}
        >
          {isHighRisk ? t('仅此一次允许') : t('允许本次')}
        </button>
      </div>
    </div>
  </div>
{/if}

<style>
  .bf-ap-card.is-high-risk {
    border-color: color-mix(in srgb, var(--color-danger) 42%, var(--color-border-subtle));
  }
  .bf-ap-ico.is-danger,
  .bf-ap-badge.is-danger {
    background: var(--color-danger-subtle);
    color: var(--color-danger);
    border-color: transparent;
  }
</style>
