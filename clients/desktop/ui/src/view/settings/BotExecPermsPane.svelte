<script lang="ts">
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { workspaceStore, type BotItem } from '../../stores/workspace.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import BotModelSubTab from './BotModelSubTab.svelte';

  interface Props {
    projId?: number | null;
  }

  let { projId = null }: Props = $props();
  let pickedProjId = $state<number | null>(null);

  const activeProjects = $derived(workspaceStore.projects.filter((p) => !p.archived));
  let vaultFillBusyBotId = $state<number | null>(null);
  let vaultFillErr = $state<string | null>(null);

  $effect(() => {
    pickedProjId = projId ?? null;
  });

  const selectedProjId = $derived.by<number | null>(() => {
    if (pickedProjId && pickedProjId > 0) {
      if (activeProjects.length === 0 || activeProjects.some((p) => p.id === pickedProjId)) {
        return pickedProjId;
      }
    }
    if (projId && projId > 0) {
      if (activeProjects.length === 0 || activeProjects.some((p) => p.id === projId)) {
        return projId;
      }
    }
    return activeProjects[0]?.id ?? workspaceStore.projects[0]?.id ?? null;
  });

  function handleProjSelect(ev: Event): void {
    const val = Number((ev.currentTarget as HTMLSelectElement).value);
    pickedProjId = Number.isSafeInteger(val) && val > 0 ? val : null;
  }

  const projBots = $derived(
    selectedProjId && selectedProjId > 0
      ? workspaceStore.botsByProject(selectedProjId)
      : workspaceStore.bots.filter((b) => !b.retiredMs),
  );

  async function toggleBotVaultFill(
    bot: BotItem,
    field: 'vaultFillTerm' | 'vaultFillBrowser',
    checked: boolean,
  ): Promise<void> {
    if (vaultFillBusyBotId === bot.id) return;
    vaultFillBusyBotId = bot.id;
    vaultFillErr = null;
    try {
      await workspaceStore.updateBot(bot.id, { [field]: checked });
    } catch (err) {
      vaultFillErr =
        err instanceof Error
          ? err.message
          : (isEn() ? 'Failed to update autofill permission' : '更新无明文代填授权失败');
    } finally {
      vaultFillBusyBotId = null;
    }
  }
</script>

