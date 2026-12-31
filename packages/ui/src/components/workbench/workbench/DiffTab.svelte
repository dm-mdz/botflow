<script lang="ts">
  import './diff_tab.css';
import { callFilesRpc } from '../../../bindings/actions/files_rpc_actions';
import { isRpcError } from '../../../bindings/actions/rpc_error_helper';
  import { formatRpcError } from '../../../bindings/actions/rpc_error_helper';
  import { connStore } from '../../../bindings/conn.svelte';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import ReviewCommentsDrawer from './ReviewCommentsDrawer.svelte';
  import { loadGitDiffHunks, type DiffHunkItem } from './diff_loader';

  interface Props {
    projId?: number | null;
    workdir?: string;
    hunks?: readonly DiffHunkItem[];
    files?: readonly DiffHunkItem[];
    onStageHunk?: (hunkId: string) => void;
    onAddComment?: (hunkId: string, comment: string) => void;
  }

  let { projId = null, workdir = '', hunks, files, onStageHunk, onAddComment }: Props = $props();

  let loadedHunks = $state<DiffHunkItem[]>([]);
  let emptyReason = $state('当前目录未检测到 Git 仓库或无改动');
  let loading = $state(false);
  let feedback = $state<string | null>(null);
  let commentDraft = $state('');
  let activeHunkId = $state<string | null>(null);
  let reviewRefreshKey = $state(0);
  let loadEpoch = 0;

  const hasExplicitItems = $derived(hunks !== undefined || files !== undefined);
  const resolvedWorkdir = $derived(
    workdir.trim() || (projId ? (workspaceStore.getProject(projId)?.workspacePath ?? '') : ''),
  );
  const shortDirLabel = $derived.by(() => {
    const clean = resolvedWorkdir.replace(/[\\/]+$/, '');
    if (!clean) return projId ? `项目 #${projId}` : '工作区';
    const segs = clean.split(/[\\/]/).filter(Boolean);
    return segs[segs.length - 1] ?? clean;
  });
  const displayHunks = $derived(hunks ?? files ?? loadedHunks);

  async function refreshDiff(dir: string): Promise<void> {
    const epoch = ++loadEpoch;
    loading = true;
    try {
      const result = await loadGitDiffHunks(dir, projId ?? undefined);
      if (epoch !== loadEpoch) return;
      loadedHunks = result.hunks;
      emptyReason = result.emptyReason;
    } finally {
      if (epoch === loadEpoch) loading = false;
    }
  }

  $effect(() => {
    const connected = connStore.status === 'connected';
    const dir = resolvedWorkdir;
    if (hasExplicitItems || !connected || !dir) return;
    void refreshDiff(dir);
  });

  async function handleStage(hunk: DiffHunkItem): Promise<void> {
    if (onStageHunk) {
      onStageHunk(hunk.id);
      return;
    }
    if ((!resolvedWorkdir && !projId) || hunk.staged) return;
    feedback = null;
    try {
      const params: Record<string, unknown> = {
        ...(projId ? { proj_id: projId } : {}),
        ...(resolvedWorkdir ? { repo_dir: resolvedWorkdir, work_dir: resolvedWorkdir } : {}),
        file_path: hunk.filePath,
      };
      if (hunk.untracked) {
        params.stage_file = true;
      } else {
        params.patch = hunk.patch;
      }
      await callFilesRpc('tool.git.stage_hunk', params);
      feedback = `已暂存 ${hunk.filePath}`;
      await refreshDiff(resolvedWorkdir);
    } catch (err) {
      feedback = formatRpcError(err, '暂存改动失败');
    }
  }

  async function handleCommentSubmit(ev: SubmitEvent, hunk: DiffHunkItem): Promise<void> {
    ev.preventDefault();
    const text = commentDraft.trim();
    if (!text) return;
    if (onAddComment) {
      onAddComment(hunk.id, text);
      commentDraft = '';
      activeHunkId = null;
      return;
    }
    feedback = null;
    try {
      const lineMatch = /\+(\d+)/.exec(hunk.header);
      const lineNo = lineMatch ? Number.parseInt(lineMatch[1]!, 10) || 1 : 1;
      await callFilesRpc('tool.git.review.add', {
        proj_id: projId ?? 0,
        file_path: hunk.filePath,
        line_no: lineNo,
        body: text,
      });
      commentDraft = '';
      activeHunkId = null;
      reviewRefreshKey += 1;
      feedback = `已保存批注：${hunk.filePath}`;
    } catch (err) {
      feedback = err instanceof Error ? err.message : '保存批注失败';
    }
  }
</script>

<section class="bf-diff-tab" aria-label="代码改动审查" data-testid="diff-tab">
  {#if !hasExplicitItems && (resolvedWorkdir || projId)}
    <div class="bf-diff-bar">
      <span class="bf-diff-dir" title={resolvedWorkdir}>{shortDirLabel}</span>
      <button
        type="button"
        class="bf-hunk-btn"
        data-testid="diff-refresh-btn"
        disabled={loading}
        onclick={() => void refreshDiff(resolvedWorkdir)}
      >
        {loading ? '刷新中…' : '刷新改动'}
      </button>
    </div>
  {/if}

  {#if feedback}
    <p class="bf-diff-fb" role="status">{feedback}</p>
  {/if}

  {#if displayHunks.length === 0}
    <div class="bf-diff-empty" data-testid="diff-empty">{emptyReason}</div>
  {:else}
    {#each displayHunks as hunk (hunk.id)}
      <article class="bf-hunk-card" data-testid="diff-hunk-{hunk.filePath}">
        <header class="bf-hunk-head">
          <span class="bf-hunk-file" title={hunk.filePath}>{hunk.filePath}</span>
          <div class="bf-hunk-acts">
            <button type="button" class="bf-hunk-btn" onclick={() => void handleStage(hunk)}>
              {hunk.staged ? '已暂存' : '暂存改动'}
            </button>
            <button
              type="button"
              class="bf-hunk-btn"
              onclick={() => {
                activeHunkId = activeHunkId === hunk.id ? null : hunk.id;
              }}
            >
              批注
            </button>
          </div>
        </header>
        <div class="bf-hunk-meta" title={hunk.header}>{hunk.header}</div>
        <pre class="bf-hunk-patch">{hunk.patch}</pre>
        {#if activeHunkId === hunk.id}
          <form class="bf-comment-form" onsubmit={(ev) => void handleCommentSubmit(ev, hunk)}>
            <input
              type="text"
              class="bf-comment-input"
              placeholder="写下逐行审查意见…"
              bind:value={commentDraft}
            />
            <button type="submit" class="bf-comment-send">保存</button>
          </form>
        {/if}
      </article>
    {/each}
  {/if}

  <ReviewCommentsDrawer {projId} refreshKey={reviewRefreshKey} />
</section>
