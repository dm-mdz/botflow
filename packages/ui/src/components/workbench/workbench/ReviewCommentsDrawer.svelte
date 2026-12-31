<script lang="ts">
import { callFilesRpc } from '../../../bindings/actions/files_rpc_actions';
  import { connStore } from '../../../bindings/conn.svelte';

  export interface GitReviewComment {
    id: number;
    proj_id: number;
    file_path: string;
    line_no: number;
    body: string;
    status: string;
    reply_note: string;
    created_ms: number;
  }

  interface Props {
    projId?: number | null;
    refreshKey?: number;
  }

  let { projId = null, refreshKey = 0 }: Props = $props();

  let comments = $state<GitReviewComment[]>([]);
  let loading = $state(false);
  let loaded = $state(false);
  let loadError = $state<string | null>(null);
  let actionError = $state<string | null>(null);
  let feedback = $state<string | null>(null);
  let replyDrafts = $state<Record<number, string>>({});
  let resolvingId = $state<number | null>(null);

  function parseReviewComments(raw: unknown): GitReviewComment[] {
    if (typeof raw !== 'object' || raw === null) return [];
    const rec = raw as { comments?: unknown; items?: unknown };
    const list = Array.isArray(rec.comments)
      ? rec.comments
      : Array.isArray(rec.items)
        ? rec.items
        : [];
    const out: GitReviewComment[] = [];
    for (const item of list) {
      if (typeof item !== 'object' || item === null) continue;
      const r = item as Record<string, unknown>;
      const id = typeof r.id === 'number' ? r.id : Number(r.id);
      if (!Number.isFinite(id) || id <= 0) continue;
      out.push({
        id,
        proj_id: typeof r.proj_id === 'number' ? r.proj_id : Number(r.proj_id) || 0,
        file_path: typeof r.file_path === 'string' ? r.file_path : '',
        line_no: typeof r.line_no === 'number' ? r.line_no : 1,
        body: typeof r.body === 'string' ? r.body : '',
        status: typeof r.status === 'string' ? r.status : 'open',
        reply_note: typeof r.reply_note === 'string' ? r.reply_note : '',
        created_ms: typeof r.created_ms === 'number' ? r.created_ms : 0,
      });
    }
    return out;
  }

  async function refreshComments(): Promise<void> {
    loading = true;
    loadError = null;
    try {
      const wireProj = typeof projId === 'number' && projId > 0 ? projId : 0;
      const res = await callFilesRpc<unknown>(
        'tool.git.review.list',
        wireProj > 0 ? { proj_id: wireProj } : {},
      );
      comments = parseReviewComments(res);
      loaded = true;
    } catch (err) {
      loadError = err instanceof Error ? err.message : '加载代码审查批注失败';
    } finally {
      loading = false;
    }
  }

  $effect(() => {
    void projId;
    void refreshKey;
    if (connStore.status === 'connected') void refreshComments();
  });

  async function handleResolve(comment: GitReviewComment): Promise<void> {
    if (resolvingId !== null) return;
    resolvingId = comment.id;
    actionError = null;
    feedback = null;
    try {
      const note = (replyDrafts[comment.id] ?? '').trim();
      const res = await callFilesRpc<{ ok?: boolean }>('tool.git.review.resolve', {
        id: comment.id,
        reply_note: note,
      });
      if (res && res.ok === false) {
        throw new Error('关闭审查批注被核心拒绝');
      }
      replyDrafts = { ...replyDrafts, [comment.id]: '' };
      feedback = `已解决批注 #${comment.id}`;
      await refreshComments();
    } catch (err) {
      actionError = err instanceof Error ? err.message : '解决审查批注失败';
    } finally {
      resolvingId = null;
    }
  }
</script>

<section class="bf-rev-sec" aria-label="代码审查批注" data-testid="review-comments-drawer">
  <div class="bf-rev-head">
    <strong class="bf-rev-title">代码审查批注 ({comments.length})</strong>
    <button
      type="button"
      class="bf-hunk-btn"
      data-testid="review-refresh-btn"
      disabled={loading}
      onclick={() => void refreshComments()}
    >
      {loading ? '加载中…' : '刷新批注'}
    </button>
  </div>

  {#if actionError}
    <p class="bf-rev-err" role="alert" data-testid="review-action-error">{actionError}</p>
  {:else if feedback}
    <p class="bf-diff-fb" role="status">{feedback}</p>
  {/if}

  {#if loadError}
    <p class="bf-rev-err" role="alert" data-testid="review-comments-error">{loadError}</p>
  {:else if loading && !loaded}
    <div class="bf-diff-empty">正在加载审查批注…</div>
  {:else if comments.length === 0}
    <div class="bf-diff-empty" data-testid="review-comments-empty">暂无代码审查批注。</div>
  {:else}
    <ul class="bf-rev-list">
      {#each comments as c (c.id)}
        {@const resolved = c.status === 'resolved'}
        <li class="bf-rev-item" data-testid="review-comment-{c.id}">
          <div class="bf-rev-top">
            <span class="bf-rev-loc">{c.file_path}:{c.line_no}</span>
            <span class="bf-rev-st" class:is-done={resolved}>
              {resolved ? '已解决' : '待处理'}
            </span>
          </div>
          <p class="bf-rev-body">{c.body}</p>
          {#if resolved}
            {#if c.reply_note}
              <p class="bf-rev-note">回复：{c.reply_note}</p>
            {/if}
          {:else}
            <div class="bf-rev-resolve">
              <input
                type="text"
                class="bf-comment-input"
                placeholder="填写处理说明（可选）…"
                value={replyDrafts[c.id] ?? ''}
                data-testid="review-reply-input-{c.id}"
                oninput={(ev) => {
                  replyDrafts = {
                    ...replyDrafts,
                    [c.id]: (ev.currentTarget as HTMLInputElement).value,
                  };
                }}
              />
              <button
                type="button"
                class="bf-comment-send"
                disabled={resolvingId === c.id}
                data-testid="review-resolve-btn-{c.id}"
                onclick={() => void handleResolve(c)}
              >
                {resolvingId === c.id ? '处理中…' : '解决'}
              </button>
            </div>
          {/if}
        </li>
      {/each}
    </ul>
  {/if}
</section>
