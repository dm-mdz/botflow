<script lang="ts">
  import './chat-approval-cards.css';
  import './review-checklist-card.css';
  import { untrack } from 'svelte';
  import { t } from '../../../lib/i18n/index.svelte';
  import type { InteractionHostContext, InteractionReceipt, InteractionRequest } from '../../../lib/interaction-registry';
  import UiIcon from '../../common/UiIcon.svelte';
  import {
    buildChecklistReceipt, computeChecklistStats, getOrInitChecklistDraft,
    getSubmittedChecklistReceipt, markChecklistSubmitted, parseReviewChecklistPayload,
    saveChecklistDraft, type ReviewChecklistItem, type ReviewChecklistReceiptPayload,
  } from './review-checklist-model';

  interface Props {
    request: InteractionRequest;
    context?: InteractionHostContext;
    onReceipt: (receipt: InteractionReceipt) => Promise<void>;
  }

  let { request, onReceipt }: Props = $props();

  const CLOSED_STATUSES = new Set(['answered', 'resolved', 'closed', 'done']);
  const parsed = $derived(parseReviewChecklistPayload(request));
  const initialDraft = untrack(() => getOrInitChecklistDraft(request.id, parseReviewChecklistPayload(request)));

  let checkedById = $state<Record<string, boolean>>({ ...initialDraft.checkedById });
  let notesById = $state<Record<string, string>>({ ...initialDraft.notesById });
  let globalNote = $state<string>(initialDraft.globalNote);
  let openNoteIds = $state<Record<string, boolean>>(
    Object.fromEntries(Object.entries(initialDraft.notesById).filter(([, v]) => v.trim().length > 0).map(([k]) => [k, true])),
  );
  let busy = $state(false);
  let submittingLock = false;
  let errorMsg = $state<string | null>(null);
  let submittedReceipt = $state<ReviewChecklistReceiptPayload | null>(untrack(() => getSubmittedChecklistReceipt(request.id)));

  const isReadOnly = $derived(
    submittedReceipt !== null || Boolean(request.todo?.status && CLOSED_STATUSES.has(request.todo.status.toLowerCase())),
  );
  const botBadgeName = $derived(
    request.todo?.botName || (typeof request.meta?.botName === 'string' ? request.meta.botName : ''),
  );
  const stats = $derived(computeChecklistStats(parsed, { checkedById, notesById, globalNote }));

  const groupedSections = $derived.by(() => {
    if (parsed.sections.length === 0) return [{ id: '__all__', title: '', items: parsed.items }];
    const secMap = new Map<string, ReviewChecklistItem[]>(parsed.sections.map((s) => [s.id, []]));
    const ungrouped: ReviewChecklistItem[] = [];
    for (const item of parsed.items) {
      if (item.sectionId && secMap.has(item.sectionId)) secMap.get(item.sectionId)!.push(item);
      else ungrouped.push(item);
    }
    const out = parsed.sections
      .map((s) => ({ id: s.id, title: s.title, items: secMap.get(s.id) ?? [] }))
      .filter((s) => s.items.length > 0);
    if (ungrouped.length > 0) out.push({ id: '__other__', title: t('其他检查项'), items: ungrouped });
    return out;
  });

  function persistDraft(): void { saveChecklistDraft(request.id, { checkedById, notesById, globalNote }); }
  function toggleItem(itemId: string): void {
    if (busy || isReadOnly) return;
    errorMsg = null;
    checkedById = { ...checkedById, [itemId]: !checkedById[itemId] };
    persistDraft();
  }
  function toggleAll(): void {
    if (busy || isReadOnly || !parsed.valid) return;
    errorMsg = null;
    const nextVal = !stats.allChecked;
    const nextMap: Record<string, boolean> = {};
    for (const item of parsed.items) nextMap[item.id] = nextVal;
    checkedById = nextMap;
    persistDraft();
  }
  function setItemNote(itemId: string, value: string): void { notesById = { ...notesById, [itemId]: value }; persistDraft(); }
  function setGlobalNote(value: string): void { globalNote = value; persistDraft(); }
  function toggleNoteEditor(itemId: string): void { openNoteIds = { ...openNoteIds, [itemId]: !openNoteIds[itemId] }; }
  function badgeClass(badge: string): string {
    const up = badge.trim().toUpperCase();
    return up === 'P0' || up === 'CRITICAL' ? 'is-p0' : up === 'P1' || up === 'HIGH' ? 'is-p1' : '';
  }
  function formatSafeError(err: unknown): string {
    const raw = err instanceof Error ? err.message : '';
    return raw && !/\b(?:DM|BF)_[A-Z0-9_]+\b/.test(raw) ? raw : t('提交失败');
  }

  async function handleSubmit(): Promise<void> {
    if (submittingLock || busy || isReadOnly) return;
    if (!stats.canSubmit) {
      errorMsg = stats.missingRequiredIds.length > 0 ? t('请先勾选全部必填评审项') : t('请至少勾选一项后再提交');
      return;
    }
    submittingLock = true;
    busy = true;
    errorMsg = null;
    const receiptPayload = buildChecklistReceipt(parsed, { checkedById, notesById, globalNote });
    try {
      await onReceipt({
        requestId: request.id, kind: 'review_checklist', action: 'allow_once',
        note: receiptPayload.global_note, answerJson: JSON.stringify(receiptPayload),
      });
      markChecklistSubmitted(request.id, receiptPayload);
      submittedReceipt = receiptPayload;
    } catch (err) {
      errorMsg = formatSafeError(err);
    } finally {
      busy = false;
      submittingLock = false;
    }
  }

  async function handleDeny(): Promise<void> {
    if (submittingLock || busy || isReadOnly) return;
    submittingLock = true;
    busy = true;
    errorMsg = null;
    try {
      await onReceipt({ requestId: request.id, kind: 'review_checklist', action: 'deny', note: globalNote.trim() });
    } catch (err) {
      errorMsg = formatSafeError(err);
    } finally {
      busy = false;
      submittingLock = false;
    }
  }
