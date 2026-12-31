<script lang="ts">
  import './tools_shared.css';
  import { t } from '../../../lib/i18n/index.svelte';
  import type { BotItem, ProjectItem } from '../../../bindings/workspace.svelte';
  import type { PromptMode, PromptTemplateItem } from './tools_data';

  interface Props {
    projects: readonly ProjectItem[];
    bots: readonly BotItem[];
    selectedProjId: string | 'all';
    selectedScope: string;
    prompts: readonly PromptTemplateItem[];
    onChangeProj: (projId: string | 'all') => void;
    onChangeScope: (scope: string) => void;
    onUpdatePrompts: (next: PromptTemplateItem[]) => void;
  }

  let {
    projects,
    bots,
    selectedProjId,
    selectedScope,
    prompts,
    onChangeProj,
    onChangeScope,
    onUpdatePrompts,
  }: Props = $props();

  let editorOpen = $state(false);
  let editingId = $state<string | null>(null);
  let titleInput = $state('');
  let categoryInput = $state('通用指令');
  let contentInput = $state('');
  let systemAppendInput = $state(false);

  const visiblePrompts = $derived(
    prompts.filter((p) => {
      const projMatch =
        selectedProjId === 'all' || p.projId === 'all' || p.projId === selectedProjId;
      const scopeMatch = selectedScope === 'all' || p.scope === 'all' || p.scope === selectedScope;
      return projMatch && scopeMatch;
    }),
  );

  function openCreate(): void {
    editingId = null;
    titleInput = '';
    categoryInput = '通用指令';
    contentInput = '';
    systemAppendInput = false;
    editorOpen = true;
  }

  function openEdit(item: PromptTemplateItem): void {
    editingId = item.id;
    titleInput = item.title;
    categoryInput = item.category;
    contentInput = item.content;
    systemAppendInput = item.mode === 'system_append';
    editorOpen = true;
  }

  function savePrompt(): void {
    const title = titleInput.trim();
    const content = contentInput.trim();
    if (!title || !content) return;
    const mode: PromptMode = systemAppendInput ? 'system_append' : 'slash_template';
    if (editingId) {
      onUpdatePrompts(
        prompts.map((p) =>
          p.id === editingId
            ? { ...p, title, category: categoryInput.trim() || '通用指令', content, mode }
            : p,
        ),
      );
    } else {
      onUpdatePrompts([
        {
          id: `prompt-${Date.now()}`,
          title,
          category: categoryInput.trim() || '通用指令',
          content,
          mode,
          enabled: true,
          projId: selectedProjId,
          scope: selectedScope,
        },
        ...prompts,
      ]);
    }
    editorOpen = false;
    editingId = null;
  }

  function assignPrompt(id: string, scope: string): void {
    onUpdatePrompts(prompts.map((p) => (p.id === id ? { ...p, scope } : p)));
  }

  function deletePrompt(id: string): void {
    onUpdatePrompts(prompts.filter((p) => p.id !== id));
  }
</script>

