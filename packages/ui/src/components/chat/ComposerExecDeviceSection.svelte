<script lang="ts">
  import './composer_exec_device.css';
  import type { VendorId } from '@botflow/core/protocol';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { isStaleEpochRpcError } from '../../bindings/actions/chat_rpc_actions';
  import { catalogStore } from '../../bindings/catalog.svelte';
  import {
    clusterStore,
    executeExecDeviceSwitch,
    formatDeviceLabel,
    mapExecSwitchError,
    planExecDeviceSwitch,
    type ClusterNode,
    type ExecDeviceBusyChoice,
    type ExecDeviceSwitchMode,
    type ExecDeviceSwitchPlan,
  } from '../../bindings/cluster.svelte';
  import { presenceStore } from '../../bindings/presence.svelte';
  import { streamStore } from '../../bindings/stream.svelte';
  import type { BotItem } from '../../bindings/workspace.svelte';
  import { OsBrandIcon, UiIcon } from '../common';

  type BusyConfirmPlan = Extract<ExecDeviceSwitchPlan, { kind: 'confirm_busy' }>;

  interface Props {
    open: boolean;
    bot: BotItem | null;
    selectedVendor: VendorId;
    controlOnly: boolean;
    computeNodes: readonly ClusterNode[];
    displayDeviceNodes: readonly ClusterNode[];
    currentExecDeviceId: string;
    currentExecLabel: string;
    canSwitchExecDevice: boolean;
    loadingDevices: boolean;
    defaultExpanded?: boolean;
    isBusy?: boolean;
    onRefreshDevices: (botId?: number) => void;
    onSwitched?: (targetDeviceId: string, state: string) => void;
  }

  let {
    open,
    bot,
    selectedVendor,
    controlOnly,
    computeNodes,
    displayDeviceNodes,
    currentExecDeviceId,
    currentExecLabel,
    canSwitchExecDevice,
    loadingDevices,
    defaultExpanded = false,
    isBusy = false,
    onRefreshDevices,
    onSwitched,
  }: Props = $props();

  let prevOpen = false;
  let openEpochCounter = 0;
  const openEpoch = $derived.by(() => {
    if (!open) {
      prevOpen = false;
      return 0;
    }
    if (!prevOpen) {
      prevOpen = true;
      openEpochCounter += 1;
    }
    return openEpochCounter;
  });

  let manualToggle = $state<{ epoch: number; open: boolean } | null>(null);
  let switchingDevice = $state(false);
  let pendingBusyState = $state<{ epoch: number; plan: BusyConfirmPlan } | null>(null);
  let feedbackState = $state<{
    epoch: number;
    botId: number;
    notice: string | null;
    error: string | null;
  } | null>(null);

  const deviceListOpen = $derived(
    openEpoch > 0
      ? manualToggle?.epoch === openEpoch
        ? manualToggle.open
        : defaultExpanded
      : false,
  );

  const activeBusyPlan = $derived.by(() => {
    if (openEpoch <= 0 || !deviceListOpen || !pendingBusyState) return null;
    if (pendingBusyState.epoch !== openEpoch) return null;
    if (!bot || pendingBusyState.plan.botId !== bot.id) return null;
    if (pendingBusyState.plan.currentDeviceId !== currentExecDeviceId.trim()) return null;
    return pendingBusyState.plan;
  });

  const activeBusyTargetLabel = $derived.by(() => {
    if (!activeBusyPlan) return '';
    const node =
      computeNodes.find((n) => n.deviceId === activeBusyPlan.targetDeviceId) ??
      displayDeviceNodes.find((n) => n.deviceId === activeBusyPlan.targetDeviceId);
    return formatDeviceLabel(activeBusyPlan.targetDeviceId, node);
  });

  const switchDeviceNotice = $derived(
    openEpoch > 0 && feedbackState?.epoch === openEpoch && feedbackState.botId === (bot?.id ?? 0)
      ? feedbackState.notice
      : null,
  );

  const switchDeviceError = $derived(
    openEpoch > 0 && feedbackState?.epoch === openEpoch && feedbackState.botId === (bot?.id ?? 0)
      ? feedbackState.error
      : null,
  );

  const isBotBusyNow = $derived(
    Boolean(
      isBusy ||
        (bot && (presenceStore.isBusy(bot.id) || Boolean(streamStore.activeBotPhase[bot.id]))),
    ),
  );

  function toggleDeviceList(): void {
    if (openEpoch <= 0) return;
    const nextOpen = !deviceListOpen;
    manualToggle = { epoch: openEpoch, open: nextOpen };
    if (!nextOpen) pendingBusyState = null;
  }

  async function runExecSwitch(
    targetBot: BotItem,
    targetDeviceId: string,
    choice: ExecDeviceBusyChoice,
    expectedBindEpoch: number,
    epoch: number,
  ): Promise<void> {
    switchingDevice = true;
    feedbackState = { epoch, botId: targetBot.id, notice: null, error: null };
    let caughtErr: unknown = null;
    try {
      const res = await executeExecDeviceSwitch(
        async (_method, params) => {
          try {
            const out = await clusterStore.switchBotExecDevice({
              botId: Number(params.bot_id),
              botUid: targetBot.botUid,
              vendor: selectedVendor,
              targetDeviceId: String(params.target_device_id ?? ''),
              expectedBindEpoch:
                typeof params.expected_bind_epoch === 'number'
                  ? params.expected_bind_epoch
                  : expectedBindEpoch,
              mode: params.mode as ExecDeviceSwitchMode,
            });
            return {
              ok: out.ok,
              bot_id: targetBot.id,
              exec_device_id: out.execDeviceId,
              bind_epoch: out.bindEpoch,
              state: out.state,
            };
          } catch (err) {
            caughtErr = err;
            throw err;
          }
        },
        targetBot.id,
        targetDeviceId,
        choice,
        expectedBindEpoch,
      );
      pendingBusyState = null;
      if (res.cancelled) {
        return;
      }
      if (!res.ok) {
        const msg = caughtErr
          ? mapExecSwitchError(caughtErr, selectedVendor)
          : (res.errorMessage || (isEn() ? 'Failed to switch working device' : '切换工作设备失败'));
        feedbackState = { epoch, botId: targetBot.id, notice: null, error: msg };
        if (res.shouldRefreshBinding || (caughtErr && isStaleEpochRpcError(caughtErr))) {
          void clusterStore.refreshCluster(targetBot.id).catch(() => undefined);
        }
        return;
      }
      if (res.state === 'pending') {
        const targetNode = computeNodes.find((n) => n.deviceId === targetDeviceId);
        feedbackState = {
          epoch,
          botId: targetBot.id,
          notice: t('待当前轮次结束后切换至 {device}', {
            device: formatDeviceLabel(targetDeviceId, targetNode),
          }),
          error: null,
        };
      }
      void catalogStore.refreshCatalog(false, targetDeviceId).catch(() => undefined);
      onSwitched?.(targetDeviceId, res.state);
    } finally {
      switchingDevice = false;
    }
  }

  async function handleSelectExecDevice(targetDeviceId: string): Promise<void> {
    if (!bot || openEpoch <= 0 || switchingDevice) return;
    const plan = planExecDeviceSwitch({
      botId: bot.id,
      targetDeviceId,
      currentDeviceId: currentExecDeviceId,
      expectedBindEpoch: bot.bindEpoch ?? 0,
      isBotBusy: isBotBusyNow,
    });
    if (plan.kind === 'noop') {
      pendingBusyState = null;
      return;
    }
    if (plan.kind === 'confirm_busy') {
      feedbackState = { epoch: openEpoch, botId: bot.id, notice: null, error: null };
      pendingBusyState = { epoch: openEpoch, plan };
      return;
    }
    pendingBusyState = null;
    await runExecSwitch(bot, plan.targetDeviceId, plan.mode, plan.expectedBindEpoch, openEpoch);
  }

  async function handleBusyChoice(choice: ExecDeviceBusyChoice): Promise<void> {
    if (!bot || openEpoch <= 0 || !activeBusyPlan || switchingDevice) return;
    await runExecSwitch(
      bot,
      activeBusyPlan.targetDeviceId,
      choice,
      activeBusyPlan.expectedBindEpoch,
      openEpoch,
    );
  }
