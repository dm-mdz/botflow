import fs from 'node:fs';
import path from 'node:path';
import { cleanup, render } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { resolveDeviceOsBrand, type OsBrandId } from '../lib/device_icon';
import type { BrandId } from '../lib/model_brand';
import type { ClusterNode } from '../bindings/cluster.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { BrandLogo, OsBrandIcon, QuotaHostSwitcher } from '../components/common';
import ComposerExecDeviceSection from '../components/chat/ComposerExecDeviceSection.svelte';
import ClusterPrimaryDevicesCard from '../components/settings/settings/ClusterPrimaryDevicesCard.svelte';
import DeviceSquareCard from '../components/workbench/workbench/DeviceSquareCard.svelte';
import CompactDeviceDetailSheet from '../shells/compact/CompactDeviceDetailSheet.svelte';
import CompactDevicesTab from '../shells/compact/CompactDevicesTab.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function makeNode(overrides: Partial<ClusterNode> & { deviceId: string }): ClusterNode {
  return {
    name: overrides.deviceId,
    osLabel: 'macOS',
    deviceFormFactor: 'desktop',
    roleTier: ROLE_TIER.WORKSTATION,
    isLocal: false,
    isPrimary: false,
    online: true,
    rttMs: 12,
    headless: false,
    remoteControlAllowed: true,
    harnessCaps: {},
    ...overrides,
  };
}

