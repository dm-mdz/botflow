<script lang="ts">
  import { untrack } from 'svelte';
  import { SvelteMap } from 'svelte/reactivity';
  import { t } from '../../../lib/i18n/index.svelte';
import { callWorkspaceRpc } from '../../../bindings/actions/workspace_rpc_actions';
  import { workspaceStore } from '../../../bindings/workspace.svelte';

  export const MEMORY_MAX_CHARS = 4000;

  interface MemorySavePayload {
    scope: 'global' | 'bot';
    botId: number | null;
    content: string;
  }

  interface Props {
    projId?: number | null;
    initialBotId?: number | null;
    initialGlobalContent?: string;
    initialBotContents?: Record<string, string>;
    onSave?: (payload: MemorySavePayload) => void | Promise<void>;
  }

  let {
    projId = null,
    initialBotId = null,
    initialGlobalContent = '',
    initialBotContents = {},
    onSave,
  }: Props = $props();

  let scope = $state<'global' | 'bot'>('global');
  let selectedProjId = $state<number | null>(untrack(() => (projId && projId > 0 ? projId : null)));
  let selectedBotId = $state<number | null>(untrack(() => initialBotId));
  let saving = $state(false);
  let statusMsg = $state<string | null>(null);
  let loadEpoch = 0;
  let saveEpoch = 0;

  const buffers = new SvelteMap<string, string>();
  const dirtyKeys = new SvelteMap<string, boolean>();

  untrack(() => {
    if (initialGlobalContent) buffers.set('global', initialGlobalContent);
    for (const [id, text] of Object.entries(initialBotContents)) buffers.set(`bot:${id}`, text);
  });

  const projects = $derived(workspaceStore.projects.filter((p) => !p.archived));
  const effectiveProjId = $derived.by<number | null>(() => {
    if (selectedProjId !== null && projects.some((p) => p.id === selectedProjId)) {
      return selectedProjId;
    }
    if (projId && projId > 0 && projects.some((p) => p.id === projId)) {
      return projId;
    }
    if (initialBotId) {
      const initBot = workspaceStore.bots.find((b) => b.id === initialBotId);
      if (initBot && projects.some((p) => p.id === initBot.projId)) return initBot.projId;
    }
    return projects[0]?.id ?? null;
  });
  const bots = $derived.by(() => {
    if (effectiveProjId !== null) return workspaceStore.botsByProject(effectiveProjId);
    return projId && projId > 0 ? workspaceStore.botsByProject(projId) : workspaceStore.bots;
  });
  const effectiveBotId = $derived<number | null>(
    selectedBotId !== null && bots.some((b) => b.id === selectedBotId)
      ? selectedBotId
      : (bots[0]?.id ?? null),
  );
  const activeKey = $derived(scope === 'global' ? 'global' : `bot:${effectiveBotId ?? 'none'}`);
  const activeContent = $derived(buffers.get(activeKey) ?? '');
  const charCount = $derived(Array.from(activeContent).length);
  const isOverLimit = $derived(charCount > MEMORY_MAX_CHARS);

  $effect(() => {
    const curScope = scope;
    const curBot = curScope === 'bot' ? effectiveBotId : null;
    const key = curScope === 'global' ? 'global' : `bot:${curBot ?? 'none'}`;
    if (curScope === 'bot' && curBot === null) return;
    if (untrack(() => buffers.has(key) || dirtyKeys.get(key) === true)) return;
    const epoch = ++loadEpoch;
    const params = curBot ? { scope: curScope, bot_id: curBot } : { scope: curScope };
    void callWorkspaceRpc<{ content?: string }>('chat.mem.get', params)
      .then((res) => {
        if (epoch === loadEpoch && !dirtyKeys.get(key) && typeof res?.content === 'string') {
          buffers.set(key, res.content);
        }
      })
      .catch(() => undefined);
  });

  function handleInput(ev: Event): void {
    buffers.set(activeKey, (ev.currentTarget as HTMLTextAreaElement).value);
    dirtyKeys.set(activeKey, true);
    statusMsg = null;
  }

  async function handleSave(): Promise<void> {
    if (isOverLimit || saving || (scope === 'bot' && effectiveBotId === null)) return;
    const targetScope = scope;
    const targetBotId = targetScope === 'bot' ? effectiveBotId : null;
    const targetKey = activeKey;
    const savedContent = activeContent;
    const epoch = ++saveEpoch;
    saving = true;
    statusMsg = null;
    try {
      if (onSave) await onSave({ scope: targetScope, botId: targetBotId, content: savedContent });
      else {
        const params = targetBotId
          ? { scope: targetScope, bot_id: targetBotId, content: savedContent }
          : { scope: targetScope, content: savedContent };
        await callWorkspaceRpc('chat.mem.set', params);
      }
      if (buffers.get(targetKey) === savedContent) dirtyKeys.set(targetKey, false);
      if (epoch === saveEpoch && activeKey === targetKey) statusMsg = t('已保存');
    } catch (err) {
      if (epoch === saveEpoch && activeKey === targetKey) {
        statusMsg = err instanceof Error ? err.message : t('保存失败');
      }
    } finally {
      if (epoch === saveEpoch) saving = false;
    }
  }

  function selectScope(next: 'global' | 'bot'): void {
    scope = next;
    statusMsg = null;
  }

  function handleProjChange(ev: Event): void {
    const val = Number((ev.currentTarget as HTMLSelectElement).value);
    const nextProj = Number.isFinite(val) && val > 0 ? val : null;
    selectedProjId = nextProj;
    const nextBots = nextProj !== null ? workspaceStore.botsByProject(nextProj) : workspaceStore.bots;
    selectedBotId = nextBots[0]?.id ?? null;
    statusMsg = null;
  }

  function handleBotChange(ev: Event): void {
    const val = Number((ev.currentTarget as HTMLSelectElement).value);
    selectedBotId = Number.isFinite(val) && val > 0 ? val : null;
    statusMsg = null;
  }
