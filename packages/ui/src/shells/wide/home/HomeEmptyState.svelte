<script lang="ts">
  import appIconUrl from '../../../assets/app-icon.png';
  import { isEn, t } from '../../../lib/i18n/index.svelte';

  interface Props {
    controlOnly: boolean;
    unpairedControlOnly: boolean;
    onCreateProject: () => void;
    onOpenImport: () => void;
    onOpenPairGuide?: () => void;
  }

  let {
    controlOnly,
    unpairedControlOnly,
    onCreateProject,
    onOpenImport,
    onOpenPairGuide,
  }: Props = $props();
</script>

{#if unpairedControlOnly}
  <div class="bf-empty-card bf-empty-card-control" data-testid="home-control-only-empty">
    <img src={appIconUrl} alt="BotFlow" class="bf-empty-mascot" />
    <div class="bf-empty-title">
      {isEn() ? 'Not connected to your primary computer yet' : '尚未连接主电脑'}
    </div>
    <div class="bf-empty-sub">
      {isEn()
        ? 'Connect to BotFlow on your primary desktop computer to sync your projects, Bot teams, and live chats.'
        : '连接同一局域网下的 BotFlow 主电脑后，您的项目、Bot 团队与会话将自动同步到这里。'}
    </div>
    {#if onOpenPairGuide}
      <div class="bf-empty-actions">
        <button
          type="button"
          class="bf-primary-btn"
          data-testid="home-control-only-connect-btn"
          onclick={() => onOpenPairGuide?.()}
        >
          {isEn() ? 'Connect Primary Computer' : '连接主电脑'}
        </button>
      </div>
    {/if}
  </div>
{:else}
  <div class="bf-empty-card" data-testid="home-empty-card">
    <div class="bf-empty-title">
      {controlOnly
        ? isEn()
          ? 'No projects yet — create your first project'
          : '还没有项目，先创建一个项目'
        : t('还没有项目，先创建一个项目或导入旧版 BotFlow 数据')}
    </div>
    <div class="bf-empty-sub">
      {controlOnly
        ? isEn()
          ? 'Create a project to add Bot teams, assign tasks, and collaborate with your primary computer.'
          : '创建项目后即可添加专属 Bot 团队、分配任务并与主电脑实时协作。'
        : t('创建项目后即可添加专属 Bot 团队、分配任务、开启内嵌终端与浏览器。')}
    </div>
    <div class="bf-empty-actions">
      <button
        type="button"
        class="bf-primary-btn"
        data-testid="home-create-first-project-btn"
        onclick={onCreateProject}
      >
        {t('+ 新建第一个项目')}
      </button>
      {#if !controlOnly}
        <button
          type="button"
          class="bf-ghost-btn"
          data-testid="home-import-legacy-btn"
          onclick={onOpenImport}
        >
          {t('导入旧版数据')}
        </button>
      {/if}
    </div>
  </div>
{/if}