<div class="bf-tools-sub" data-testid="tools-prompts-pane">
  <header class="bf-tools-head">
    <div>
      <h2 class="bf-tools-h1">提示词</h2>
      <p class="bf-tools-desc">沉淀团队高频系统指令与验收模板，按项目或指定 Bot 一键分配。</p>
    </div>
    <button type="button" class="bf-tools-btn is-primary" onclick={openCreate}>+ 新建提示词</button>
  </header>

  <div class="bf-tools-row">
    <label class="bf-tools-sel">
      <span>项目</span>
      <select
        class="bf-tools-select"
        value={selectedProjId}
        onchange={(e) => onChangeProj((e.currentTarget as HTMLSelectElement).value)}
      >
        <option value="all">全部项目</option>
        {#each projects as proj (proj.id)}
          <option value={String(proj.id)}>{proj.name}</option>
        {/each}
      </select>
    </label>
    <label class="bf-tools-sel">
      <span>生效范围</span>
      <select
        class="bf-tools-select"
        value={selectedScope}
        onchange={(e) => onChangeScope((e.currentTarget as HTMLSelectElement).value)}
      >
        <option value="all">项目所有 Bot</option>
        {#each bots as bot (bot.id)}
          <option value={String(bot.id)}>{bot.name}</option>
        {/each}
      </select>
    </label>
  </div>

  {#if editorOpen}
    <div class="bf-tools-form" data-testid="prompt-editor-form">
      <div class="bf-tools-row">
        <input
          class="bf-tools-input bf-grow"
          type="text"
          placeholder="提示词标题"
          bind:value={titleInput}
        />
        <input
          class="bf-tools-input"
          type="text"
          placeholder="分类标签"
          bind:value={categoryInput}
        />
      </div>
      <textarea
        class="bf-tools-textarea"
        rows="4"
        placeholder="输入系统提示词正文…"
        bind:value={contentInput}
      ></textarea>
      <label class="bf-tools-row" data-testid="prompt-mode-system-label">
        <input
          type="checkbox"
          data-testid="prompt-mode-system-checkbox"
          bind:checked={systemAppendInput}
        />
        <span>{t('作为 Bot 常驻系统指令')}</span>
      </label>
      <div class="bf-tools-row">
        <button type="button" class="bf-tools-btn" onclick={() => (editorOpen = false)}>
          取消
        </button>
        <button type="button" class="bf-tools-btn is-primary" onclick={savePrompt}>
          {editingId ? '保存修改' : '创建提示词'}
        </button>
      </div>
    </div>
  {/if}

  <div class="bf-prompt-list">
    {#each visiblePrompts as item (item.id)}
      <article class="bf-tools-card bf-prompt-card" data-testid="prompt-card-{item.id}">
        <div class="bf-prompt-top">
          <div class="bf-prompt-title-grp">
            <span class="bf-card-title" title={item.title}>{item.title}</span>
            <span class="bf-tools-tag">{item.category}</span>
            <span class="bf-tools-tag" data-testid="prompt-mode-tag-{item.id}">
              {item.mode === 'system_append' ? t('常驻系统指令') : t('斜杠模板')}
            </span>
          </div>
          <div class="bf-prompt-acts">
            <select
              class="bf-tools-select bf-prompt-scope"
              aria-label="分配提示词 {item.title}"
              value={item.scope}
              onchange={(e) => assignPrompt(item.id, (e.currentTarget as HTMLSelectElement).value)}
            >
              <option value="all">项目所有 Bot</option>
              {#each bots as bot (bot.id)}
                <option value={String(bot.id)}>{bot.name}</option>
              {/each}
            </select>
            <button type="button" class="bf-tools-btn" onclick={() => openEdit(item)}>编辑</button>
            <button
              type="button"
              class="bf-tools-btn is-danger"
              onclick={() => deletePrompt(item.id)}
            >
              删除
            </button>
          </div>
        </div>
        <p class="bf-card-body" title={item.content}>{item.content}</p>
      </article>
    {/each}
  </div>
</div>

<style>
  .bf-grow {
    flex: 1;
    min-width: 160px;
  }
  .bf-prompt-list {
    display: flex;
    flex-direction: column;
    gap: var(--space-2);
  }
  .bf-prompt-card {
    padding: var(--space-3) var(--space-4);
    gap: 6px;
    overflow: hidden;
  }
  .bf-prompt-top {
    display: flex;
    align-items: center;
    justify-content: space-between;
    flex-wrap: wrap;
    row-gap: 6px;
    gap: var(--space-2);
    min-width: 0;
  }
  .bf-prompt-title-grp {
    display: inline-flex;
    align-items: center;
    gap: 6px;
    min-width: 120px;
    flex: 1 1 140px;
    max-width: 100%;
  }
  .bf-prompt-title-grp .bf-tools-tag {
    white-space: nowrap;
    flex-shrink: 0;
  }
  .bf-card-title {
    font-weight: 600;
    font-size: 0.86rem;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
  .bf-prompt-acts {
    display: inline-flex;
    align-items: center;
    flex-wrap: wrap;
    gap: 6px;
    max-width: 100%;
    flex-shrink: 0;
  }
  .bf-prompt-scope {
    max-width: 132px;
    min-width: 0;
  }
  .bf-card-body {
    margin: 0;
    font-size: 0.78rem;
    color: var(--color-text-secondary);
    line-height: 1.45;
    display: -webkit-box;
    -webkit-line-clamp: 2;
    line-clamp: 2;
    -webkit-box-orient: vertical;
    overflow: hidden;
  }
</style>
