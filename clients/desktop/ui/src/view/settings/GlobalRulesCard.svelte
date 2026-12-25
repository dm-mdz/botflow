<script lang="ts">
  import './global-rules-card.css';
  import { onDestroy } from 'svelte';
  import { copyTextToClipboard } from '../../lib/clipboard';
  import { t } from '../../lib/i18n/index.svelte';
  import { formatRpcError } from '../../rpc/error-format';
  import { isControlOnlyHost } from '../../rpc/host_bridge';
  import { clusterStore } from '../../stores/cluster.svelte';
  import { connStore } from '../../stores/conn.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import {
    DEFAULT_GLOBAL_RULES_MAX_BYTES,
    fetchGlobalRules,
    measureUtf8Bytes,
    resolveGlobalRulesEditState,
    saveGlobalRules,
    validateGlobalRulesDraft,
    type GlobalRulesMountItem,
    type GlobalRulesMountStatus,
  } from './global-rules-helpers';

  let savedContent = $state('');
  let draft = $state('');
  let rev = $state(0);
  let maxBytes = $state(DEFAULT_GLOBAL_RULES_MAX_BYTES);
  let mounts = $state<GlobalRulesMountItem[]>([]);
  let loading = $state(false);
  let saving = $state(false);
  let feedback = $state('');
  let feedbackIsError = $state(false);
  let conflictActive = $state(false);
  let conflictRev = $state<number | null>(null);
  let runtimeFollowerLatched = $state(false);
  let runtimeFollowerPrimaryId = $state('');

  let didInitialLoad = false;
  let loadSeq = 0;
  let copyTimer: ReturnType<typeof setTimeout> | null = null;

  const controlOnly = $derived(isControlOnlyHost());
  const effectivePrimaryLabel = $derived.by(() => {
    if (runtimeFollowerPrimaryId) {
      const hit = clusterStore.nodes.find((n) => n.deviceId === runtimeFollowerPrimaryId);
      if (hit?.name) return hit.name;
      return runtimeFollowerPrimaryId;
    }
    const statusName = (clusterStore.status.primaryDeviceName ?? '').trim();
    const statusId = (clusterStore.status.primaryDeviceId ?? '').trim();
    if (statusName && statusName !== '本机') return statusName;
    if (statusId) {
      const hit = clusterStore.nodes.find((n) => n.deviceId === statusId);
      if (hit?.name) return hit.name;
      return statusId;
    }
    return statusName || t('主电脑');
  });

  const baseEditState = $derived(
    resolveGlobalRulesEditState({
      controlOnly,
      clusterRole: clusterStore.status.role,
      primaryDeviceName: effectivePrimaryLabel,
    }),
  );

  const editReason = $derived<'editable' | 'control_only' | 'follower'>(
    baseEditState.reason === 'editable' && runtimeFollowerLatched
      ? 'follower'
      : baseEditState.reason,
  );
  const canEdit = $derived(editReason === 'editable');
  const draftBytes = $derived(measureUtf8Bytes(draft));
  const isDirty = $derived(draft !== savedContent);
  const localValidationErr = $derived(validateGlobalRulesDraft(draft, maxBytes));

  function mountStatusLabel(status: GlobalRulesMountStatus): string {
    if (status === 'mounted') return t('已挂载');
    if (status === 'skipped_missing_dir') return t('未安装跳过');
    if (status === 'error') return t('挂载异常');
    return t('待同步');
  }

  function validationMessage(code: ReturnType<typeof validateGlobalRulesDraft>): string {
    if (code === 'overflow') return t('超出 64 KiB 上限，请精简后再保存');
    if (code === 'control_char') return t('内容包含非法控制字符，请清理后再保存');
    if (code === 'marker_collision') return t('内容不得嵌套 <!-- botflow:agents:begin/end --> 标记');
    return '';
  }

  function setStatusFeedback(msg: string, isError: boolean): void {
    if (copyTimer !== null) {
      clearTimeout(copyTimer);
      copyTimer = null;
    }
    feedback = msg;
    feedbackIsError = isError;
  }

  async function loadRules(): Promise<void> {
    const seq = ++loadSeq;
    loading = true;
    try {
      const snap = await fetchGlobalRules();
      if (seq !== loadSeq) return;
      savedContent = snap.content;
      draft = snap.content;
      rev = snap.rev;
      maxBytes = snap.maxBytes;
      mounts = snap.mounts;
      conflictActive = false;
      conflictRev = null;
      if (feedbackIsError) {
        feedback = '';
        feedbackIsError = false;
      }
    } catch (err) {
      if (seq !== loadSeq) return;
      setStatusFeedback(formatRpcError(err), true);
    } finally {
      if (seq === loadSeq) loading = false;
    }
  }

  async function handleSave(): Promise<void> {
    if (!canEdit || saving || !isDirty || localValidationErr !== null) return;
    saving = true;
    try {
      const res = await saveGlobalRules(draft, rev);
      if (res.ok) {
        savedContent = draft;
        rev = res.rev;
        mounts = res.mounts;
        conflictActive = false;
        conflictRev = null;
        runtimeFollowerLatched = false;
        runtimeFollowerPrimaryId = '';
        setStatusFeedback(t('全局规则已保存（rev #{rev}）并开始同步挂载。', { rev: res.rev }), false);
        return;
      }
      if (res.kind === 'conflict') {
        conflictActive = true;
        conflictRev = res.serverRev;
        setStatusFeedback('', false);
        return;
      }
      if (res.kind === 'not_primary') {
        runtimeFollowerLatched = true;
        runtimeFollowerPrimaryId = res.primaryDeviceId;
        setStatusFeedback('', false);
        return;
      }
      if (res.kind === 'secret_or_perm') {
        setStatusFeedback(
          t('内容包含敏感凭证或权限受限，已被安全拦截（请移除密钥/Token 或改用占位符后重试）。'),
          true,
        );
        return;
      }
      if (res.kind === 'overflow') {
        setStatusFeedback(t('超出 64 KiB 上限，请精简后再保存'), true);
        return;
      }
      if (res.kind === 'invalid') {
        setStatusFeedback(
          res.markerCollision
            ? t('内容不得嵌套 <!-- botflow:agents:begin/end --> 标记')
            : t('内容包含非法控制字符，请清理后再保存'),
          true,
        );
        return;
      }
      setStatusFeedback(res.message, true);
    } finally {
      saving = false;
    }
  }

  async function handleCopyDraft(): Promise<void> {
    const ok = await copyTextToClipboard(draft);
    if (copyTimer !== null) {
      clearTimeout(copyTimer);
      copyTimer = null;
    }
    if (ok) {
      feedback = t('已复制草稿');
      feedbackIsError = false;
      copyTimer = setTimeout(() => {
        if (feedback === t('已复制草稿')) feedback = '';
        copyTimer = null;
      }, 2000);
    } else {
      feedback = t('请手动全选复制');
      feedbackIsError = true;
    }
  }

  $effect(() => {
    if (connStore.status === 'connected' && !didInitialLoad) {
      didInitialLoad = true;
      void loadRules();
    }
  });

  onDestroy(() => {
    if (copyTimer !== null) {
      clearTimeout(copyTimer);
      copyTimer = null;
    }
  });
