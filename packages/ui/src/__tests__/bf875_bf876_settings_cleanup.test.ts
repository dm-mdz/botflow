import { cleanup, render, screen } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { connStore } from '../bindings/conn.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { vaultStore } from '../bindings/vault.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import BotExecPermsPane from '../components/settings/settings/BotExecPermsPane.svelte';
import ClientDiagCard from '../components/settings/settings/ClientDiagCard.svelte';
import ClusterPrimaryDevicesCard from '../components/settings/settings/ClusterPrimaryDevicesCard.svelte';
import PrefsSettingsPane from '../components/settings/settings/PrefsSettingsPane.svelte';
import ProxyConfigCard from '../components/settings/settings/ProxyConfigCard.svelte';
import SecuritySettingsPane from '../components/settings/settings/SecuritySettingsPane.svelte';
import StorageLocalCards from '../components/settings/settings/StorageLocalCards.svelte';
import StorageSyncSubTab from '../components/settings/settings/StorageSyncSubTab.svelte';
import VaultSettingsPane from '../components/settings/settings/VaultSettingsPane.svelte';
import VoiceAsrSettingsCard from '../components/settings/settings/VoiceAsrSettingsCard.svelte';
import PluginManageCard from '../components/settings/plugins/PluginManageCard.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

async function readUiText(relPath: string): Promise<string> {
  const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
    readFileSync: (p: string, enc: 'utf8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf8');
}