describe('P1 BF-1064 & BF-1065: Authentic MIT Vendor SVGs + Offline OS Brand Vector Icons', () => {
  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
    resetTestHarness();
    mockRpcTransport(null);
    clusterStore.nodes = [];
  });

  it('BF-1064: renders authentic viewBox=0 0 24 24 offline inline BrandLogo SVGs with 0 CDN, 0 <circle>, 0 <text>, 0 <image>', () => {
    const brands: readonly BrandId[] = [
      'agy', 'codex', 'claude', 'gemini', 'opencode', 'deepseek', 'qwen', 'kimi',
      'glm', 'minimax', 'doubao', 'grok', 'llama', 'mistral', 'generic',
    ];
    const paths = new Set<string>();
    for (const brand of brands) {
      const view = render(BrandLogo, { brand, size: 15 });
      const svg = view.container.querySelector('svg');
      expect(svg?.getAttribute('data-brand')).toBe(brand);
      expect(svg?.getAttribute('viewBox')).toBe('0 0 24 24');
      expect(svg?.getAttribute('aria-hidden')).toBe('true');
      expect(svg?.querySelectorAll('circle')).toHaveLength(0);
      expect(svg?.querySelectorAll('text')).toHaveLength(0);
      expect(svg?.querySelectorAll('image')).toHaveLength(0);
      const d = svg?.querySelector('path')?.getAttribute('d') ?? '';
      expect(d.length).toBeGreaterThan(30);
      paths.add(d);
      view.unmount();
    }
    expect(paths.size).toBe(15);

    const src = fs.readFileSync(path.resolve(__dirname, '../components/common/BrandLogo.svelte'), 'utf-8');
    expect(src).not.toMatch(/https?:\/\//i);
    expect(src).toContain('flex-shrink: 0;');

    const notice = fs.readFileSync(path.resolve(__dirname, '../../../../NOTICE'), 'utf-8');
    expect(notice).toContain('@lobehub/icons');
    expect(notice).toContain('simple-icons');
  });

  it('BF-1065: resolveDeviceOsBrand maps all 6 OS families accurately and OsBrandIcon renders crisp offline SVGs', () => {
    expect(resolveDeviceOsBrand({ os: 'darwin', hostname: 'Mac-Mini' })).toBe('apple');
    expect(resolveDeviceOsBrand({ osLabel: 'iOS', name: 'iPhone 16 Pro' })).toBe('apple');
    expect(resolveDeviceOsBrand({ osLabel: 'iPadOS', name: 'iPad Pro' })).toBe('apple');
    expect(resolveDeviceOsBrand({ platform: 'win32', osLabel: 'Windows 11' })).toBe('windows');
    expect(resolveDeviceOsBrand({ osLabel: 'Ubuntu Linux', hostname: 'localpc' })).toBe('linux');
    expect(resolveDeviceOsBrand({ osLabel: 'Android 15', model: 'vivo V2463A' })).toBe('android');
    expect(resolveDeviceOsBrand({ osLabel: 'HarmonyOS NEXT', model: 'HBN-AL00' })).toBe('harmonyos');
    expect(resolveDeviceOsBrand({ name: 'Unknown Box' })).toBe('generic');
    expect(resolveDeviceOsBrand(null)).toBe('generic');

    const osBrands: readonly OsBrandId[] = ['apple', 'windows', 'linux', 'android', 'harmonyos', 'generic'];
    const osPaths = new Set<string>();
    for (const brand of osBrands) {
      const view = render(OsBrandIcon, { brand, size: 14 });
      const svg = view.container.querySelector('svg');
      expect(svg?.getAttribute('data-os-brand')).toBe(brand);
      expect(svg?.getAttribute('viewBox')).toBe('0 0 24 24');
      expect(svg?.getAttribute('aria-hidden')).toBe('true');
      expect(svg?.querySelectorAll('circle')).toHaveLength(0);
      expect(svg?.querySelectorAll('text')).toHaveLength(0);
      expect(svg?.querySelectorAll('image')).toHaveLength(0);
      const d = svg?.querySelector('path')?.getAttribute('d') ?? '';
      expect(d.length).toBeGreaterThan(20);
      osPaths.add(d);
      view.unmount();
    }
    expect(osPaths.size).toBe(6);

    const src = fs.readFileSync(path.resolve(__dirname, '../components/common/OsBrandIcon.svelte'), 'utf-8');
    expect(src).not.toMatch(/https?:\/\//i);
    expect(src).toContain('flex-shrink: 0;');
  });

  it('BF-1065: wires OsBrandIcon across DeviceSquareCard, ClusterPrimaryDevicesCard, CompactDevicesTab, CompactDeviceDetailSheet, ComposerExecDeviceSection & QuotaHostSwitcher', () => {
    const macNode = makeNode({ deviceId: 'dev-mac', name: 'MacMini', osLabel: 'macOS', isLocal: true, isPrimary: true });
    const winNode = makeNode({ deviceId: 'dev-win', name: 'POWERPC', osLabel: 'Windows 11' });
    const linuxNode = makeNode({ deviceId: 'dev-lin', name: 'localpc', osLabel: 'Ubuntu Linux', headless: true });

    const sq = render(DeviceSquareCard, {
      node: winNode,
      managed: true,
      onToggleManaged: vi.fn(),
      onConnect: vi.fn(),
    });
    expect(sq.container.querySelector('svg[data-os-brand="windows"]')).toBeTruthy();
    sq.unmount();

    mockRpcTransport(async () => ({ ok: true, result: { nodes: [] } }));
    clusterStore.nodes = [macNode, winNode, linuxNode];
    const pri = render(ClusterPrimaryDevicesCard);
    expect(pri.container.querySelector('svg[data-os-brand="apple"]')).toBeTruthy();
    expect(pri.container.querySelector('svg[data-os-brand="windows"]')).toBeTruthy();
    expect(pri.container.querySelector('svg[data-os-brand="linux"]')).toBeTruthy();
    pri.unmount();

    const tab = render(CompactDevicesTab, { onOpenRemoteDesk: vi.fn(), onOpenPairEnroll: vi.fn() });
    expect(tab.container.querySelector('svg[data-os-brand="apple"]')).toBeTruthy();
    expect(tab.container.querySelector('svg[data-os-brand="windows"]')).toBeTruthy();
    tab.unmount();

    const sheet = render(CompactDeviceDetailSheet, {
      node: linuxNode,
      botCount: 2,
      onClose: vi.fn(),
      onOpenRemoteDesk: vi.fn(),
      onRequestSetPrimary: vi.fn(),
    });
    expect(sheet.container.querySelector('svg[data-os-brand="linux"]')).toBeTruthy();
    sheet.unmount();

    const execSec = render(ComposerExecDeviceSection, {
      open: true,
      bot: null,
      selectedVendor: 'agy',
      controlOnly: false,
      computeNodes: [macNode, winNode],
      displayDeviceNodes: [macNode, winNode],
      currentExecDeviceId: 'dev-mac',
      currentExecLabel: 'MacMini',
      canSwitchExecDevice: true,
      loadingDevices: false,
      defaultExpanded: true,
      onRefreshDevices: vi.fn(),
    });
    expect(execSec.container.querySelector('svg[data-os-brand="apple"]')).toBeTruthy();
    expect(execSec.container.querySelector('svg[data-os-brand="windows"]')).toBeTruthy();
    execSec.unmount();

    const switcher = render(QuotaHostSwitcher, {
      desktopNodes: [macNode, winNode],
      selectedNode: macNode,
      activeDeviceId: 'dev-mac',
      showHostSwitcher: true,
      localHostPill: '本机',
      hostMenuOpen: true,
      onToggleMenu: vi.fn(),
      onSelectHost: vi.fn(),
    });
    expect(switcher.container.querySelector('svg[data-os-brand="apple"]')).toBeTruthy();
    expect(switcher.container.querySelector('svg[data-os-brand="windows"]')).toBeTruthy();
    switcher.unmount();
  });
});
