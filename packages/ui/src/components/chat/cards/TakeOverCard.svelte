<script lang="ts">
  import './chat_approval_cards.css';
  import { t } from '../../../lib/i18n/index.svelte';
  import type {
    InteractionHostContext,
    InteractionReceipt,
    InteractionRequest,
  } from '../../../lib/interaction_registry';
  import { isControlOnlyHost } from '../../../app/host_platform_adapter';
  import { accountStore } from '../../../bindings/account.svelte';
  import { clusterStore } from '../../../bindings/cluster.svelte';
  import { remoteDeskStore } from '../../../bindings/remote_desk.svelte';
  import { routerStore, type WorkbenchTab } from '../../../bindings/router.svelte';
  import type { TodoItem } from '../../../bindings/todos.svelte';
  import { UiIcon } from '../../common';
  import {
    answerTakeoverTodo,
    getActiveTakeoverTodoId,
    resolveTakeoverTargetTab,
    startTakeoverFromTodo,
  } from './takeover_actions';

  interface Props {
    todo?: TodoItem;
    target?: 'browser' | 'computer';
    onOpenBrowser?: () => void;
    onOpenWorkbenchTab?: (tab: WorkbenchTab) => void;
    request?: InteractionRequest;
    context?: InteractionHostContext;
    onReceipt?: (receipt: InteractionReceipt) => Promise<void>;
  }

  let {
    todo,
    target = 'browser',
    onOpenBrowser,
    onOpenWorkbenchTab,
    request,
    context,
    onReceipt,
  }: Props = $props();

  let busy = $state(false);
  let errorMsg = $state<string | null>(null);

  const effectiveTodo = $derived(todo ?? request?.todo);
  const openTabHandler = $derived(onOpenWorkbenchTab ?? context?.onOpenWorkbenchTab);
  const isActive = $derived(
    effectiveTodo ? getActiveTakeoverTodoId() === effectiveTodo.id : false,
  );
  const resolvedTarget = $derived<'browser' | 'computer'>(
    effectiveTodo ? resolveTakeoverTargetTab(effectiveTodo) : target,
  );
  const isBrowser = $derived(resolvedTarget === 'browser');

  function launchComputerAfarRemoteDesk(): void {
    const scopeId = String(effectiveTodo?.scopePattern ?? '').trim();
    const matchedNode =
      clusterStore.nodes.find((n) => n.deviceId === scopeId) ??
      clusterStore.nodes.find((n) => n.online && !n.isLocal && n.botCap !== 'control_only') ??
      clusterStore.nodes.find((n) => n.deviceId === clusterStore.status.primaryDeviceId);
    const targetDeviceId = matchedNode?.deviceId || clusterStore.status.primaryDeviceId || scopeId;
    if (!targetDeviceId) return;
    void remoteDeskStore
      .openAfarRemoteDesk({
        targetDeviceId,
        hostDeviceName: matchedNode?.name || targetDeviceId,
        viewerDeviceId: clusterStore.status.localDeviceId || 'botflow_viewer',
        viewerName: accountStore.accountName || 'BotFlow',
        viewerFormFactor: isControlOnlyHost() ? 'phone' : 'desktop',
        presentation: 'mini_centered',
      })
      .catch(() => undefined);
  }

  async function handleTakeOver(): Promise<void> {
    if (busy) return;
    errorMsg = null;
    if (!isBrowser) {
      launchComputerAfarRemoteDesk();
      if (request && onReceipt) {
        await onReceipt({
          requestId: request.id,
          kind: request.kind,
          action: 'open_workbench',
          targetTab: resolvedTarget,
        });
      }
      return;
    }
    if (request && onReceipt) {
      await onReceipt({
        requestId: request.id,
        kind: request.kind,
        action: 'open_workbench',
        targetTab: resolvedTarget,
      });
      return;
    }
    if (effectiveTodo) {
      startTakeoverFromTodo(effectiveTodo, openTabHandler ?? onOpenBrowser);
    } else if (openTabHandler) {
      openTabHandler(resolvedTarget);
    } else if (onOpenBrowser) {
      onOpenBrowser();
    } else {
      routerStore.openWorkbenchTab(resolvedTarget);
    }
  }

  async function answerTakeover(action: 'deny' | 'hand_back'): Promise<void> {
    if (!effectiveTodo || busy) return;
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
        await answerTakeoverTodo(effectiveTodo.id, action);
      }
    } catch (err) {
      errorMsg =
        err instanceof Error ? err.message : action === 'deny' ? t('跳过失败') : t('交还失败');
    } finally {
      busy = false;
    }
  }
  const subText = $derived(
    effectiveTodo?.detail ||
      (isBrowser
        ? t('请直接操作内置浏览器，完成后点交还。')
        : t('请直接操作我的电脑，完成后点交还。')),
  );
</script>

<div
  class="bf-ap-card is-compact"
  data-surface={isBrowser ? 'browser' : 'desktop'}
  data-interaction-kind={request?.kind ?? 'takeover'}
  data-testid={effectiveTodo ? `takeover-card-${effectiveTodo.id}` : 'takeover-card'}
>
  <div class="bf-ap-head">
    <span class="bf-ap-ico is-accent">
      <UiIcon name={isBrowser ? 'globe' : 'laptop'} size={12} />
    </span>
    <span
      class="bf-ap-kind"
      data-testid={effectiveTodo ? `takeover-title-${effectiveTodo.id}` : 'takeover-title'}
    >
      {isBrowser ? t('内置浏览器') : t('电脑')}
    </span>
    <span class="bf-ap-badge is-accent">{isActive ? t('接管中') : t('需要操作')}</span>
  </div>

  {#if errorMsg}
    <p class="bf-ap-err" role="alert">{errorMsg}</p>
  {/if}

  <div class="bf-ap-row2">
    <p
      class="bf-ap-sub bf-ap-row2-copy"
      data-testid={effectiveTodo ? `takeover-sub-${effectiveTodo.id}` : 'takeover-sub'}
      title={subText}
    >
      {subText}
    </p>
    <div class="bf-ap-actions">
      {#if effectiveTodo}
        <button
          type="button"
          class="bf-ap-btn"
          data-testid="takeover-skip-{effectiveTodo.id}"
          disabled={busy}
          onclick={() => void answerTakeover('deny')}
        >
          {t('跳过')}
        </button>
        <button
          type="button"
          class="bf-ap-btn"
          data-testid="takeover-done-{effectiveTodo.id}"
          disabled={busy}
          onclick={() => void answerTakeover('hand_back')}
        >
          {busy ? t('处理中…') : t('我完成了')}
        </button>
      {/if}
      <button
        type="button"
        class="bf-ap-btn is-primary"
        data-testid={effectiveTodo ? `takeover-open-${effectiveTodo.id}` : 'takeover-open'}
        disabled={busy}
        onclick={() => void handleTakeOver()}
      >
        {isBrowser ? t('接管浏览器') : t('接管电脑')}
      </button>
    </div>
  </div>
</div>