</script>

<section class="bf-mem" aria-label={t('双层记忆编辑器')} data-testid="memory-tab">
  <div class="bf-seg" role="tablist" aria-label={t('记忆层级')}>
    <button
      type="button"
      role="tab"
      class="bf-seg-b"
      class:is-active={scope === 'global'}
      aria-selected={scope === 'global'}
      data-testid="memory-scope-global"
      onclick={() => selectScope('global')}
    >
      {t('全局通用记忆')}
    </button>
    <button
      type="button"
      role="tab"
      class="bf-seg-b"
      class:is-active={scope === 'bot'}
      aria-selected={scope === 'bot'}
      data-testid="memory-scope-bot"
      onclick={() => selectScope('bot')}
    >
      {t('单 Bot 记忆')}
    </button>
  </div>

  {#if scope === 'bot'}
    <div class="bf-pick-grid">
      <label class="bf-pick">
        <span>{t('目标项目')}</span>
        <select
          class="bf-sel"
          data-testid="memory-proj-select"
          value={effectiveProjId ? String(effectiveProjId) : ''}
          onchange={handleProjChange}
        >
          {#if projects.length === 0}
            <option value="">{t('暂无可选项目')}</option>
          {:else}
            {#each projects as proj (proj.id)}
              <option value={String(proj.id)}>{proj.name}</option>
            {/each}
          {/if}
        </select>
      </label>
      <label class="bf-pick">
        <span>{t('目标 Bot')}</span>
        <select
          class="bf-sel"
          data-testid="memory-bot-select"
          value={effectiveBotId ? String(effectiveBotId) : ''}
          onchange={handleBotChange}
        >
          {#if bots.length === 0}
            <option value="">{t('暂无可选 Bot')}</option>
          {:else}
            {#each bots as bot (bot.id)}
              <option value={String(bot.id)}>{bot.name}</option>
            {/each}
          {/if}
        </select>
      </label>
    </div>
  {/if}

  <textarea
    class="bf-ed"
    class:is-over={isOverLimit}
    rows="12"
    placeholder={scope === 'global'
      ? t('全局通用记忆（上限 4000 字）…')
      : t('单 Bot 专属记忆（上限 4000 字）…')}
    aria-label={t('记忆内容编辑器')}
    data-testid="memory-textarea"
    value={activeContent}
    oninput={handleInput}
  ></textarea>

  {#if isOverLimit}
    <p class="bf-warn" role="alert" data-testid="memory-limit-warning">
      {t('已超出 {max} 字硬上限（当前 {count} 字），请精简后再保存。', {
        max: MEMORY_MAX_CHARS,
        count: charCount,
      })}
    </p>
  {/if}

  <footer class="bf-foot">
    <span class="bf-cnt" class:is-over={isOverLimit} data-testid="memory-char-count">
      {charCount} / {MEMORY_MAX_CHARS}
    </span>
    {#if statusMsg}<span class="bf-ok">{statusMsg}</span>{/if}
    <button
      type="button"
      class="bf-save"
      data-testid="memory-save-btn"
      disabled={isOverLimit || saving || (scope === 'bot' && effectiveBotId === null)}
      onclick={() => void handleSave()}
    >
      {saving ? t('保存中…') : t('保存记忆')}
    </button>
  </footer>
</section>

<style>
  .bf-mem {
    display: flex;
    flex-direction: column;
    gap: var(--space-3);
    height: 100%;
  }
  .bf-seg {
    display: grid;
    grid-template-columns: 1fr 1fr;
    gap: 4px;
    padding: 3px;
    border-radius: var(--radius-sm);
    background: var(--color-surface-elevated);
  }
  .bf-seg-b,
  .bf-save {
    border: none;
    border-radius: var(--radius-sm);
    cursor: pointer;
  }
  .bf-seg-b {
    padding: 6px 8px;
    background: transparent;
    color: var(--color-text-muted);
    font-size: 0.8rem;
  }
  .bf-seg-b.is-active {
    background: var(--color-surface-card);
    color: var(--color-text-primary);
    font-weight: 600;
  }
  .bf-pick-grid {
    display: grid;
    grid-template-columns: repeat(2, minmax(0, 1fr));
    gap: var(--space-2);
  }
  .bf-pick,
  .bf-foot {
    display: flex;
    align-items: center;
    gap: var(--space-2);
    font-size: 0.8rem;
    color: var(--color-text-secondary);
    min-width: 0;
  }
  .bf-pick > span {
    flex-shrink: 0;
    white-space: nowrap;
  }
  .bf-sel,
  .bf-ed {
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-elevated);
    color: var(--color-text-primary);
  }
  .bf-sel {
    flex: 1;
    min-width: 0;
    padding: 5px 8px;
    border-radius: var(--radius-sm);
  }
  .bf-ed {
    flex: 1;
    width: 100%;
    min-height: 180px;
    resize: none;
    padding: var(--space-3);
    border-radius: var(--radius-md);
    line-height: 1.55;
    font-size: 0.85rem;
  }
  .bf-ed.is-over {
    border-color: var(--color-danger);
  }
  .bf-warn,
  .bf-cnt,
  .bf-ok {
    font-size: 0.78rem;
  }
  .bf-warn {
    margin: 0;
    padding: var(--space-2);
    border-radius: var(--radius-sm);
    background: var(--color-danger-subtle);
    color: var(--color-danger);
  }
  .bf-cnt {
    font-family: var(--font-mono);
    color: var(--color-text-muted);
  }
  .bf-cnt.is-over {
    color: var(--color-danger);
    font-weight: 600;
  }
  .bf-ok {
    color: var(--color-success);
  }
  .bf-save {
    margin-left: auto;
    padding: 6px 14px;
    background: var(--color-accent);
    color: var(--color-text-inverse);
    font-size: 0.82rem;
  }
  .bf-save:disabled {
    opacity: 0.45;
    cursor: not-allowed;
  }
</style>
