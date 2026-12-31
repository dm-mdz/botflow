<script lang="ts">
  import './chat_app_stream_card.css';
  import { t } from '../../../lib/i18n/index.svelte';
  import { routerStore, type WorkbenchTab } from '../../../bindings/router.svelte';
  import { UiIcon } from '../../common';
  import type { ResolvedAppStreamCard } from '../chat_app_stream_model';
  import {
    answerTakeoverTodo,
    getActiveTakeoverTodoId,
    startTakeoverFromStreamCard,
  } from './takeover_actions';

  interface Props {
    card?: ResolvedAppStreamCard;
    streamKind?: 'browser' | 'desktop';
    title?: string;
    detail?: string;
    onOpenWorkbenchTab?: (tab: WorkbenchTab) => void;
  }

  let { card, streamKind = 'browser', title, detail, onOpenWorkbenchTab }: Props = $props();
  let failedImgKey = $state<string | null>(null);
  let busy = $state(false);
  let resolution = $state<{
    todoKey: string;
    state: 'skipped' | 'done' | null;
    error: string | null;
  } | null>(null);

  const effectiveCard = $derived<ResolvedAppStreamCard>(
    card ?? {
      kind: streamKind,
      icon: streamKind === 'browser' ? 'globe' : 'laptop',
      title: title || (streamKind === 'browser' ? t('内置浏览器') : t('电脑')),
      headline: t('运行中'),
      subtitle:
        detail ||
        (streamKind === 'browser'
          ? t('点击下方按钮查看浏览器画面。')
          : t('点击下方按钮查看电脑画面。')),
      status: 'completed',
      frameUrl: null,
      targetTab: streamKind === 'browser' ? 'browser' : 'computer',
      actionLabel: streamKind === 'browser' ? t('查看浏览器') : t('查看电脑'),
      todoId: null,
    },
  );

  const frameKey = $derived(effectiveCard.frameUrl ?? '');
  const todoKey = $derived(String(effectiveCard.todoId ?? ''));
  const imgFailed = $derived(failedImgKey !== null && failedImgKey === frameKey);
  const resolvedState = $derived(resolution?.todoKey === todoKey ? resolution.state : null);
  const errorMsg = $derived(resolution?.todoKey === todoKey ? resolution.error : null);

  const showImage = $derived(Boolean(effectiveCard.frameUrl) && !imgFailed);
  const showTakeoverActions = $derived(
    effectiveCard.status === 'needs_takeover' &&
      Boolean(effectiveCard.todoId) &&
      resolvedState === null,
  );
  const isTakeoverActive = $derived(
    showTakeoverActions &&
      effectiveCard.todoId !== null &&
      getActiveTakeoverTodoId() === effectiveCard.todoId,
  );
  const displayHeadline = $derived(
    resolvedState === 'done'
      ? t('已完成')
      : resolvedState === 'skipped'
        ? t('已跳过')
        : isTakeoverActive
          ? t('接管中')
          : t(effectiveCard.headline),
  );
  const displaySubtitle = $derived(
    resolvedState === 'done'
      ? effectiveCard.kind === 'browser'
        ? t('已交还内置浏览器控制权，点击下方按钮可继续查看画面。')
        : t('已交还电脑控制权，点击下方按钮可继续查看画面。')
      : resolvedState === 'skipped'
        ? t('已跳过本次接管请求。')
        : t(effectiveCard.subtitle),
  );

  function handlePrimaryAction(): void {
    const openTab = onOpenWorkbenchTab ?? ((tab: WorkbenchTab) => routerStore.openWorkbenchTab(tab));
    if (showTakeoverActions && effectiveCard.todoId) {
      startTakeoverFromStreamCard(effectiveCard, openTab);
      return;
    }
    openTab(effectiveCard.targetTab);
  }

  async function answerTakeover(action: 'deny' | 'hand_back'): Promise<void> {
    if (!effectiveCard.todoId || busy) return;
    const key = todoKey;
    busy = true;
    resolution = { todoKey: key, state: null, error: null };
    try {
      await answerTakeoverTodo(effectiveCard.todoId, action);
      resolution = { todoKey: key, state: action === 'deny' ? 'skipped' : 'done', error: null };
    } catch (err) {
      resolution = {
        todoKey: key,
        state: null,
        error: err instanceof Error ? err.message : t('操作提交失败'),
      };
    } finally {
      busy = false;
    }
  }
</script>

<div
  class="bf-stream-card"
  data-testid="chat-app-stream-card"
  data-kind={effectiveCard.kind}
  data-status={effectiveCard.status}
>
  <div class="bf-stream-head">
    <span class="bf-stream-ico">
      <UiIcon name={effectiveCard.icon} size={14} />
    </span>
    <span class="bf-stream-title" data-testid="chat-app-stream-title">{t(effectiveCard.title)}</span>
  </div>

  <div class="bf-stream-copy">
    <h4 class="bf-stream-headline" data-testid="chat-app-stream-headline">{displayHeadline}</h4>
    <p class="bf-stream-sub" data-testid="chat-app-stream-subtitle">{displaySubtitle}</p>
  </div>

  <div class="bf-stream-stage" data-testid="chat-app-stream-stage">
    {#if showImage && effectiveCard.frameUrl}
      <img
        class="bf-stream-img"
        src={effectiveCard.frameUrl}
        alt={t(effectiveCard.title)}
        data-testid="chat-app-stream-img"
        onerror={() => (failedImgKey = frameKey)}
      />
    {:else}
      <div class="bf-stream-placeholder" data-testid="chat-app-stream-placeholder">
        <UiIcon name="monitor" size={24} />
      </div>
    {/if}
  </div>

  {#if errorMsg}
    <p class="bf-stream-err" role="alert">{errorMsg}</p>
  {/if}

  <div class="bf-stream-actions">
    {#if showTakeoverActions}
      <button
        type="button"
        class="bf-stream-btn"
        data-testid="chat-app-stream-skip"
        disabled={busy}
        onclick={() => void answerTakeover('deny')}
      >
        {t('跳过')}
      </button>
      <button
        type="button"
        class="bf-stream-btn"
        data-testid="chat-app-stream-done"
        disabled={busy}
        onclick={() => void answerTakeover('hand_back')}
      >
        {t('我完成了')}
      </button>
    {/if}
    <button
      type="button"
      class="bf-stream-cta"
      data-testid="chat-app-stream-cta"
      disabled={busy}
      onclick={handlePrimaryAction}
    >
      {showTakeoverActions
        ? effectiveCard.kind === 'browser'
          ? t('接管浏览器')
          : t('接管')
        : effectiveCard.kind === 'browser'
          ? t('查看浏览器')
          : t('查看电脑')}
    </button>
  </div>
</div>
