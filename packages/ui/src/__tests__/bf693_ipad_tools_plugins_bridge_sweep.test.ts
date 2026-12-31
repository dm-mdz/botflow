import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { clientDiagRing } from '../lib/client_diag_ring';
import { rpcClient } from '../rpc/client';
import { hasNativeFsDialog, hostBridge, resetRuntimeCoreCredentials, setRuntimeCoreCredentials } from '../rpc/host_bridge';
import { connStore } from '../bindings/conn.svelte';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { pluginsStore } from '../bindings/plugins.svelte';
import { routerStore } from '../bindings/router.svelte';
import LocalMediaGallery from '../components/common/LocalMediaGallery.svelte';
import FilesPane from '../components/workbench/files/FilesPane.svelte';
import BotModalAdvancedSection from '../components/modals/BotModalAdvancedSection.svelte';
import ProjectModal from '../components/modals/ProjectModal.svelte';
import PluginFramePane from '../components/settings/plugins/PluginFramePane.svelte';
import { resolvePluginIframeOrigin } from '../components/settings/plugins/plugin_frame_security';
import BotExecPermsPane from '../components/settings/settings/BotExecPermsPane.svelte';
import TasksPane from '../components/workbench/tasks/TasksPane.svelte';
import ToolsPluginsPane from '../components/workbench/tools/ToolsPluginsPane.svelte';