</script>

<div class="bf-ap-card is-compact bf-rc-card" data-interaction-kind="review_checklist" data-testid="review-checklist-card-{request.id}">
  <div class="bf-ap-head">
    <span class="bf-ap-ico is-accent"><UiIcon name="check-square" size={12} /></span>
    <span class="bf-ap-kind">{t('评审清单')}</span>
    {#if botBadgeName}<span class="bf-ap-bot">{botBadgeName}</span>{/if}
    {#if parsed.valid}
      <span class="bf-ap-badge is-accent" data-testid="checklist-progress-badge">
        {t('已选 {checked}/{total}', {
          checked: submittedReceipt ? submittedReceipt.checked_count : stats.checkedCount,
          total: submittedReceipt ? submittedReceipt.total_count : stats.totalCount,
        })}
      </span>
      {#if !isReadOnly}
        <button type="button" class="bf-rc-toggle-all" data-testid="checklist-toggle-all-btn" disabled={busy} onclick={toggleAll}>
          {stats.allChecked ? t('清空') : t('全选')}
        </button>
      {/if}
    {/if}
  </div>

  <p class="bf-ap-title">{request.title || t('评审清单')}</p>
  {#if parsed.summary}<p class="bf-ap-sub">{parsed.summary}</p>{/if}

  {#if isReadOnly}
    <div class="bf-rc-submitted" data-testid="checklist-submitted-summary">
      <span>
        {#if submittedReceipt}
          {submittedReceipt.decision === 'approved'
            ? t('已提交评审结论：全部通过 ({checked}/{total})', { checked: submittedReceipt.checked_count, total: submittedReceipt.total_count })
            : t('已提交评审结论：需修改 ({checked}/{total})', { checked: submittedReceipt.checked_count, total: submittedReceipt.total_count })}
        {:else}{t('该评审清单已完成提交')}{/if}
      </span>
      <span class="bf-ap-badge is-accent">{t('已提交')}</span>
    </div>
  {:else if !parsed.valid}
    <div class="bf-rc-submitted" data-testid="checklist-fallback-view">
      <span>{t('评审清单内容格式异常，可安全关闭或交由发起方重发。')}</span>
      <button type="button" class="bf-ap-btn" data-testid="checklist-deny-btn" disabled={busy} onclick={() => void handleDeny()}>{t('暂不处理')}</button>
    </div>
  {:else}
    <div class="bf-rc-list" data-testid="checklist-items-list">
      {#each groupedSections as group (group.id)}
        {#if group.title}<div class="bf-rc-sec-title">{group.title}</div>{/if}
        {#each group.items as item (item.id)}
          {@const checked = Boolean(checkedById[item.id])}
          {@const noteOpen = Boolean(openNoteIds[item.id])}
          <div class="bf-rc-row" class:is-checked={checked} data-testid="checklist-row-{item.id}">
            <div class="bf-rc-row-main">
              <label class="bf-rc-check-lbl">
                <input type="checkbox" class="bf-rc-check" data-testid="checklist-item-check-{item.id}" {checked} disabled={busy} onchange={() => toggleItem(item.id)} />
                <span class="bf-rc-copy">
                  <span class="bf-rc-top">
                    <span class="bf-rc-item-title">{item.title}</span>
                    {#if item.badge}
                      <span class="bf-rc-tag {badgeClass(item.badge)}" data-testid="checklist-item-badge-{item.id}">{item.badge}</span>
                    {/if}
                    {#if item.required}
                      <span class="bf-rc-tag is-req" data-testid="checklist-item-required-{item.id}">{t('必填')}</span>
                    {/if}
                  </span>
                  {#if item.detail}<span class="bf-rc-item-detail" title={item.detail}>{item.detail}</span>{/if}
                </span>
              </label>
              {#if item.allowNote}
                <button type="button" class="bf-rc-note-btn" class:is-active={noteOpen || Boolean((notesById[item.id] ?? '').trim())}
                  aria-label={t('填写批注')} title={t('填写批注')} data-testid="checklist-item-note-toggle-{item.id}"
                  disabled={busy} onclick={() => toggleNoteEditor(item.id)}>
                  <UiIcon name="pencil" size={12} />
                </button>
              {/if}
            </div>
            {#if item.allowNote && noteOpen}
              <input type="text" class="bf-rc-note-input" data-testid="checklist-item-note-{item.id}" aria-label={t('单项批注')}
                placeholder={item.notePlaceholder || t('输入此项评审批注…')} value={notesById[item.id] ?? ''}
                disabled={busy} oninput={(ev) => setItemNote(item.id, (ev.currentTarget as HTMLInputElement).value)} />
            {/if}
          </div>
        {/each}
      {/each}
    </div>

    {#if stats.missingRequiredIds.length > 0}
      <p class="bf-rc-hint" data-testid="checklist-required-hint">
        {t('还有 {count} 项必填项未勾选', { count: stats.missingRequiredIds.length })}
      </p>
    {/if}
    {#if errorMsg}<p class="bf-ap-err" role="alert">{errorMsg}</p>{/if}

    <div class="bf-rc-foot">
      <input type="text" class="bf-rc-global-note" data-testid="checklist-global-note" aria-label={t('总体评审批注（可选）')}
        placeholder={parsed.globalNotePlaceholder || t('总体评审批注（可选）…')} value={globalNote}
        disabled={busy} oninput={(ev) => setGlobalNote((ev.currentTarget as HTMLInputElement).value)} />
      <div class="bf-ap-actions">
        <button type="button" class="bf-ap-btn" data-testid="checklist-deny-btn" disabled={busy} onclick={() => void handleDeny()}>{t('暂不处理')}</button>
        <button type="button" class="bf-ap-btn is-accent" data-testid="checklist-submit-btn" disabled={busy || !stats.canSubmit} onclick={() => void handleSubmit()}>
          {parsed.submitLabel || t('提交评审结论')}
        </button>
      </div>
    </div>
  {/if}
</div>
