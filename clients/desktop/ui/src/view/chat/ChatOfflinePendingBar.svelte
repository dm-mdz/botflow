<script lang="ts">
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import type { ChatMessage } from '../../stores/chat.svelte';
  import UiIcon from '../common/UiIcon.svelte';

  let {
    execDeviceOffline,
    offlineQueuedMsgs,
    withdrawError,
    promoteError = null,
    promotingMsgIds = {},
    onWithdraw,
    onPromote,
  }: {
    execDeviceOffline: boolean;
    offlineQueuedMsgs: readonly ChatMessage[];
    withdrawError: string | null;
    promoteError?: string | null;
    promotingMsgIds?: Readonly<Record<number, boolean>>;
    onWithdraw: (msg: ChatMessage) => void;
    onPromote?: (msg: ChatMessage) => void;
  } = $props();

  // Reconnect drains QUEUED -> DISPATCHED via msg_dispatched, so msg.execDeviceOffline
  // only overrides stale cluster online state while genuinely offline-queued items remain.
  const effectiveExecOffline = $derived(
    execDeviceOffline || offlineQueuedMsgs.some((m) => m.execDeviceOffline === true),
  );
  const activeError = $derived(promoteError || withdrawError);
  let expandedIds = $state<Record<number, boolean>>({});

  $effect(() => {
    const liveIds = new Set(offlineQueuedMsgs.map((m) => m.id));
    let hasStale = false;
    for (const k of Object.keys(expandedIds)) {
      if (!liveIds.has(Number(k))) {
        hasStale = true;
        break;
      }
    }
    if (hasStale) {
      const next: Record<number, boolean> = {};
      for (const k of Object.keys(expandedIds)) {
        const id = Number(k);
        if (liveIds.has(id) && expandedIds[id]) next[id] = true;
      }
      expandedIds = next;
    }
  });

  function toggleExpand(msgId: number): void {
    expandedIds = { ...expandedIds, [msgId]: !expandedIds[msgId] };
  }

  function formatQueuedTime(ms: number): string {
    if (!Number.isFinite(ms) || ms <= 0) return '';
    const d = new Date(ms);
    if (Number.isNaN(d.getTime())) return '';
    const now = new Date();
    const hh = String(d.getHours()).padStart(2, '0');
    const mm = String(d.getMinutes()).padStart(2, '0');
    const ss = String(d.getSeconds()).padStart(2, '0');
    const sameDay =
      d.getFullYear() === now.getFullYear() &&
      d.getMonth() === now.getMonth() &&
      d.getDate() === now.getDate();
    return sameDay ? `${hh}:${mm}:${ss}` : `${d.getMonth() + 1}/${d.getDate()} ${hh}:${mm}`;
  }

  function formatAttSize(bytes: number): string {
    if (!Number.isFinite(bytes) || bytes <= 0) return '';
    if (bytes < 1024) return `${bytes} B`;
    if (bytes < 1024 * 1024) return `${(bytes / 1024).toFixed(1)} KB`;
    return `${(bytes / (1024 * 1024)).toFixed(1)} MB`;
  }
</script>

{#if offlineQueuedMsgs.length > 0 || execDeviceOffline}
  <div
    class="bf-offline-pending-bar"
    role="status"
    data-testid="chat-offline-pending-bar"
    data-queue-reason={effectiveExecOffline ? 'offline' : 'online_queued'}
  >
    <div class="bf-offline-pending-head" data-testid="offline-pending-head">
      <span>
        {effectiveExecOffline ? t('执行设备离线，消息将暂存待发') : t('排队待发消息（等待本轮完成）')}
        {#if offlineQueuedMsgs.length > 0}（{offlineQueuedMsgs.length}）{/if}
      </span>
      {#if activeError}<span class="bf-offline-pending-err" data-testid="pending-action-error">{activeError}</span>{/if}
    </div>
    {#if offlineQueuedMsgs.length > 0}
      <div class="bf-offline-pending-list" data-testid="offline-pending-list">
        {#each offlineQueuedMsgs as qm (qm.id)}
          {@const isExp = expandedIds[qm.id] === true}
          {@const atts = qm.attachments ?? []}
          {@const previewLabel = qm.content.trim() || (atts.length > 0 ? (isEn() ? '[Attachment]' : '[附件消息]') : '')}
          {@const queuedTimeLabel = formatQueuedTime(qm.createdAtMs)}
          <div
            class="bf-offline-pending-item"
            class:is-expanded={isExp}
            data-testid="offline-pending-item-{qm.id}"
          >
            <div class="bf-offline-pending-row">
              <button
                type="button"
                class="bf-offline-pending-toggle"
                aria-expanded={isExp}
                data-testid="offline-pending-toggle-{qm.id}"
                onclick={() => toggleExpand(qm.id)}
              >
                <span class="bf-offline-pending-chev" aria-hidden="true">
                  <UiIcon name={isExp ? 'chevron-down' : 'chevron-right'} size={12} />
                </span>
                <span class="bf-offline-pending-text">{previewLabel}</span>
                {#if !isExp && atts.length > 0}
                  <span class="bf-offline-pending-att-cnt" data-testid="offline-pending-att-count-{qm.id}">
                    <UiIcon name="paperclip" size={11} />
                    <span>{atts.length}</span>
                  </span>
                {/if}
              </button>
              <span class="bf-offline-pending-acts">
                {#if !effectiveExecOffline && onPromote}
                  <button
                    type="button"
                    class="bf-offline-promote-btn"
                    data-testid="pending-promote-btn-{qm.id}"
                    disabled={Boolean(promotingMsgIds[qm.id])}
                    onclick={() => onPromote(qm)}
                  >
                    {isEn() ? 'Promote' : '插队'}
                  </button>
                {/if}
                <button
                  type="button"
                  class="bf-offline-withdraw-btn"
                  data-testid="offline-withdraw-btn-{qm.id}"
                  onclick={() => onWithdraw(qm)}
                >
                  {t('撤回')}
                </button>
              </span>
            </div>
            {#if isExp}
              <div class="bf-offline-pending-detail" data-testid="offline-pending-detail-{qm.id}">
                {#if qm.content.trim()}
                  <pre class="bf-offline-pending-full">{qm.content}</pre>
                {/if}
                {#if atts.length > 0}
                  <div class="bf-offline-pending-atts" data-testid="offline-pending-atts-{qm.id}">
                    {#each atts as att (att.id)}
                      <span class="bf-offline-pending-att">
                        <UiIcon name="paperclip" size={11} />
                        <span class="bf-offline-pending-att-name">{att.name}</span>
                        {#if att.size > 0}
                          <span class="bf-offline-pending-att-sz">{formatAttSize(att.size)}</span>
                        {/if}
                      </span>
                    {/each}
                  </div>
                {/if}
                {#if queuedTimeLabel}
                  <div class="bf-offline-pending-meta" data-testid="offline-pending-time-{qm.id}">
                    {isEn() ? 'Queued at' : '排队于'} {queuedTimeLabel}
                  </div>
                {/if}
              </div>
            {/if}
          </div>
        {/each}
      </div>
    {/if}
  </div>
{/if}
