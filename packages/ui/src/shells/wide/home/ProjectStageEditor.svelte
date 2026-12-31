<script lang="ts">
  import { STANDARD_RD_STAGES, type ProjectStageRow } from './project_stages';

  interface Props {
    initialRows: readonly ProjectStageRow[];
    onCancel: () => void;
    onSave: (rows: ProjectStageRow[]) => void;
  }

  let { initialRows, onCancel, onSave }: Props = $props();

  let rows = $derived<ProjectStageRow[]>(
    initialRows.length > 0
      ? initialRows.map((r) => ({ ...r }))
      : [{ id: `st-${Date.now()}`, name: '', done: 0, total: 1, nextStep: '' }],
  );

  function addRow(): void {
    rows = [
      ...rows,
      { id: `st-${Date.now()}-${rows.length}`, name: '', done: 0, total: 1, nextStep: '' },
    ];
  }

  function applyStandardTemplate(): void {
    rows = STANDARD_RD_STAGES.map((st, idx) => ({
      id: `st-rd-${Date.now()}-${idx}`,
      ...st,
    }));
  }

  function updateRow(id: string, patch: Partial<ProjectStageRow>): void {
    rows = rows.map((r) => (r.id === id ? { ...r, ...patch } : r));
  }

  function removeRow(id: string): void {
    rows = rows.filter((r) => r.id !== id);
  }

  function handleSave(): void {
    const cleaned = rows
      .map((r) => ({
        ...r,
        name: r.name.trim(),
        done: Math.max(0, Number(r.done) || 0),
        total: Math.max(0, Number(r.total) || 0),
        nextStep: r.nextStep.trim(),
      }))
      .filter((r) => r.name.length > 0);
    onSave(cleaned);
  }
</script>

<div class="bf-se" data-testid="project-stage-editor">
  <div class="bf-se-head">
    <span>阶段名称</span>
    <span>已完成</span>
    <span>总数</span>
    <span>下一步</span>
    <span></span>
  </div>

  <div class="bf-se-rows">
    {#each rows as row (row.id)}
      <div class="bf-se-row">
        <input
          type="text"
          placeholder="例如 核心开发"
          value={row.name}
          oninput={(e) => updateRow(row.id, { name: (e.currentTarget as HTMLInputElement).value })}
        />
        <input
          type="number"
          min="0"
          value={row.done}
          oninput={(e) =>
            updateRow(row.id, {
              done: Math.max(0, Number((e.currentTarget as HTMLInputElement).value) || 0),
            })}
        />
        <input
          type="number"
          min="0"
          value={row.total}
          oninput={(e) =>
            updateRow(row.id, {
              total: Math.max(0, Number((e.currentTarget as HTMLInputElement).value) || 0),
            })}
        />
        <input
          type="text"
          placeholder="下一步动作"
          value={row.nextStep}
          oninput={(e) =>
            updateRow(row.id, { nextStep: (e.currentTarget as HTMLInputElement).value })}
        />
        <button type="button" class="bf-rm" aria-label="删除阶段" onclick={() => removeRow(row.id)}>
          ×
        </button>
      </div>
    {/each}
  </div>

  <div class="bf-se-foot">
    <div class="bf-se-left">
      <button type="button" class="bf-btn" onclick={addRow}>+ 加一个阶段</button>
      <button type="button" class="bf-btn" onclick={applyStandardTemplate}>套用研发标准阶段</button>
    </div>
    <div class="bf-se-right">
      <button type="button" class="bf-btn" onclick={onCancel}>取消</button>
      <button type="button" class="bf-btn is-primary" onclick={handleSave}>保存阶段</button>
    </div>
  </div>
</div>

<style>
  .bf-se {
    margin-top: var(--space-3);
    padding: var(--space-3);
    border-radius: var(--radius-sm);
    background: var(--color-surface-elevated);
    border: 1px solid var(--color-border-subtle);
    display: flex;
    flex-direction: column;
    gap: var(--space-2);
  }
  .bf-se-head,
  .bf-se-row {
    display: grid;
    grid-template-columns: 1.3fr 70px 70px 1.6fr 26px;
    gap: var(--space-2);
    align-items: center;
  }
  .bf-se-head {
    font-size: 0.72rem;
    color: var(--color-text-muted);
  }
  .bf-se-rows {
    display: flex;
    flex-direction: column;
    gap: 6px;
  }
  input {
    width: 100%;
    padding: 5px 8px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-strong);
    background: var(--color-bg-canvas);
    color: var(--color-text-primary);
    font-size: 0.78rem;
  }
  .bf-rm {
    width: 24px;
    height: 24px;
    border: none;
    border-radius: var(--radius-sm);
    background: transparent;
    color: var(--color-text-muted);
    cursor: pointer;
    font-size: 0.9rem;
  }
  .bf-rm:hover {
    background: var(--color-danger-subtle);
    color: var(--color-danger);
  }
  .bf-se-foot {
    padding-top: var(--space-2);
    border-top: 1px solid var(--color-border-subtle);
    display: flex;
    justify-content: space-between;
    align-items: center;
    gap: var(--space-2);
    flex-wrap: wrap;
  }
  .bf-se-left,
  .bf-se-right {
    display: flex;
    gap: var(--space-2);
    flex-wrap: wrap;
  }
  .bf-btn {
    padding: 5px 10px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-strong);
    background: var(--color-surface-card);
    color: var(--color-text-primary);
    font-size: 0.76rem;
    cursor: pointer;
  }
  .bf-btn.is-primary {
    border-color: var(--color-accent);
    background: var(--color-accent);
    color: var(--color-text-inverse);
    font-weight: 600;
  }
</style>
