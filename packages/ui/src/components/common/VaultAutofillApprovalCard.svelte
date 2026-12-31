<script lang="ts">
  import './vault_autofill_approval_card.css';
  import type {
    VaultGrantCardPayload,
    VaultGrantDecisionAction,
  } from '../../bindings/actions/vault_rpc_actions';
  import { deriveVaultGrantCardVm } from '@botflow/core/viewmodels';
  import { isEn } from '../../lib/i18n/index.svelte';
  import { getHostClockOffsetMs } from '../../lib/server_clock';
  import { hostBridge } from '../../app/host_platform_adapter';
  import { secondClock } from '../../bindings/second_clock.svelte';
  import { todosStore } from '../../bindings/todos.svelte';
  import UiIcon from './UiIcon.svelte';

  interface Props {
    card: VaultGrantCardPayload;
    onAnswer?: (
      todoId: string,
      action: VaultGrantDecisionAction,
    ) => Promise<{ settledByOtherDevice?: boolean } | void>;
    onDismissed?: (todoId: string, reason: 'answered' | 'other_device' | 'expired') => void;
  }

  let { card, onAnswer, onDismissed }: Props = $props();

  let submittingAction = $state<VaultGrantDecisionAction | null>(null);
  let statusNotice = $state<string | null>(null);

  $effect(() => {
    return secondClock.subscribe();
  });

  const serverNowMs = $derived(secondClock.nowMs + getHostClockOffsetMs());
  const vm = $derived(deriveVaultGrantCardVm(card, serverNowMs, submittingAction !== null));
  const extCard = $derived(
    card as VaultGrantCardPayload & { pre_request?: boolean; reason?: string },
  );
  const actionList = $derived(card.actions as readonly string[]);
  const hasAllow30m = $derived(actionList.includes('allow_30m'));
  const hasAllowOnce = $derived(actionList.includes('allow_once'));
  const hasLegacyAllowBot = $derived(actionList.includes('allow_bot'));

  async function handleAction(action: VaultGrantDecisionAction): Promise<void> {
    if (!vm.canSubmit) return;
    submittingAction = action;
    statusNotice = null;
    try {
      const haptic = action === 'deny' ? 'warning' : 'success';
      void hostBridge.triggerHaptic?.(haptic).catch(() => undefined);
      const res = onAnswer
        ? await onAnswer(card.todo_id, action)
        : await todosStore.answerVaultGrant(card.todo_id, action);
      if (res && res.settledByOtherDevice) {
        statusNotice = isEn() ? 'Already handled on another device' : '已在其他设备处理';
        onDismissed?.(card.todo_id, 'other_device');
      } else {
        onDismissed?.(card.todo_id, 'answered');
      }
    } catch (err) {
      statusNotice = err instanceof Error ? err.message : isEn() ? 'Submission failed' : '提交失败';
    } finally {
      submittingAction = null;
    }
  }
</script>

<section
  class="bf-vgc"
  class:is-expired={vm.expired}
  data-testid="vault-grant-card-{card.todo_id}"
  aria-label={isEn() ? vm.titleEn : vm.titleZh}
>
  <header class="bf-vgc-head">
    <span class="bf-vgc-title">
      <UiIcon name="shield" size={14} />
      <span>{isEn() ? vm.titleEn : vm.titleZh}</span>
      {#if extCard.pre_request}
        <span class="bf-vgc-tag" data-testid="vault-grant-prerequest-badge">
          {isEn() ? 'Pre-request' : '提前申请'}
        </span>
      {/if}
    </span>
    <span class="bf-vgc-timer" data-testid="vault-grant-timer">
      {#if vm.expired}
        {isEn() ? 'Expired' : '已超时取消'}
      {:else}
        {vm.remainingSec}s
      {/if}
    </span>
  </header>

  <dl class="bf-vgc-meta">
    <dt>{isEn() ? 'Bot' : '请求 Bot'}</dt>
    <dd>{card.bot_name}</dd>
    <dt>{isEn() ? 'Credential' : '凭据引用'}</dt>
    <dd class="bf-vgc-mono">{card.ref_id}</dd>
    {#if card.scope}
      <dt>{isEn() ? 'Scope' : '作用域'}</dt>
      <dd class="bf-vgc-mono">{card.scope}</dd>
    {/if}
    {#if card.target_origin_or_cmd}
      <dt>{isEn() ? 'Target' : '目标命令 / 来源'}</dt>
      <dd class="bf-vgc-mono">{card.target_origin_or_cmd}</dd>
    {/if}
    {#if card.owner_device_id || card.target_device_id}
      <dt>{isEn() ? 'Host Route' : '宿主路由'}</dt>
      <dd class="bf-vgc-mono">
        {card.owner_device_id || '-'} -> {card.target_device_id || '-'}
      </dd>
    {/if}
    {#if extCard.reason}
      <dt>{isEn() ? 'Reason' : '申请原因'}</dt>
      <dd data-testid="vault-grant-reason">{extCard.reason}</dd>
    {/if}
  </dl>

  {#if vm.isCrossDevice}
    <div class="bf-vgc-cross" data-testid="vault-grant-cross-device">
      <UiIcon name="lock" size={12} />
      <span>{isEn() ? vm.crossDeviceNoteEn : vm.crossDeviceNoteZh}</span>
    </div>
  {/if}

  <p class="bf-vgc-notice" data-testid="vault-grant-lease-note">
    {isEn()
      ? 'Role-agnostic: approved access stays valid for 30 minutes (1800s) without re-prompting.'
      : '不区分角色：批准后 30 分钟（1800 秒）内免重复申请，超时需重新申请。'}
  </p>

  <div class="bf-vgc-actions">
    {#if hasAllow30m}
      <button
        type="button"
        class="bf-vgc-btn is-primary"
        disabled={!vm.canSubmit}
        data-testid="vault-grant-allow-30m"
        onclick={() => void handleAction('allow_30m' as VaultGrantDecisionAction)}
      >
        {isEn() ? 'Allow 30 min' : '允许 30 分钟'}
      </button>
      {#if hasAllowOnce}
        <button
          type="button"
          class="bf-vgc-btn"
          disabled={!vm.canSubmit}
          data-testid="vault-grant-allow-once"
          onclick={() => void handleAction('allow_once')}
        >
          {isEn() ? 'Allow once' : '仅本次'}
        </button>
      {/if}
    {:else if hasAllowOnce || hasLegacyAllowBot}
      <button
        type="button"
        class="bf-vgc-btn is-primary"
        disabled={!vm.canSubmit}
        data-testid="vault-grant-allow-once"
        onclick={() =>
          void handleAction(
            (hasAllowOnce ? 'allow_once' : 'allow_bot') as VaultGrantDecisionAction,
          )}
      >
        {isEn() ? 'Allow 30 min' : '允许 30 分钟'}
      </button>
    {/if}
    {#if actionList.includes('deny')}
      <button
        type="button"
        class="bf-vgc-btn is-danger"
        disabled={!vm.canSubmit}
        data-testid="vault-grant-deny"
        onclick={() => void handleAction('deny')}
      >
        {isEn() ? 'Deny' : '拒绝'}
      </button>
    {/if}
  </div>

  {#if statusNotice}
    <p class="bf-vgc-notice" role="status" data-testid="vault-grant-notice">{statusNotice}</p>
  {/if}
</section>