<div class="bf-bep" data-testid="settings-bot-exec-perms">
  <div class="bf-bep-bar">
    <div class="bf-bep-head">
      <strong class="bf-bep-title">{t('Bot 模型与权限')}</strong>
      <span class="bf-bep-sub">{t('配置各 Bot 默认模型、执行权限及选择器可见模型')}</span>
    </div>

    <select
      class="bf-proj-sel"
      aria-label={t('选择项目')}
      data-testid="bot-rules-proj-select"
      value={selectedProjId ? String(selectedProjId) : ''}
      onchange={handleProjSelect}
    >
      {#if activeProjects.length > 0}
        {#each activeProjects as proj (proj.id)}
          <option value={String(proj.id)}>{proj.name}</option>
        {/each}
      {:else if selectedProjId}
        <option value={String(selectedProjId)}>{t('项目 #{id}', { id: selectedProjId })}</option>
      {:else}
        <option value="">{t('当前未选择项目')}</option>
      {/if}
    </select>
  </div>

  <div class="bf-panel">
    <BotModelSubTab projId={selectedProjId} />
  </div>

  {#if projBots.length > 0}
    <section class="bf-bep-vault" data-testid="bot-exec-vault-fill-section">
      <div class="bf-bep-head">
        <strong class="bf-bep-title">
          <UiIcon name="shield" size={14} />
          {isEn() ? 'Bot Plaintext-Free Vault Autofill' : 'Bot 无明文代填授权'}
        </strong>
        <span class="bf-bep-sub">
          {isEn()
            ? 'Core injects credentials directly into terminal/browser inputs; AI can never read plaintext passwords.'
            : '由核心直接注入目标终端/输入框，AI 永远无法读取密码明文'}
        </span>
      </div>
      {#if vaultFillErr}
        <p class="bf-bep-err" role="alert">{vaultFillErr}</p>
      {/if}
      <div class="bf-bep-vault-list">
        {#each projBots as bot (bot.id)}
          <div class="bf-bep-vault-row" data-testid="bot-exec-vault-row-{bot.id}">
            <span class="bf-bep-vault-name"><UiIcon name="key" size={12} /> {bot.name}</span>
            <div class="bf-bep-vault-toggles">
              <label class="bf-bep-chk">
                <input
                  type="checkbox"
                  checked={Boolean(bot.vaultFillTerm)}
                  disabled={vaultFillBusyBotId === bot.id}
                  data-bot-id={bot.id}
                  data-testid={projBots.length === 1
                    ? 'bot-vault-fill-term-toggle'
                    : `bot-vault-fill-term-toggle-${bot.id}`}
                  onchange={(ev) =>
                    void toggleBotVaultFill(
                      bot,
                      'vaultFillTerm',
                      (ev.currentTarget as HTMLInputElement).checked,
                    )}
                />
                <span>{isEn() ? 'Terminal autofill' : '终端代填'}</span>
              </label>
              <label class="bf-bep-chk">
                <input
                  type="checkbox"
                  checked={Boolean(bot.vaultFillBrowser)}
                  disabled={vaultFillBusyBotId === bot.id}
                  data-bot-id={bot.id}
                  data-testid={projBots.length === 1
                    ? 'bot-vault-fill-browser-toggle'
                    : `bot-vault-fill-browser-toggle-${bot.id}`}
                  onchange={(ev) =>
                    void toggleBotVaultFill(
                      bot,
                      'vaultFillBrowser',
                      (ev.currentTarget as HTMLInputElement).checked,
                    )}
                />
                <span>{isEn() ? 'Browser autofill' : '浏览器代填'}</span>
              </label>
            </div>
          </div>
        {/each}
      </div>
    </section>
  {/if}
</div>

<style>
  .bf-bep {
    display: flex;
    flex-direction: column;
    gap: var(--space-3);
  }
  .bf-bep-vault {
    padding: var(--space-3);
    border-radius: var(--radius-md);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-card);
    display: flex;
    flex-direction: column;
    gap: 8px;
  }
  .bf-bep-vault-list { display: flex; flex-direction: column; gap: 6px; }
  .bf-bep-vault-row { display: flex; align-items: center; justify-content: space-between; gap: 10px; flex-wrap: wrap; font-size: 0.78rem; }
  .bf-bep-vault-name { display: inline-flex; align-items: center; gap: 5px; font-weight: 600; color: var(--color-text-primary); }
  .bf-bep-vault-toggles { display: inline-flex; align-items: center; gap: 12px; }
  .bf-bep-chk { display: inline-flex; align-items: center; gap: 5px; cursor: pointer; color: var(--color-text-secondary); }
  .bf-bep-err { margin: 0; font-size: 0.74rem; color: var(--color-danger); }
  .bf-bep-bar {
    display: flex;
    align-items: center;
    justify-content: space-between;
    gap: var(--space-2);
    flex-wrap: wrap;
  }
  .bf-bep-head {
    display: flex;
    flex-direction: column;
    gap: 2px;
    min-width: 0;
  }
  .bf-bep-title {
    font-size: 0.88rem;
    font-weight: 600;
    color: var(--color-text-primary);
  }
  .bf-bep-sub {
    font-size: 0.74rem;
    color: var(--color-text-muted);
  }
  .bf-proj-sel {
    padding: 5px 10px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-card);
    color: var(--color-text-primary);
    font-size: 0.78rem;
    max-width: 220px;
  }
  .bf-panel {
    display: flex;
    flex-direction: column;
  }
</style>
