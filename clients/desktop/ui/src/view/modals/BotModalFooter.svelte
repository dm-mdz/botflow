<script lang="ts">
  interface Props {
    mode: 'create' | 'edit';
    canDelete: boolean;
    busy: boolean;
    confirmDelete: boolean;
    onRequestDelete: () => void;
    onCancelDelete: () => void;
    onConfirmDelete: () => void;
    onClose: () => void;
  }

  let {
    mode,
    canDelete,
    busy,
    confirmDelete,
    onRequestDelete,
    onCancelDelete,
    onConfirmDelete,
    onClose,
  }: Props = $props();
</script>

<footer class="bf-mf-foot">
  {#if canDelete}
    <div class="bf-mf-left">
      {#if !confirmDelete}
        <button
          type="button"
          class="bf-mf-danger"
          data-testid="bot-delete-btn"
          disabled={busy}
          onclick={onRequestDelete}
        >
          删除 Bot
        </button>
      {:else}
        <button
          type="button"
          class="bf-mf-danger-solid"
          data-testid="bot-delete-confirm-btn"
          disabled={busy}
          onclick={onConfirmDelete}
        >
          确认删除
        </button>
        <button type="button" class="bf-mf-sec" disabled={busy} onclick={onCancelDelete}>
          取消
        </button>
      {/if}
    </div>
  {/if}
  <div class="bf-mf-right">
    <button type="button" class="bf-mf-sec" disabled={busy} onclick={onClose}>取消</button>
    <button type="submit" class="bf-mf-pri" data-testid="bot-submit-btn" disabled={busy}>
      {busy ? '提交中…' : mode === 'create' ? '创建 Bot' : '保存更改'}
    </button>
  </div>
</footer>
