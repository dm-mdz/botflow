<script lang="ts">
  import './vault-delegate-tab.css';
  import { untrack } from 'svelte';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { rpcClient } from '../../rpc/client';
  import { connStore } from '../../stores/conn.svelte';
  import { workspaceStore, type BotItem } from '../../stores/workspace.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import { parseGrantList, type GrantItem } from './grant-parser';

  interface Props {
    projId?: number | null;
    initialGrants?: readonly GrantItem[];
  }

  const scopeFlags = $derived([
    { bit: 1, label: t('允许代审代码与命令操作') },
    { bit: 2, label: t('允许代审外部工具调用') },
    { bit: 4, label: t('禁止代为勾选「始终允许」') },
  ] as const);

  let { projId = null, initialGrants = [] }: Props = $props();

  let delegateBotId = $state<string>('');
  let scopeMask = $state<number>(3);
  let scopeFilter = $state<string>('all');
  let grants = $state<GrantItem[]>(untrack(() => [...initialGrants]));
  let feedback = $state<string | null>(null);
  let vaultFillBusyBotId = $state<number | null>(null);
  let grantLoadEpoch = 0;

  async function handleToggleBotVaultFill(
    bot: BotItem,
    field: 'vaultFillTerm' | 'vaultFillBrowser',
    checked: boolean,
  ): Promise<void> {
    if (vaultFillBusyBotId === bot.id) return;
    vaultFillBusyBotId = bot.id;
    feedback = null;
    try {
      await workspaceStore.updateBot(bot.id, { [field]: checked });
      feedback = isEn() ? 'Autofill permission updated' : '无明文代填授权已更新';
    } catch (err) {
      feedback = err instanceof Error ? err.message : t('更新失败');
    } finally {
      vaultFillBusyBotId = null;
    }
  }

  const bots = $derived(
    projId && projId > 0 ? workspaceStore.botsByProject(projId) : workspaceStore.bots,
  );
  const filteredGrants = $derived(
    scopeFilter === 'all' ? grants : grants.filter((g) => g.scope === scopeFilter),
  );

  $effect(() => {
    const connected = connStore.status === 'connected';
    const activeProj = projId;
    if (!connected || initialGrants.length > 0) return;
    const epoch = ++grantLoadEpoch;
    void rpcClient
      .call('sec.grant.list', activeProj && activeProj > 0 ? { proj_id: activeProj } : {})
      .then((res) => {
        if (epoch === grantLoadEpoch) {
          grants = parseGrantList(res, (botId) => workspaceStore.getBot(botId)?.name);
        }
      })
      .catch(() => undefined);
  });

  function toggleBit(bit: number): void {
    scopeMask = (scopeMask & bit) !== 0 ? scopeMask & ~bit : scopeMask | bit;
  }

  async function handleSaveDelegate(): Promise<void> {
    feedback = null;
    const projNum = typeof projId === 'number' && projId > 0 ? projId : 0;
    const botNum = Number(delegateBotId || (bots[0]?.id ?? 0)) || 0;
    if (projNum <= 0 || botNum <= 0) {
      feedback = t('请先选择有效的项目与代审批 Bot');
      return;
    }
    try {
      await rpcClient.call('sec.delegate.set', {
        proj_id: projNum,
        bot_id: botNum,
        scope_mask: scopeMask,
      });
      feedback = t('代审批策略已更新');
    } catch (err) {
      feedback = err instanceof Error ? err.message : t('更新失败');
    }
  }

  async function handleRevoke(grant: GrantItem): Promise<void> {
    feedback = null;
    const idNum = Number(grant.id);
    const projNum = Number(grant.projId ?? projId ?? 0) || 0;
    const botNum = Number(grant.botId ?? 0) || 0;
    const tool = grant.toolOrCmd ?? grant.scope ?? '';
    const pattern = grant.pattern ?? grant.target ?? '';
    try {
      await rpcClient.call('sec.grant.revoke', {
        id: Number.isFinite(idNum) ? idNum : 0,
        proj_id: projNum,
        bot_id: botNum,
        tool,
        pattern,
      });
      grants = grants.filter((g) => g.id !== grant.id);
      feedback = t('已即时撤销授权');
    } catch (err) {
      feedback = err instanceof Error ? err.message : t('撤销失败');
    }
  }
</script>