describe('BF-875 & P0 BF-876: Settings Concise Helper Copy & Unwanted Section Removal', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    connStore.status = 'connected';
    prefsStore.setLanguage('zh-CN');
    routerStore.projId = 1;
    vaultStore.reset();
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'proj-1',
        name: 'DemoProj',
        description: '',
        workspacePath: '/tmp/demo',
        managerBotId: 11,
        archived: false,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    mockRpcTransport(async () => ({ ok: true, result: { ok: true, items: [], rules: [], policies: [] } }));
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('BF-876: removes VaultDelegateTab from VaultSettingsPane, GlobalRulesCard from PrefsSettingsPane, and RemoteDeskPolicyCard from SecuritySettingsPane', async () => {
    const vsp = render(VaultSettingsPane);
    expect(screen.getByTestId('settings-vault-pane')).toBeTruthy();
    expect(screen.getByTestId('vault-table')).toBeTruthy();
    expect(screen.queryByTestId('vsp-subtab-credentials')).toBeNull();
    expect(screen.queryByTestId('vsp-subtab-delegate')).toBeNull();
    expect(screen.queryByTestId('vault-tab')).toBeNull();
    vsp.unmount();

    const prefs = render(PrefsSettingsPane);
    expect(screen.getByTestId('settings-prefs-pane')).toBeTruthy();
    expect(screen.queryByTestId('global-rules-card')).toBeNull();
    prefs.unmount();

    const sec = render(SecuritySettingsPane, { projId: 1 });
    expect(screen.getByTestId('settings-security-pane')).toBeTruthy();
    expect(screen.getByTestId('browser-acl-fold')).toBeTruthy();
    expect(screen.queryByTestId('remote-desk-policy-card')).toBeNull();
    expect(screen.queryByTestId('remote-desk-policy-readonly-badge')).toBeNull();
    sec.unmount();

    const [vaultSrc, prefsSrc, secSrc] = await Promise.all([
      readUiText('src/components/settings/settings/VaultSettingsPane.svelte'),
      readUiText('src/components/settings/settings/PrefsSettingsPane.svelte'),
      readUiText('src/components/settings/settings/SecuritySettingsPane.svelte'),
    ]);
    expect(vaultSrc).not.toContain('VaultDelegateTab');
    expect(vaultSrc).not.toContain('vsp-subtab-delegate');
    expect(prefsSrc).not.toContain('GlobalRulesCard');
    expect(secSrc).not.toContain('RemoteDeskPolicyCard');

    // T1-FE-S1A (T1-TC-01): all 12 retired dead files physically deleted & 2 barrels cleaned
    const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
      existsSync: (p: string) => boolean;
    };
    for (const deadPath of [
      'src/components/settings/settings/GlobalRulesCard.svelte',
      'src/components/settings/settings/global_rules_helpers.ts',
      'src/components/settings/settings/global_rules_card.css',
      'src/components/settings/settings/CuaSidecarCard.svelte',
      'src/components/settings/settings/cua_sidecar_card.css',
      'src/components/workbench/workbench/RemoteDeskPolicyCard.svelte',
      'src/components/workbench/workbench/VaultDelegateTab.svelte',
      'src/components/workbench/workbench/VaultCrudSection.svelte',
      'src/components/workbench/workbench/vault_delegate_tab.css',
      'src/components/workbench/workbench/grant_parser.ts',
      'src/components/settings/settings/AgentAccountsPane.svelte',
      'src/shells/wide/sidebar/ProjectSwitcher.svelte',
      'src/shells/wide/sidebar/project_switcher.css',
    ]) {
      expect(fsMod.existsSync(deadPath), `${deadPath} must be deleted`).toBe(false);
    }
    const [settingsBarrel, workbenchBarrel] = await Promise.all([
      readUiText('src/components/settings/index.ts'),
      readUiText('src/components/workbench/index.ts'),
    ]);
    expect(settingsBarrel).not.toContain('AgentAccountsPane');
    expect(settingsBarrel).not.toContain('CuaSidecarCard');
    expect(workbenchBarrel).not.toContain('RemoteDeskPolicyCard');
    expect(workbenchBarrel).not.toContain('VaultDelegateTab');
    expect(workbenchBarrel).not.toContain('VaultCrudSection');
  });

  it('BF-875: drops redundant Theme/Language subtext and tightens helper copy across all 6 Settings tabs', () => {
    const prefs = render(PrefsSettingsPane);
    const prefsText = prefs.container.textContent ?? '';
    expect(prefsText).not.toContain('切换日间、夜间或自动跟随操作系统外观');
    expect(prefsText).not.toContain('界面文案与提示语言偏好');
    expect(prefsText).toContain('控制思考与工具卡片的默认折叠方式');
    expect(prefsText).toContain('仅影响普通通知，报错与审批始终显示');
    expect(prefsText).toContain('标记英文拼写错误');
    expect(prefsText).toContain('右下角显示桌面伙伴浮窗');
    expect(prefsText).toContain('关窗时转入后台运行');
    prefs.unmount();

    const asr = render(VoiceAsrSettingsCard);
    expect(asr.container.textContent).toContain('支持本机、局域网或云端语音转写');
    expect(asr.container.textContent).not.toContain('OpenAI 兼容语音转写接口，发送栏一键语音转文字');
    asr.unmount();

    const diag = render(ClientDiagCard);
    expect(diag.container.textContent).toContain('仅内存保留最近 200 条诊断（不写盘、无敏感正文）');
    expect(diag.container.textContent).not.toContain('便于排障时一键发给技术支持');
    diag.unmount();

    const plg = render(PluginManageCard);
    expect(plg.container.textContent).toContain('管理已安装插件的启用与授信');
    plg.unmount();

    const proxy = render(ProxyConfigCard, {
      onReload: vi.fn().mockResolvedValue(undefined),
      onFeedback: vi.fn(),
      onError: vi.fn(),
    });
    expect(proxy.container.textContent).toContain('多上游选路、模型映射与熔断容灾');
    proxy.unmount();

    // BF-1196: BotExecPermsPane omits duplicate "Bot 模型与权限" heading & redundant helper subtitle (owned by SettingsModal / subpage bar)
    const perms = render(BotExecPermsPane, { projId: 1 });
    expect(perms.container.textContent).not.toContain('Bot 模型与权限');
    expect(perms.container.textContent).not.toContain('配置 Bot 模型、执行权限与可见列表');
    expect(perms.getByTestId('bot-rules-proj-select')).toBeTruthy();
    perms.unmount();

    const vault = render(VaultSettingsPane);
    expect(vault.getByTestId('vault-lease-policy-banner').textContent?.trim()).toBe(
      '本机加密保存，永不暴露明文；批准后 30 分钟内免重申',
    );
    vault.unmount();

    const cluster = render(ClusterPrimaryDevicesCard);
    expect(cluster.container.textContent).toContain('主设备负责数据写入与跨机同步，切主不影响 Bot 绑定电脑');
    cluster.unmount();

    const localStorage = render(StorageLocalCards);
    expect(localStorage.container.textContent).toContain('更改目录后重启生效，不迁移已有文件');
    expect(localStorage.container.textContent).toContain('导出 JSON 备份，或导入备份自动去重恢复');
    localStorage.unmount();

    const sync = render(StorageSyncSubTab);
    expect(sync.container.textContent).toContain('按项目开启跨设备同步（1/1）');
    sync.unmount();
  });

  it('BF-875/BF-876: all touched Settings Svelte components remain <= 400 lines', async () => {
    const files = [
      'src/components/settings/settings/PrefsSettingsPane.svelte',
      'src/components/settings/settings/VoiceAsrSettingsCard.svelte',
      'src/components/settings/settings/VoiceAsrAdvancedSection.svelte',
      'src/components/settings/settings/VoiceHotkeySettingRow.svelte',
      'src/components/settings/settings/VoiceMicSelectorSection.svelte',
      'src/components/settings/settings/VoiceProxyHostSection.svelte',
      'src/components/settings/settings/ClientDiagCard.svelte',
      'src/components/settings/plugins/PluginManageCard.svelte',
      'src/components/settings/settings/ProxyConfigCard.svelte',
      'src/components/settings/settings/HarnessInstallCard.svelte',
      'src/components/settings/settings/BotExecPermsPane.svelte',
      'src/components/settings/settings/SecuritySettingsPane.svelte',
      'src/components/settings/settings/VaultSettingsPane.svelte',
      'src/components/settings/settings/ClusterPrimaryDevicesCard.svelte',
      'src/components/settings/settings/StorageLocalCards.svelte',
      'src/components/settings/settings/StorageSyncSubTab.svelte',
    ];
    for (const f of files) {
      const text = await readUiText(f);
      expect(text.split('\n').length, f).toBeLessThanOrEqual(400);
    }
  });
});
