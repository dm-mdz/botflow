<script lang="ts">
  import './bot_budget_env.css';
  import './settings_shared.css';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { getHostPlatform, hostBridge, isControlOnlyHost, readWindowBfHost } from '../../../app/host_platform_adapter';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import BrowserAclCard from './BrowserAclCard.svelte';

  interface Props {
    projId?: number | null;
  }

  let { projId = null }: Props = $props();
  let envProjId = $state<number>(0);

  const controlOnly = $derived(isControlOnlyHost());
  const isPhoneControlHost = $derived.by(() => {
    const ff = String(readWindowBfHost()?.formFactor ?? hostBridge.formFactor ?? '').trim().toLowerCase();
    if (ff === 'phone' || ff === 'tablet') return ff === 'phone';
    const plat = getHostPlatform();
    return plat === 'ios' || plat === 'android' || plat === 'harmonyos';
  });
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
      <section class="bf-card" data-testid="security-control-only-card" data-control-form={isPhoneControlHost ? 'phone' : 'tablet'}>
        <h4 class="bf-st-card-title">
          {isPhoneControlHost
            ? isEn() ? 'Phone Control-only Transport Security' : '手机控制端传输安全'
            : isEn() ? 'Tablet Control-only Transport Security' : '平板控制端传输安全'}
        </h4>
        <p class="bf-st-sub">
          {isEn()
            ? 'TLS SPKI pinning & Ed25519 verification active. Mobile control-only clients cannot be remotely taken over.'
            : '已启用 TLS SPKI 锁定与 Ed25519 验签，移动控制端不支持远端接管'}
        </p>
      </section>
    {/if}

    <section class="bf-card" data-testid="security-workspace-card">
      <h4 class="bf-st-card-title">
        {controlOnly
          ? isEn()
            ? 'Primary Computer Workspace Path (Read-only)'
            : '主电脑工作区路径（只读）'
          : t('工作区目录')}
      </h4>
      <div class="bf-row">
        <span>{activeProj?.name ?? t('当前未选择项目')}</span>
        <span class="bf-mono bf-sec-path" data-testid="security-workspace-path">{activeProj?.workspacePath || t('本地默认工作目录')}</span>
      </div>
    </section>

    {#if !controlOnly}
      <BrowserAclCard {projId} onProjectChange={(pid) => (envProjId = pid)} />
    {/if}
  </div>
</div>