<section class="bf-vault-tab" aria-label={t('代审批与授权记录')} data-testid="vault-tab">
  <div class="bf-block">
    <h3 class="bf-block-title">{t('代审批配置')}</h3>
    <label class="bf-field">
      <span>{t('代审批 Bot')}</span>
      <select class="bf-select" bind:value={delegateBotId}>
        {#if bots.length === 0}
          <option value="">{t('总监（默认）')}</option>
        {:else}
          {#each bots as bot (bot.id)}
            <option value={String(bot.id)}>{bot.name}</option>
          {/each}
        {/if}
      </select>
    </label>

    <div class="bf-mask-grid">
      {#each scopeFlags as flag (flag.bit)}
        <label class="bf-check-item">
          <input
            type="checkbox"
            checked={(scopeMask & flag.bit) !== 0}
            onchange={() => toggleBit(flag.bit)}
          />
          <span>{flag.label}</span>
        </label>
      {/each}
    </div>

    <button type="button" class="bf-primary-btn" onclick={() => void handleSaveDelegate()}>
      {t('保存代审批范围')}
    </button>
  </div>

  <div class="bf-block" data-testid="delegate-vault-fill-section">
    <h3 class="bf-block-title">
      <UiIcon name="shield" size={14} />
      {isEn() ? 'Bot Plaintext-Free Vault Autofill' : 'Bot 无明文代填授权'}
    </h3>
    <p class="bf-empty">
      {isEn()
        ? 'Core injects credentials directly into terminal/browser inputs; AI can never read plaintext passwords.'
        : '由核心直接注入目标终端/输入框，AI 永远无法读取密码明文'}
    </p>
    {#if bots.length > 0}
      <ul class="bf-grant-list">
        {#each bots as bot (bot.id)}
          <li class="bf-grant-row" data-testid="delegate-bot-fill-row-{bot.id}">
            <span class="bf-grant-target"><UiIcon name="key" size={12} /> {bot.name}</span>
            <div class="bf-mask-grid">
              <label class="bf-check-item">
                <input
                  type="checkbox"
                  checked={Boolean(bot.vaultFillTerm)}
                  disabled={vaultFillBusyBotId === bot.id}
                  data-testid="delegate-bot-fill-term-{bot.id}"
                  onchange={(ev) =>
                    void handleToggleBotVaultFill(
                      bot,
                      'vaultFillTerm',
                      (ev.currentTarget as HTMLInputElement).checked,
                    )}
                />
                <span>{isEn() ? 'Terminal autofill' : '终端代填'}</span>
              </label>
              <label class="bf-check-item">
                <input
                  type="checkbox"
                  checked={Boolean(bot.vaultFillBrowser)}
                  disabled={vaultFillBusyBotId === bot.id}
                  data-testid="delegate-bot-fill-browser-{bot.id}"
                  onchange={(ev) =>
                    void handleToggleBotVaultFill(
                      bot,
                      'vaultFillBrowser',
                      (ev.currentTarget as HTMLInputElement).checked,
                    )}
                />
                <span>{isEn() ? 'Browser autofill' : '浏览器代填'}</span>
              </label>
            </div>
          </li>
        {/each}
      </ul>
    {/if}
  </div>

  <div class="bf-block">
    <div class="bf-block-head">
      <h3 class="bf-block-title">{t('已记住授权')}</h3>
      <select class="bf-select-sm" aria-label={t('按作用域筛选')} bind:value={scopeFilter}>
        <option value="all">{t('全部作用域')}</option>
        <option value="cmd">{t('命令执行')}</option>
        <option value="file">{t('文件修改')}</option>
        <option value="browser">{t('浏览器')}</option>
      </select>
    </div>

    {#if filteredGrants.length === 0}
      <p class="bf-empty">{t('暂无已记住的永久/会话授权。')}</p>
    {:else}
      <ul class="bf-grant-list">
        {#each filteredGrants as grant (grant.id)}
          <li class="bf-grant-row">
            <div class="bf-grant-info">
              <span class="bf-grant-target">{grant.target}</span>
              <span class="bf-grant-sub">{grant.botName} · {grant.scope}</span>
            </div>
            <button
              type="button"
              class="bf-revoke-btn"
              onclick={() => void handleRevoke(grant)}
            >
              {t('撤销')}
            </button>
          </li>
        {/each}
      </ul>
    {/if}
  </div>

  {#if feedback}
    <p class="bf-feedback" role="status">{feedback}</p>
  {/if}
</section>