describe('BF-634-FE (#39540/#370084): iPad tools/plugins RPC, bridge fixes, sweep & BF-658 DFX', () => {
  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
    clientDiagRing.reset();
    resetRuntimeCoreCredentials();
    pluginsStore.plugins = [];
    pluginsStore.loaded = false;
    connStore.status = 'offline';
    mediaPreviewStore.closeLightbox();
    routerStore.activePane = 'home';
    routerStore.settingsOpen = false;
    delete (window as unknown as { bfHost?: unknown }).bfHost;
  });

  it('A1+A2: control-only 5730/5731 normalizes :0 dynamic-port & control-only loopback, and /plugin/ allows explicit & default 80/443 primary origin', async () => {
    (window as unknown as { bfHost?: unknown }).bfHost = { isControlOnly: true, apiBaseUrl: 'https://primary.lan' };
    setRuntimeCoreCredentials({ apiBaseUrl: 'https://primary.lan' });
    expect(resolvePluginIframeOrigin('https://primary.lan/plugin/tkt1/dao-code/', 'botflow://app')).toEqual({ ok: true, origin: 'https://primary.lan' });
    expect(resolvePluginIframeOrigin('https://primary.lan/api/rpc', 'botflow://app').ok).toBe(false);
    expect(resolvePluginIframeOrigin('https://primary.lan/plugin/tkt1/dao-code/?q=1', 'botflow://app').ok).toBe(false);
    expect(resolvePluginIframeOrigin('https://evil.example/plugin/tkt1/dao-code/', 'botflow://app').ok).toBe(false);
    setRuntimeCoreCredentials({ apiBaseUrl: 'http://192.168.1.7:41680' });
    expect(resolvePluginIframeOrigin('http://192.168.1.7:41680/plugin/tkt1/dao-code/', 'botflow://app')).toEqual({ ok: true, origin: 'http://192.168.1.7:41680' });

    const callSpy = vi.spyOn(rpcClient, 'call').mockImplementation(async (method) => {
      if (method === 'tool.plugin.list') {
        return {
          plugins: [
            { id: 'dyn-0', name: 'Dyn0', version: '1.0.0', description: '', mode: 'loopback', hasCommand: true, loopbackPort: 0, entryUrl: 'http://127.0.0.1:0/', origin: 'http://127.0.0.1:0', enabled: true, trusted: true },
            { id: 'ext-lb', name: 'ExtLB', version: '1.0.0', description: '', mode: 'loopback', hasCommand: false, loopbackPort: 18080, entryUrl: 'http://127.0.0.1:18080/', origin: 'http://127.0.0.1:18080', enabled: true, trusted: true },
          ],
        };
      }
      if (method === 'tool.plugin.enable') return { ok: true, plugin_id: 'dyn-0', enabled: false };
      return {};
    });

    const list = await pluginsStore.refresh();
    expect(list).toHaveLength(2);
    expect(list[0]?.entryUrl).toBe('');
    expect(list[0]?.origin).toBe('');
    expect(list[1]?.entryUrl).toBe('');
    expect(await pluginsStore.togglePlugin('dyn-0', false)).toBe(true);
    expect(callSpy).toHaveBeenCalledWith('tool.plugin.enable', { plugin_id: 'dyn-0', enabled: false });
  });

  it('A3 [P1-1]: iPad launches :0 dynamic-port & external !hasCommand plugins via 5732, keeps query-free baseUrl, re-signs on refresh, & leaks 0 ticket on denial', async () => {
    (window as unknown as { bfHost?: unknown }).bfHost = { isControlOnly: true, apiBaseUrl: 'http://192.168.1.7:41680' };
    setRuntimeCoreCredentials({ apiBaseUrl: 'http://192.168.1.7:41680' });
    pluginsStore.plugins = [
      { id: 'ext-lb', name: 'ExtLB', version: '1.0.0', description: '', mode: 'loopback', hasCommand: false, entryUrl: '', origin: '', enabled: true, trusted: true },
      { id: 'bad-p', name: 'BadP', version: '1.0.0', description: '', mode: 'loopback', hasCommand: true, entryUrl: '', origin: '', enabled: true, trusted: true },
    ];
    let launchCalls = 0;
    const secretTicket = 'SUPER_SECRET_TICKET_778899';
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method, params) => {
      if (method === 'tool.plugin.launch') {
        const pid = String((params as Record<string, unknown>)?.plugin_id ?? '');
        if (pid === 'ext-lb') {
          launchCalls += 1;
          return { ok: true, plugin_id: pid, proxy_ticket: secretTicket, proxy_entry_path: `/plugin/tkt_${launchCalls}/ext-lb/` };
        }
        return { ok: true, plugin_id: pid, proxy_ticket: secretTicket, entryUrl: 'https://evil.example/bad' };
      }
      return {};
    });

    render(PluginFramePane, { pluginId: 'ext-lb', projId: 1 });
    await waitFor(() => {
      const iframe = screen.getByTestId('plugin-frame-iframe') as HTMLIFrameElement;
      expect(iframe.src).toContain('http://192.168.1.7:41680/plugin/tkt_1/ext-lb/?embed=1');
    });
    expect(pluginsStore.getById('ext-lb')?.entryUrl).toBe('http://192.168.1.7:41680/plugin/tkt_1/ext-lb/');
    expect(pluginsStore.getById('ext-lb')?.entryUrl).not.toContain('?');

    // Refresh on iPad MUST re-invoke 5732 for fresh ticket
    await fireEvent.click(screen.getByTestId('plugin-refresh-btn'));
    await waitFor(() => {
      expect(launchCalls).toBe(2);
      expect((screen.getByTestId('plugin-frame-iframe') as HTMLIFrameElement).src).toContain('/plugin/tkt_2/ext-lb/?embed=1');
    });
    cleanup();

    // Missing proxy_entry_path + denied origin -> records PRIMARY_REDIRECT_FAIL, coalesces 60s, leaks 0 ticket
    render(PluginFramePane, { pluginId: 'bad-p', projId: 1 });
    await waitFor(() => expect(clientDiagRing.snapshot(false).some((e) => e.ev === 'PRIMARY_REDIRECT_FAIL')).toBe(true));
    const report = clientDiagRing.formatTextReport();
    expect(report).toContain('PRIMARY_REDIRECT_FAIL');
    expect(report).toContain('suppressed=1');
    expect(report).not.toContain(secretTicket);
  });

  it('A5: ToolsPluginsPane scans primary host via 5733 (no fake local-git), deduplicates mcp+skills, echoes 0 secrets, and logs RPC_FAIL on error', async () => {
    (window as unknown as { bfHost?: unknown }).bfHost = { isControlOnly: true };
    const secretCmd = 'npx --api-key=fixture-key-999999999';
    const callSpy = vi.spyOn(rpcClient, 'call').mockResolvedValueOnce({
      mcp: [
        { name: 'github', source: 'claude', transport: 'stdio', command: secretCmd, args: ['--token=abc'], redacted_keys: ['GITHUB_TOKEN'] },
        { name: 'github', source: 'dup', transport: 'stdio', command: secretCmd },
      ],
      skills: [{ name: 'code-flow', source: 'dao', description: 'Workflow', path: '/secret/path/SKILL.md' }],
      scanned_sources: ['claude'],
    });
    render(ToolsPluginsPane, { projId: 1 });
    await fireEvent.click(screen.getByText('导入主设备配置'));
    await waitFor(() => expect(screen.getByRole('status').textContent).toContain('新增 MCP 1 项、技能 1 项（跳过重名 1 项）'));
    expect(callSpy).toHaveBeenCalledWith('tool.host.assets.scan', { kind: 'all' });
    const noticeText = screen.getByRole('status').textContent ?? '';
    expect(noticeText).toContain('已自动脱敏 1 处敏感凭证');
    expect(noticeText).not.toContain('local-git');
    expect(noticeText).not.toContain(secretCmd);
    expect(noticeText).not.toContain('GITHUB_TOKEN');
    expect(noticeText).not.toContain('/secret/path');

    callSpy.mockRejectedValueOnce(Object.assign(new Error('scan err'), { code: 500 }));
    await fireEvent.click(screen.getByText('导入主设备配置'));
    await waitFor(() => expect(screen.getByRole('status').textContent).toBe('操作失败'));
    expect(clientDiagRing.formatTextReport()).toContain('CLI_WS/3/RPC_FAIL');
    expect(clientDiagRing.formatTextReport()).toContain('method=tool.host.assets.scan');
  });

  it('A6+A7+A8+A9+A10: openPathSafe fallback + 0 path leak, shim keeps openDirDialog/openFileDialog undefined, and 3 FS hints focus without diag logs', async () => {
    const extSpy = vi.fn(async () => ({ ok: true }));
    (window as unknown as { bfHost?: unknown }).bfHost = { isControlOnly: true, openExternalPath: extSpy };
    expect(hasNativeFsDialog()).toBe(false);
    expect(await hostBridge.openPathSafe('https://example.com')).toEqual({ ok: true });
    expect(extSpy).toHaveBeenCalledWith('https://example.com');

    extSpy.mockRejectedValueOnce(new Error('bridge boom'));
    const secretPath = '/tmp/demo_wallet/keys.txt';
    expect((await hostBridge.openPathSafe(secretPath)).ok).toBe(false);
    const diag = clientDiagRing.formatTextReport();
    expect(diag).toContain('CLI_IPC/4/BRIDGE_FAIL');
    expect(diag).not.toContain(secretPath);
    clientDiagRing.reset();

    // Verify tablet host shim exports openPathSafe while keeping checkAppUpdate/openDirDialog/openFileDialog undefined (F03 D5: no 501 stub),
    // AND end-to-end mount shimHost onto window.bfHost to prove hostBridge.openPathSafe dispatches host.open_external with 0 detached-this TypeError
    const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as { readFileSync: (p: string, enc: 'utf8') => string };
    const pathMod = (await import(/* @vite-ignore */ ['node', 'path'].join(':'))) as { resolve: (...parts: string[]) => string };
    const cwd = (globalThis as unknown as { process: { cwd: () => string } }).process.cwd();
    const shimSrc = fsMod.readFileSync(pathMod.resolve(cwd, '..', '..', 'clients', 'mobile_shells', 'bridge', 'bf_mobile_host_shim.js'), 'utf8');
    const dispatched: Array<{ method: string; params: Record<string, unknown> }> = [];
    const fakeWin: Record<string, unknown> = {
      webkit: {
        messageHandlers: {
          bfTabletBridge: {
            postMessage(raw: string) {
              const msg = JSON.parse(raw) as { id: string; method: string; params: Record<string, unknown> };
              dispatched.push({ method: msg.method, params: msg.params });
              (fakeWin.__bfTabletNativeResolve as (id: string, ok: boolean, res: unknown, err: unknown) => void)(msg.id, true, { ok: true }, null);
            },
          },
        },
      },
    };
    new Function('window', shimSrc)(fakeWin);
    const shimHost = fakeWin.bfHost as Record<string, unknown>;
    expect(typeof shimHost.openPathSafe).toBe('function');
    expect(shimHost.checkAppUpdate).toBeUndefined();
    expect(shimHost.openDirDialog).toBeUndefined();
    expect(shimHost.openFileDialog).toBeUndefined();
    (window as unknown as { bfHost?: unknown }).bfHost = shimHost;
    expect(await hostBridge.openPathSafe('https://example.com')).toEqual({ ok: true });
    expect(dispatched).toContainEqual({ method: 'host.open_external', params: { target: 'https://example.com' } });

    // 3 FS hint surfaces: ProjectModal, BotModalAdvancedSection, FilesPane (0 diag logs)
    render(ProjectModal, { open: true, mode: 'create' });
    await Promise.resolve();
    await fireEvent.click(screen.getByTestId('proj-pick-dir-btn'));
    expect(screen.getByTestId('proj-dir-fs-hint').textContent).toContain('iPad 控制端无本机目录选择框');
    expect(document.activeElement).toBe(screen.getByTestId('proj-dir-input'));
    cleanup();

    render(BotModalAdvancedSection, { role: '', permMode: 'default', botWorkDir: '', botWorkDirExists: null, extraDirs: [], vendorPermModes: [], supportsExtraDirs: true, isLocalDevice: true });
    await fireEvent.click(screen.getByTestId('bot-work-dir-browse'));
    expect(screen.getByTestId('bot-dir-fs-hint').textContent).toContain('iPad 控制端无本机目录选择框');
    expect(document.activeElement).toBe(screen.getByTestId('bot-work-dir-input'));
    cleanup();

    vi.spyOn(rpcClient, 'call').mockResolvedValue({ items: [] });
    render(FilesPane, { projId: 1 });
    await fireEvent.click(screen.getByTestId('files-add-toggle-btn'));
    await waitFor(() => expect(screen.getByTestId('files-feedback').textContent).toContain('iPad 控制端无本机目录选择框'));
    expect(document.activeElement).toBe(screen.getByTestId('file-path-input'));
    expect(clientDiagRing.snapshot()).toHaveLength(0);
  });

  it('A11+A13+A14: TasksPane removes back btn, LocalMediaGallery closes on Esc/route/settings, AgentAccountsPane hides ProxyPool on iPad', async () => {
    render(TasksPane, { projId: 1 });
    expect(screen.queryByTestId('tasks-back-btn')).toBeNull();
    cleanup();

    const onClose = vi.fn();
    render(LocalMediaGallery, { image: { path: '/bad.png', name: 'bad.png', kind: 'image', url: 'http://127.0.0.1:41680/x.png' }, onClose });
    window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true, cancelable: true }));
    expect(onClose).toHaveBeenCalledTimes(1);
    routerStore.activePane = 'tasks';
    await waitFor(() => expect(onClose).toHaveBeenCalledTimes(2));
    routerStore.settingsOpen = true;
    await waitFor(() => expect(onClose).toHaveBeenCalledTimes(3));
    cleanup();

    (window as unknown as { bfHost?: unknown }).bfHost = { isControlOnly: true };
    render(BotExecPermsPane, { projId: 1, initialSubTab: 'proxy' });
    expect(screen.queryByTestId('proxy-pool-pane')).toBeNull();
    expect(screen.queryByTestId('accounts-tab-proxy')).toBeNull();
  });
});
