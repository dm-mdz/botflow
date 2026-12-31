<script lang="ts">
  import './tools_shared.css';
  import { t } from '../../../lib/i18n/index.svelte';
  import type { BotItem, ProjectItem } from '../../../bindings/workspace.svelte';
  import { parseImportedSkill, type SkillItem } from './tools_data';

  interface Props {
    projects: readonly ProjectItem[];
    bots: readonly BotItem[];
    selectedProjId: string | 'all';
    selectedScope: string;
    skills: readonly SkillItem[];
    onChangeProj: (projId: string | 'all') => void;
    onChangeScope: (scope: string) => void;
    onUpdateSkills: (next: SkillItem[]) => void;
  }

  let {
    projects,
    bots,
    selectedProjId,
    selectedScope,
    skills,
    onChangeProj,
    onChangeScope,
    onUpdateSkills,
  }: Props = $props();

  let addingSkill = $state(false);
  let skillName = $state('');
  let skillSummary = $state('');
  let notice = $state<string | null>(null);
  let fileInputEl = $state<HTMLInputElement | null>(null);
  let skillNameInputEl = $state<HTMLInputElement | null>(null);

  const visibleSkills = $derived(
    skills.filter((s) => {
      const projMatch =
        selectedProjId === 'all' || s.projId === 'all' || s.projId === selectedProjId;
      const scopeMatch = selectedScope === 'all' || s.scope === 'all' || s.scope === selectedScope;
      return projMatch && scopeMatch;
    }),
  );

  function addCustomSkill(): void {
    const name = skillName.trim();
    if (!name) {
      notice = t('请输入技能名称');
      skillNameInputEl?.focus();
      return;
    }
    const summary = skillSummary.trim() || t('自定义技能规则');
    onUpdateSkills([
      {
        id: `skill-${Date.now()}`,
        name,
        kind: 'workflow',
        summary,
        projId: selectedProjId,
        scope: selectedScope,
        enabled: true,
      },
      ...skills,
    ]);
    skillName = '';
    skillSummary = '';
    addingSkill = false;
    notice = t('已添加技能「{name}」。', { name });
  }

  async function handleImportFile(ev: Event): Promise<void> {
    const input = ev.currentTarget as HTMLInputElement;
    const file = input.files?.[0];
    if (!file) return;
    const item = parseImportedSkill(file.name, await file.text(), selectedProjId, selectedScope);
    onUpdateSkills([item, ...skills]);
    notice = `已导入技能「${item.name}」。`;
    input.value = '';
  }

  function toggleSkill(id: string): void {
    onUpdateSkills(skills.map((s) => (s.id === id ? { ...s, enabled: !s.enabled } : s)));
  }

  function assignSkill(id: string, scope: string): void {
    onUpdateSkills(skills.map((s) => (s.id === id ? { ...s, scope } : s)));
  }

  function removeSkill(id: string): void {
    onUpdateSkills(skills.filter((s) => s.id !== id));
  }
</script>