</script>

<section class="bf-st-card bf-gr-card" data-testid="global-rules-card">
  <header class="bf-gr-head">
    <div class="bf-gr-title-wrap">
      <h4 class="bf-st-card-h">{t('全局规则 (AGENTS.md)')}</h4>
      <span class="bf-gr-rev" data-testid="global-rules-rev">rev #{rev}</span>
    </div>
    <button
      type="button"
      class="bf-gr-icon-btn"
      aria-label={t('刷新全局规则')}
      data-testid="global-rules-refresh-btn"
      disabled={loading || saving}
      onclick={() => void loadRules()}
    >
      <UiIcon name="refresh" size={14} />
    </button>
  </header>

  <p class="bf-st-sub bf-gr-notice" data-testid="global-rules-nondestructive-notice">
    {t('仅同步 BotFlow 托管区块，自动保留本机个人习惯与 dao 规则块（<!-- dao:begin/end -->）。')}
  </p>

  {#if mounts.length > 0}
    <div class="bf-gr-mounts" data-testid="global-rules-mounts">
      {#each mounts as m (m.vendor)}
        <span
          class="bf-gr-pill"
          data-testid="global-rules-mount-{m.vendor}"
          data-status={m.status}
        >
          <span class="bf-gr-pill-vendor">{m.vendor}</span>
          <span class="bf-gr-pill-state">{mountStatusLabel(m.status)}</span>
        </span>
      {/each}
    </div>
  {/if}

  {#if !canEdit}
    <div class="bf-gr-banner bf-gr-banner-info" role="note" data-testid="global-rules-readonly-banner">
      {editReason === 'control_only'
        ? t('当前为控制端只读模式，请在主电脑桌面端修改全局 AGENTS.md。')
        : t('当前为从机节点，请在主电脑「{primary}」修改全局规则，保存后将自动同步至本机。', {
            primary: effectivePrimaryLabel,
          })}
    </div>
  {/if}

  {#if conflictActive}
    <div class="bf-gr-banner bf-gr-banner-warn" role="alert" data-testid="global-rules-conflict-banner">
      <p class="bf-gr-banner-msg">
        {conflictRev !== null
          ? t('检测到远端规则已更新（最新版本 rev #{rev}），请先重新加载后再合并保存。', {
              rev: conflictRev,
            })
          : t('检测到远端规则已更新，请先重新加载后再合并保存。')}
      </p>
      <div class="bf-gr-banner-actions">
        <button
          type="button"
          class="bf-st-sec"
          data-testid="global-rules-copy-draft-btn"
          onclick={() => void handleCopyDraft()}
        >
          {t('复制我的草稿')}
        </button>
        <button
          type="button"
          class="bf-st-pri"
          data-testid="global-rules-conflict-reload-btn"
          disabled={loading}
          onclick={() => void loadRules()}
        >
          {t('重新加载最新规则')}
        </button>
      </div>
    </div>
  {/if}

  <textarea
    class="bf-gr-editor"
    data-testid="global-rules-textarea"
    bind:value={draft}
    readonly={!canEdit}
    spellcheck="false"
    aria-label={t('全局规则 (AGENTS.md)')}
    placeholder={t('在此编写全局 AGENTS.md 规则（支持 Markdown，上限 64 KiB）…')}
  ></textarea>

  <footer class="bf-gr-foot">
    <span
      class="bf-gr-counter"
      class:is-over={draftBytes > maxBytes}
      data-testid="global-rules-byte-counter"
    >
      {draftBytes} / {maxBytes} B
    </span>
    {#if canEdit}
      <button
        type="button"
        class="bf-st-pri"
        data-testid="global-rules-save-btn"
        disabled={saving || !isDirty || localValidationErr !== null}
        onclick={() => void handleSave()}
      >
        {saving ? t('保存中…') : t('保存并同步')}
      </button>
    {/if}
  </footer>

  {#if localValidationErr !== null}
    <p class="bf-st-err" role="alert" data-testid="global-rules-validation-err">
      {validationMessage(localValidationErr)}
    </p>
  {/if}

  {#if feedback}
    <p
      class={feedbackIsError ? 'bf-st-err' : 'bf-st-fb'}
      role="status"
      data-testid="global-rules-feedback"
    >
      {feedback}
    </p>
  {/if}
</section>
