<script lang="ts">
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { formatPermModeLabel } from '../../lib/model-display';
  import { hasNativeFsDialog, hostBridge } from '../../rpc/host_bridge';
  import UiIcon from '../common/UiIcon.svelte';

  interface PermModeOption {
    id: string;
    name: string;
  }

  interface Props {
    role: string;
    permMode: string;
    botWorkDir: string;
    botWorkDirExists: boolean | null;
    extraDirs: string[];
    vendorPermModes: readonly PermModeOption[];
    supportsExtraDirs: boolean;
    isLocalDevice: boolean;
    vaultFillTerm?: boolean;
    vaultFillBrowser?: boolean;
  }

  let {
    role = $bindable(''),
    permMode = $bindable('default'),
    botWorkDir = $bindable(''),
    botWorkDirExists = $bindable<boolean | null>(null),
    extraDirs = $bindable<string[]>([]),
    vendorPermModes,
    supportsExtraDirs,
    isLocalDevice,
    vaultFillTerm = $bindable(false),
    vaultFillBrowser = $bindable(false),
  }: Props = $props();

  let extraDirInput = $state('');
  let workDirInputEl = $state<HTMLInputElement | null>(null);
  let extraDirInputEl = $state<HTMLInputElement | null>(null);
  let fsHint = $state<string | null>(null);

  function addExtraDir(): void {
    const trimmed = extraDirInput.trim();
    if (!trimmed || extraDirs.includes(trimmed) || extraDirs.length >= 8) return;
    extraDirs = [...extraDirs, trimmed];
    extraDirInput = '';
  }

  async function pickExtraDir(): Promise<void> {
    if (extraDirs.length >= 8) return;
    if (!hasNativeFsDialog()) {
      fsHint = t('iPad 控制端无本机目录选择框，请直接输入主电脑路径');
      extraDirInputEl?.focus();
      return;
    }
    fsHint = null;
    const picked = await hostBridge.openDirDialog({ title: '选择附加工作目录' });
    if (picked && !extraDirs.includes(picked)) {
      extraDirs = [...extraDirs, picked];
    }
  }

  async function pickBotWorkDir(): Promise<void> {
    if (!hasNativeFsDialog()) {
      fsHint = t('iPad 控制端无本机目录选择框，请直接输入主电脑路径');
      workDirInputEl?.focus();
      return;
    }
    fsHint = null;
    const picked = await hostBridge.openDirDialog({ title: t('独立工作目录') });
    if (picked) {
      botWorkDir = picked;
      botWorkDirExists = null;
    }
  }
</script>

<details class="bf-bm-adv" data-testid="bot-advanced-details">
  <summary>高级配置（岗位 / 权限 / 附加目录）</summary>
  <div class="bf-bm-adv-body">
    <label class="bf-mf-field">
      <span>岗位职责</span>
      <input
        type="text"
        class="bf-mf-in"
        data-testid="bot-role-input"
        placeholder="例如：架构师 / 编导 / 测试"
        bind:value={role}
      />
    </label>
    <label class="bf-mf-field">
      <span>执行权限模式</span>
      <select class="bf-mf-in" data-testid="bot-perm-select" bind:value={permMode}>
        {#each vendorPermModes as pm (pm.id)}
          <option value={pm.id}>{formatPermModeLabel(pm.name, pm.id)}</option>
        {/each}
      </select>
    </label>
    <div class="bf-mf-field" data-testid="bot-work-dir-section">
      <span>{t('独立工作目录（Worktree，留空继承项目目录）')}</span>
      <div class="bf-mf-row">
        <input
          bind:this={workDirInputEl}
          type="text"
          class="bf-mf-in bf-mf-grow"
          data-testid="bot-work-dir-input"
          placeholder={t('留空继承项目目录')}
          bind:value={botWorkDir}
          oninput={() => (botWorkDirExists = null)}
        />
        {#if isLocalDevice}
          <button
            type="button"
            class="bf-mf-sec"
            data-testid="bot-work-dir-browse"
            onclick={() => void pickBotWorkDir()}
          >
            {t('浏览')}
          </button>
        {/if}
        {#if botWorkDir.trim()}
          <button
            type="button"
            class="bf-mf-sec"
            data-testid="bot-work-dir-clear"
            onclick={() => {
              botWorkDir = '';
              botWorkDirExists = null;
            }}
          >
            {t('清空')}
          </button>
        {/if}
      </div>
      {#if botWorkDir.trim() && botWorkDirExists !== null}
        <span
          class={botWorkDirExists ? 'bf-mf-hint' : 'bf-mf-err'}
          data-testid="bot-work-dir-status"
        >
          {botWorkDirExists ? t('路径有效') : t('路径不存在')}
        </span>
      {/if}
    </div>
    {#if supportsExtraDirs}
      <div class="bf-mf-field" data-testid="extra-dirs-section">
        <span>附加工作目录（最多 8 个）</span>
        <div class="bf-mf-row">
          <input
            bind:this={extraDirInputEl}
            type="text"
            class="bf-mf-in bf-mf-grow"
            data-testid="extra-dir-input"
            placeholder="输入附加目录绝对路径"
            bind:value={extraDirInput}
          />
          <button type="button" class="bf-mf-sec" onclick={addExtraDir}>添加</button>
          <button type="button" class="bf-mf-sec" data-testid="extra-dir-browse" onclick={() => void pickExtraDir()}>浏览</button>
        </div>
        {#if extraDirs.length > 0}
          <div class="bf-bm-dirs">
            {#each extraDirs as dir (dir)}
              <div class="bf-bm-dir-row">
                <span class="bf-bm-dir-path">{dir}</span>
                <button
                  type="button"
                  class="bf-bm-dir-rm"
                  aria-label="移除目录"
                  onclick={() => (extraDirs = extraDirs.filter((d) => d !== dir))}
                >
                  ×
                </button>
              </div>
            {/each}
          </div>
        {/if}
      </div>
    {/if}
    <div class="bf-mf-field" data-testid="bot-modal-vault-fill-section">
      <span>
        <UiIcon name="shield" size={13} />
        {isEn() ? 'Plaintext-Free Vault Autofill' : '无明文代填授权'}
      </span>
      <div class="bf-mf-row">
        <label class="bf-mf-chk">
          <input
            type="checkbox"
            data-testid="bot-vault-fill-term-toggle"
            bind:checked={vaultFillTerm}
          />
          <span><UiIcon name="key" size={12} /> {isEn() ? 'Terminal autofill' : '终端代填'}</span>
        </label>
        <label class="bf-mf-chk">
          <input
            type="checkbox"
            data-testid="bot-vault-fill-browser-toggle"
            bind:checked={vaultFillBrowser}
          />
          <span><UiIcon name="key" size={12} /> {isEn() ? 'Browser autofill' : '浏览器代填'}</span>
        </label>
      </div>
      <span class="bf-mf-hint">
        {isEn()
          ? 'Core injects credentials directly into terminal/browser inputs; AI can never read plaintext passwords.'
          : '由核心直接注入目标终端/输入框，AI 永远无法读取密码明文'}
      </span>
    </div>
    {#if fsHint}
      <p class="bf-mf-hint" role="status" data-testid="bot-dir-fs-hint">{fsHint}</p>
    {/if}
  </div>
</details>