</script>

<div class="bf-cmp-dev-acc" class:is-open={deviceListOpen} data-testid="composer-exec-device-section">
  <button
    type="button"
    class="bf-cmp-dev-acc-head"
    aria-expanded={deviceListOpen}
    data-testid="composer-exec-device-toggle"
    onclick={toggleDeviceList}
  >
    <span class="bf-cmp-dev-acc-left">
      <UiIcon name={deviceListOpen ? 'chevron-down' : 'chevron-right'} size={13} />
      <span class="bf-cmp-dev-acc-title">{t('工作设备')}</span>
    </span>
    <span class="bf-cmp-dev-acc-cur" title={currentExecLabel}>
      {switchingDevice ? t('切换中…') : currentExecLabel}
    </span>
  </button>
  {#if deviceListOpen}
    <div
      class="bf-cmp-dev-list"
      role="radiogroup"
      aria-label={t('切换工作设备')}
      data-testid="composer-exec-device-list"
    >
      {#each displayDeviceNodes as node (node.deviceId)}
        {@const label = formatDeviceLabel(node.deviceId, node)}
        {@const active = node.deviceId === currentExecDeviceId}
        {@const offline = !node.online}
        {@const vendorUnready = node.online && !clusterStore.isNodeVendorReady(node, selectedVendor)}
        <button
          type="button"
          role="radio"
          class="bf-cmp-dev-item"
          class:is-active={active}
          aria-checked={active}
          disabled={!canSwitchExecDevice || offline || switchingDevice}
          data-testid="composer-exec-device-item-{node.deviceId}"
          onclick={() => void handleSelectExecDevice(node.deviceId)}
        >
          <span class="bf-cmp-dev-name" title={label}><OsBrandIcon {node} size={13} /><span>{label}</span></span>
          <span class="bf-cmp-dev-meta">
            {#if offline}
              <span class="bf-cmp-dev-tag">{t('离线')}</span>
            {:else if vendorUnready}
              <span class="bf-cmp-dev-tag">{isEn() ? 'Engine not ready' : '未配置该引擎'}</span>
            {:else if node.isLocal}
              <span class="bf-cmp-dev-tag">{controlOnly ? t('当前连接') : t('本机')}</span>
            {/if}
            {#if active}
              <UiIcon name="check" size={13} />
            {/if}
          </span>
        </button>
      {/each}
    </div>
    {#if activeBusyPlan}
      <div
        class="bf-exec-busy-bar"
        role="region"
        aria-label={isEn() ? 'Confirm switching running device' : '运行中切换设备确认'}
        data-testid="exec-switch-busy-confirm"
      >
        <p class="bf-exec-busy-msg">
          {isEn()
            ? `Bot is busy. Choose how to switch to ${activeBusyTargetLabel}:`
            : `Bot 正在执行中，请选择切换至「${activeBusyTargetLabel}」的方式：`}
        </p>
        <div class="bf-exec-busy-actions">
          <button
            type="button"
            class="bf-exec-busy-btn is-primary"
            disabled={switchingDevice}
            data-testid="exec-switch-choice-wait-idle"
            onclick={() => void handleBusyChoice('wait_idle')}
          >
            {isEn() ? 'Wait Idle' : '空闲后切换'}
          </button>
          <button
            type="button"
            class="bf-exec-busy-btn is-danger"
            disabled={switchingDevice}
            data-testid="exec-switch-choice-stop-now"
            onclick={() => void handleBusyChoice('stop_now')}
          >
            {isEn() ? 'Stop Now' : '立即中止并切换'}
          </button>
          <button
            type="button"
            class="bf-exec-busy-btn"
            disabled={switchingDevice}
            data-testid="exec-switch-choice-reject"
            onclick={() => void handleBusyChoice('reject')}
          >
            {isEn() ? 'Reject If Busy' : '繁忙时拒绝'}
          </button>
          <button
            type="button"
            class="bf-exec-busy-btn"
            disabled={switchingDevice}
            data-testid="exec-switch-choice-cancel"
            onclick={() => void handleBusyChoice('cancel')}
          >
            {t('取消')}
          </button>
        </div>
      </div>
    {/if}
    {#if computeNodes.length === 0}
      <div class="bf-cmp-dev-item" data-testid="composer-exec-device-refresh-row">
        <span class="bf-cmp-dev-name">
          {loadingDevices ? t('正在同步设备列表…') : t('暂无可切换工作设备')}
        </span>
        <button
          type="button"
          class="bf-cmp-dev-tag"
          data-testid="composer-exec-device-refresh-btn"
          disabled={loadingDevices}
          onclick={() => onRefreshDevices(bot?.id)}
        >
          {t('刷新')}
        </button>
      </div>
    {/if}
  {/if}
  {#if switchDeviceNotice}
    <div class="bf-cmp-dev-note" role="status" data-testid="composer-exec-device-notice">{switchDeviceNotice}</div>
  {/if}
  {#if switchDeviceError}
    <div class="bf-cmp-dev-err" role="alert" data-testid="composer-exec-device-error">{switchDeviceError}</div>
  {/if}
</div>

<style>
  .bf-cmp-dev-name { display: inline-flex; align-items: center; gap: 5px; }
  .bf-cmp-dev-name > span { overflow: hidden; text-overflow: ellipsis; white-space: nowrap; min-width: 0; }
</style>
