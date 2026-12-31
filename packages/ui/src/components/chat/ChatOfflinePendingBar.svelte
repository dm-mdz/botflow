<script lang="ts">
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { isNonOfflineDirectInterruptOrSteer, type ChatMessage } from '../../bindings/chat.svelte';
  import { UiIcon } from '../common';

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

  const visibleQueuedMsgs = $derived(
    offlineQueuedMsgs.filter((m) => !isNonOfflineDirectInterruptOrSteer(m)),
  );

  // Reconnect drains QUEUED -> DISPATCHED via msg_dispatched, so msg.execDeviceOffline
  // only overrides stale cluster online state while genuinely offline-queued items remain.
  const effectiveExecOffline = $derived(
    execDeviceOffline || visibleQueuedMsgs.some((m) => m.execDeviceOffline === true),
  );
  const activeError = $derived(promoteError || withdrawError);
  let expandedEpochById = $state<Record<number, number>>({});
  const liveAddedEpoch = new Map<number, number>();
  let liveEpochSeq = 0;

  const currentEpochById = $derived.by(() => {
    const nextIds = new Set(visibleQueuedMsgs.map((m) => m.id));
    for (const id of liveAddedEpoch.keys()) {
      if (!nextIds.has(id)) liveAddedEpoch.delete(id);
    }
    liveEpochSeq += 1;
    const out: Record<number, number> = {};
    for (const id of nextIds) {
      let ep = liveAddedEpoch.get(id);
      if (ep === undefined) {
        ep = liveEpochSeq;
        liveAddedEpoch.set(id, ep);
      }
      out[id] = ep;
    }
    return out;
  });

  function toggleExpand(msgId: number): void {
    const ep = currentEpochById[msgId];
    if (ep === undefined) return;
    const next: Record<number, number> = {};
    for (const [k, v] of Object.entries(expandedEpochById)) {
      const id = Number(k);
      if (currentEpochById[id] === v) next[id] = v;
    }
    if (next[msgId] === ep) delete next[msgId];
    else next[msgId] = ep;
    expandedEpochById = next;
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

{#if visibleQueuedMsgs.length > 0 || execDeviceOffline}
  <div
    class="bf-offline-pending-bar"
    role="status"
    data-testid="chat-offline-pending-bar"
    data-queue-reason={effectiveExecOffline ? 'offline' : 'online_queued'}
  >
    <div class="bf-offline-pending-head" data-testid="offline-pending-head">
      <span>
        {effectiveExecOffline ? t('执行设备离线，消息将暂存待发') : t('排队待发消息（等待本轮完成）')}
        {#if visibleQueuedMsgs.length > 0}（{visibleQueuedMsgs.length}）{/if}
      </span>
      {#if activeError}<span class="bf-offline-pending-err" data-testid="pending-action-error">{activeError}</span>{/if}
    </div>
    {#if visibleQueuedMsgs.length > 0}
      <div class="bf-offline-pending-list" data-testid="offline-pending-list">
        {#each visibleQueuedMsgs as qm (qm.id)}
          {@const isExp =
            currentEpochById[qm.id] !== undefined &&
            expandedEpochById[qm.id] === currentEpochById[qm.id]}
          {@const atts = qm.attachments ?? []}
          {@const previewLabel = qm.content.trim() || (atts.length > 0 ? (isEn() ? '[Attachment]' : '[附件消息]') : '')}
          {@const queuedTimeLabel = formatQueuedTime(qm.createdAtMs)}
          <div
            class="bf-offline-pending-item"
            class:is-expanded={isExp}
            data-msg-id={qm.id}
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
                    {#each atts as att, idx (`${att.id}:${idx}`)}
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