<div class="bf-tools-sub" data-testid="tools-skills-pane">
  <header class="bf-tools-head">
    <div>
      <h2 class="bf-tools-h1">{t('技能')}</h2>
      <p class="bf-tools-desc">{t('按项目或岗位 Bot 挂载技能，精准隔离职责并避免无关上下文污染。')}</p>
    </div>
    <div class="bf-tools-row">
      <button
        type="button"
        class="bf-tools-btn is-primary"
        data-testid="tools-add-skill-btn"
        onclick={() => (addingSkill = !addingSkill)}
      >
        {t('+ 添加技能')}
      </button>
      <button type="button" class="bf-tools-btn" onclick={() => fileInputEl?.click()}>
        {t('导入文件')}
      </button>
      <input
        bind:this={fileInputEl}
        type="file"
        accept=".json,.md,.txt"
        class="bf-tools-hidden"
        onchange={handleImportFile}
      />
    </div>
  </header>

  <div class="bf-tools-row">
    <label class="bf-tools-sel">
      <span>{t('项目')}</span>
      <select
        class="bf-tools-select"
        value={selectedProjId}
        onchange={(e) => onChangeProj((e.currentTarget as HTMLSelectElement).value)}
      >
        <option value="all">{t('全部项目')}</option>
        {#each projects as proj (proj.id)}
          <option value={String(proj.id)}>{proj.name}</option>
        {/each}
      </select>
    </label>
    <label class="bf-tools-sel">
      <span>{t('生效范围')}</span>
      <select
        class="bf-tools-select"
        value={selectedScope}
        onchange={(e) => onChangeScope((e.currentTarget as HTMLSelectElement).value)}
      >
        <option value="all">{t('全部 Bot')}</option>
        {#each bots as bot (bot.id)}
          <option value={String(bot.id)}>{bot.name}</option>
        {/each}
      </select>
    </label>
  </div>

  {#if addingSkill}
    <div class="bf-tools-form" data-testid="tools-skill-form">
      <input
        bind:this={skillNameInputEl}
        class="bf-tools-input"
        type="text"
        data-testid="tools-skill-name-input"
        placeholder={t('技能名称，例如 code-flow 研发规范')}
        bind:value={skillName}
      />
      <input
        class="bf-tools-input"
        type="text"
        placeholder={t('触发条件与规则简述')}
        bind:value={skillSummary}
      />
      <div class="bf-tools-row">
        <button type="button" class="bf-tools-btn" onclick={() => (addingSkill = false)}>
          {t('取消')}
        </button>
        <button
          type="button"
          class="bf-tools-btn is-primary"
          data-testid="tools-skill-save-btn"
          onclick={addCustomSkill}
        >
          {t('保存技能')}
        </button>
      </div>
    </div>
  {/if}

  {#if notice}
    <div class="bf-tools-notice" role="status" data-testid="tools-skill-notice">{notice}</div>
  {/if}

  {#if visibleSkills.length === 0}
    <p class="bf-skill-empty" data-testid="skills-empty-state">
      {t('暂无技能，点击上方「+ 添加技能」或导入 SKILL.md 文件。')}
    </p>
  {:else}
    <div class="bf-skill-list">
      {#each visibleSkills as skill (skill.id)}
        <div class="bf-skill-card">
          <div>
            <div class="bf-tools-row">
              <span class="bf-skill-name">{skill.name}</span>
            </div>
            <p class="bf-tools-desc">{skill.summary}</p>
          </div>
          <div class="bf-tools-row">
            <select
              class="bf-tools-select"
              aria-label={t('分配技能 {name}', { name: skill.name })}
              value={skill.scope}
              onchange={(e) => assignSkill(skill.id, (e.currentTarget as HTMLSelectElement).value)}
            >
              <option value="all">{t('全部 Bot')}</option>
              {#each bots as bot (bot.id)}
                <option value={String(bot.id)}>{bot.name}</option>
              {/each}
            </select>
            <button
              type="button"
              class="bf-tools-btn"
              class:is-on={skill.enabled}
              onclick={() => toggleSkill(skill.id)}
            >
              {skill.enabled ? t('已启用') : t('已停用')}
            </button>
            <button
              type="button"
              class="bf-tools-btn is-danger"
              onclick={() => removeSkill(skill.id)}
            >
              {t('移除')}
            </button>
          </div>
        </div>
      {/each}
    </div>
  {/if}
</div>

<style>
  .bf-skill-list {
    display: flex;
    flex-direction: column;
    gap: var(--space-2);
  }
  .bf-skill-empty {
    margin: 0;
    padding: var(--space-4);
    border-radius: var(--radius-md);
    border: 1px dashed var(--color-border-subtle);
    background: var(--color-surface-card);
    color: var(--color-text-muted);
    font-size: 0.8rem;
    text-align: center;
  }
  .bf-skill-card {
    padding: var(--space-3) var(--space-4);
    border-radius: var(--radius-md);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-subtle);
    display: flex;
    justify-content: space-between;
    align-items: center;
    gap: var(--space-3);
    flex-wrap: wrap;
  }
  .bf-skill-name {
    font-weight: 600;
    font-size: 0.88rem;
  }
</style>
