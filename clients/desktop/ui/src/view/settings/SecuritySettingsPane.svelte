<script lang="ts">
  import './bot-budget-env.css';
  import './settings-shared.css';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { isControlOnlyHost } from '../../rpc/host_bridge';
  import { workspaceStore } from '../../stores/workspace.svelte';
  import BrowserAclCard from './BrowserAclCard.svelte';

  interface Props {
    projId?: number | null;
  }

  let { projId = null }: Props = $props();
  let envProjId = $state<number>(0);

  const controlOnly = $derived(isControlOnlyHost());
  const activeProj = $derived.by(() => {
    const targetId = envProjId > 0 ? envProjId : projId;
    if (targetId && targetId > 0) {
      return workspaceStore.getProject(targetId) ?? workspaceStore.projects[0] ?? null;
    }
    return workspaceStore.projects[0] ?? null;
  });
</script>

<div class="bf-st-stack bf-budget-env" data-testid="settings-security-pane">
  <div class="bf-subtab" data-testid="bot-env-subtab">
    {#if controlOnly}
      <section class="bf-card" data-testid="security-control-only-card">
        <strong>{isEn() ? 'Control-only Transport Security' : '纯控制端传输安全'}</strong>
        <p class="bf-st-sub">
          {isEn()
            ? 'TLS SPKI pinning + Ed25519 signature verification enabled (tablet control-only clients cannot be remotely taken over)'
            : '传输层 TLS SPKI 锁定 + Ed25519 验签已启用（平板控制端不可被远端接管）'}
        </p>
      </section>
    {/if}

    <section class="bf-card" data-testid="security-workspace-card">
      <strong>
        {controlOnly
          ? isEn()
            ? 'Primary Computer Workspace Path (Read-only)'
            : '主电脑工作区路径（只读）'
          : t('工作区目录')}
      </strong>
      <div class="bf-row">
        <span>{activeProj?.name ?? t('当前未选择项目')}</span>
        <span class="bf-mono">{activeProj?.workspacePath || t('本地默认工作目录')}</span>
      </div>
    </section>

    {#if !controlOnly}
      <BrowserAclCard {projId} onProjectChange={(pid) => (envProjId = pid)} />
    {/if}
  </div>
</div>
