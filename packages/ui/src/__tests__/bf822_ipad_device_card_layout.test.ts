import fs from 'node:fs';
import path from 'node:path';
import { describe, expect, it } from 'vitest';
import { render, screen } from '@testing-library/svelte';
import { clusterStore, normalizeClusterNode } from '../bindings/cluster.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import BotDevicesTab from '../components/workbench/workbench/BotDevicesTab.svelte';
import { mockHostBridge, mockRpcTransport } from './test_harness';

describe('BF-822: iPad right workbench Computer -> Devices card layout & anti-clipping contract', () => {
  it('enforces WebKit flex-column non-compression & vertical glyph padding in bot_devices_tab.css and DeviceSquareCard.svelte', () => {
    const tabCss = fs.readFileSync(
      path.resolve(__dirname, '../components/workbench/workbench/bot_devices_tab.css'),
      'utf8',
    );
    expect(tabCss).toContain('box-sizing: border-box;');
    expect(tabCss).toMatch(/\.dev-tab\s*>\s*\*\s*\{[^}]*flex-shrink:\s*0/s);
    expect(tabCss).toContain('minmax(min(220px, 100%), 1fr)');
    expect(tabCss).toContain('grid-auto-rows: auto;');
    expect(tabCss).toContain('align-content: start;');

    const cardSrc = fs.readFileSync(
      path.resolve(__dirname, '../components/workbench/workbench/DeviceSquareCard.svelte'),
      'utf8',
    );
    expect(cardSrc).toMatch(/\.bf-dev-sq\s*\{[^}]*justify-content:\s*flex-start/s);
    expect(cardSrc).toMatch(/\.bf-dev-sq-top\s*\{[^}]*align-items:\s*flex-start/s);
    expect(cardSrc).toMatch(/\.bf-dev-sq-top\s*\{[^}]*flex-wrap:\s*wrap/s);
    expect(cardSrc).toMatch(/\.bf-dev-sq-name\s*\{[^}]*line-height:\s*1\.45/s);
    expect(cardSrc).toMatch(/\.bf-dev-sq-name\s*\{[^}]*min-height:\s*1\.45em/s);
    expect(cardSrc).toMatch(/\.bf-dev-sq-name\s*\{[^}]*padding-block:\s*1px/s);
    expect(cardSrc).toMatch(/\.bf-dev-sq-foot\s*\{[^}]*margin-top:\s*auto/s);
  });

  it('renders DeviceSquareCard cleanly on iPad control-only host without duplicate RemoteDeskPolicyCard below grid', () => {
    mockRpcTransport(async () => ({ ok: true, result: { items: [], nodes: [] } }));
    mockHostBridge({ isControlOnly: true, hostPlatform: 'ipad', formFactor: 'tablet' });
    workspaceStore.projects = [normalizeProject({ id: 1, name: 'Demo', work_dir: '/tmp', manager_bot_id: 10 })];
    workspaceStore.bots = [
      normalizeBot({ id: 10, proj_id: 1, name: 'LeadBot', vendor: 'agy', exec_device_id: 'dev-mac-1', is_manager: true }),
    ];
    clusterStore.status = {
      ...clusterStore.status,
      localDeviceId: 'dev-ipad-1',
      primaryDeviceId: 'dev-mac-1',
      primaryDeviceName: 'mrzdeMac-Mini',
    };
    clusterStore.nodes = [
      normalizeClusterNode(
        {
          device_id: 'dev-mac-1',
          device_name: 'mrzdeMac-Mini-Production-Host',
          os: 'macOS',
          online: true,
          is_local: true,
          is_primary: true,
          rtt_ms: 12,
          addr_lan: '192.168.50.7:41689',
        },
        'dev-mac-1',
        'dev-mac-1',
      ),
      normalizeClusterNode(
        {
          device_id: 'dev-win-2',
          device_name: 'POWERPC-Win11-中文超长名称测试主机',
          os: 'Windows',
          online: true,
          is_local: false,
          is_primary: false,
          rtt_ms: 18,
        },
        'dev-mac-1',
        'dev-mac-1',
      ),
    ];

    const { container, unmount } = render(BotDevicesTab, { props: { botId: 10 } });
    expect(screen.getByTestId('device-square-card-dev-mac-1')).toBeTruthy();
    expect(screen.getByTestId('device-square-card-dev-win-2')).toBeTruthy();
    expect(screen.getByTestId('device-running-host-badge-dev-mac-1')).toBeTruthy();
    expect(screen.getByTestId('desktop-device-more-dev-mac-1')).toBeTruthy();
    expect(container.querySelector('[data-testid="remote-desk-policy-card"]')).toBeNull();
    unmount();
    mockHostBridge(null);
    mockRpcTransport(null);
  });
});
