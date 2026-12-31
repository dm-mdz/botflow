import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { clusterStore, type ClusterNode } from '../bindings/cluster.svelte';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { routerStore } from '../bindings/router.svelte';
import {
  buildMediaPreviewTarget,
  detectLocalPathOsFamily,
  isLoopbackBlockedTarget,
  isLoopbackHttpUrl,
  isTailscalePlainHttpUrl,
  PEER_UNMATCHED_MIME,
  preprocessMarkdownLocalPaths,
  resolveDeterministicPeerDeviceId,
  routePreviewOrExternalUrl,
} from '../components/common/local_media';

function makeNode(overrides: Partial<ClusterNode> & { deviceId: string }): ClusterNode {
  return {
    name: overrides.deviceId,
    osLabel: 'Windows',
    platform: 'win32',
    deviceFormFactor: 'desktop',
    roleTier: ROLE_TIER.WORKSTATION,
    online: true,
    rttMs: 2,
    isLocal: false,
    isPrimary: false,
    remoteControlAllowed: true,
    harnessCaps: {},
    ...overrides,
  };
}

describe('BF-844: preview_link_router deterministic OS-matched peer & fail-closed loopback guard', () => {
  beforeEach(() => {
    mediaPreviewStore.clearWorkbenchFile();
    routerStore.workbenchOpen = false;
    routerStore.workbenchTab = 'library';
    clusterStore.nodes = [];
    clusterStore.status = {
      ...clusterStore.status,
      role: 'FOLLOWER_SYNCED',
      localDeviceId: 'dev_ipad',
      primaryDeviceId: 'dev_mac_primary',
    };
  });

  afterEach(() => {
    vi.restoreAllMocks();
  });

  it('deterministically resolves OS-matched online peer when path OS mismatches sender bot (0 blind broadcast)', () => {
    const macPrimary = makeNode({ deviceId: 'dev_mac_primary', platform: 'darwin', osLabel: 'macOS', isPrimary: true });
    const winPeerA = makeNode({ deviceId: 'dev_win_a', platform: 'win32', osLabel: 'Windows 11', online: true });
    const winPeerB = makeNode({ deviceId: 'dev_win_b', platform: 'win32', osLabel: 'Windows 11', online: true });
    const offlineLinux = makeNode({ deviceId: 'dev_linux_off', platform: 'linux', osLabel: 'Ubuntu', online: false });
    const nodes = [macPrimary, winPeerB, winPeerA, offlineLinux];

    expect(detectLocalPathOsFamily('D:/workspace/build/preview/report.md')).toBe('windows');
    expect(detectLocalPathOsFamily('/Applications/DemoApp/report.md')).toBe('macos');
    expect(detectLocalPathOsFamily('/opt/runner/repo/report.md')).toBe('linux');

    // Mac bot cites a Windows forward-slash path -> deterministically picks online winPeerA (lexicographic tie-break, 0 broadcast)
    const routed = resolveDeterministicPeerDeviceId({
      localPath: 'D:/workspace/build/preview/report.md',
      explicitDeviceId: 'dev_mac_primary',
      nodes,
      localDeviceId: 'dev_ipad',
    });
    expect(routed).toEqual({
      status: 'matched',
      deviceId: 'dev_win_a',
      pathOs: 'windows',
      redirectedFrom: 'dev_mac_primary',
    });

    // Linux path when only offline Linux node exists -> fails closed with unmatched_os (0 broadcast!)
    const unmatched = resolveDeterministicPeerDeviceId({
      localPath: '/opt/runner/repo/report.md',
      explicitDeviceId: 'dev_mac_primary',
      nodes,
      localDeviceId: 'dev_ipad',
    });
    expect(unmatched).toEqual({
      status: 'unmatched_os',
      pathOs: 'linux',
      redirectedFrom: 'dev_mac_primary',
    });

    // buildMediaPreviewTarget stamps matched peer or PEER_UNMATCHED_MIME cleanly
    clusterStore.nodes = nodes;
    const okTarget = buildMediaPreviewTarget('D:/workspace/build/preview/report.md', {
      projId: 3, botId: 12, deviceId: 'dev_mac_primary',
    });
    expect(okTarget.deviceId).toBe('dev_win_a');
    expect(okTarget.url).toBe('');

    const failTarget = buildMediaPreviewTarget('/opt/runner/repo/report.md', {
      projId: 3, botId: 12, deviceId: 'dev_mac_primary',
    });
    expect(failTarget.mimeType).toBe(PEER_UNMATCHED_MIME);
  });

  it('matches forward-slash Windows D:/... paths in plain markdown prose', () => {
    const md = '请查看报告 D:/work/build/preview/report.md 以及 C:\\work\\notes.html';
    const out = preprocessMarkdownLocalPaths(md);
    expect(out).toContain('[D:/work/build/preview/report.md](file:///D:/work/build/preview/report.md)');
    expect(out).toContain('file:///C:/work/notes.html');
  });

  it('intercepts remote 127.0.0.1 / localhost / [::1] links fail-closed in Workbench Preview (never opens Safari)', () => {
    const onOpenExternal = vi.fn();
    const onOpenPreviewUrl = vi.fn();

    for (const url of [
      'http://127.0.0.1:8080/report.html',
      'http://localhost:3000/dashboard',
      'http://[::1]:5173/index.html',
    ]) {
      expect(isLoopbackHttpUrl(url)).toBe(true);
      mediaPreviewStore.clearWorkbenchFile();
      const verdict = routePreviewOrExternalUrl(url, {
        title: 'Local Dev Report',
        onOpenExternal,
        onOpenPreviewUrl,
        isControlOnly: true,
        isFollowerOrRemote: true,
      });
      expect(verdict).toBe('loopback_blocked');
      expect(routerStore.workbenchOpen).toBe(true);
      expect(routerStore.workbenchTab).toBe('preview');
      expect(isLoopbackBlockedTarget(mediaPreviewStore.workbenchFile)).toBe(true);
      expect(mediaPreviewStore.workbenchFile?.url).toBe(url);
    }
    expect(onOpenExternal).not.toHaveBeenCalled();
    expect(onOpenPreviewUrl).not.toHaveBeenCalled();

    // Non-loopback https URL routes normally; javascript: rejected
    expect(routePreviewOrExternalUrl('https://docs.example.test/spec', {
      onOpenPreviewUrl, isControlOnly: true, isFollowerOrRemote: true,
    })).toBe('preview_url');
    expect(onOpenPreviewUrl).toHaveBeenCalledWith('https://docs.example.test/spec', undefined);
    expect(routePreviewOrExternalUrl('javascript:alert(1)', { onOpenExternal })).toBe('rejected');

    // Tailscale plain HTTP CGNAT check for iOS ATS hint
    expect(isTailscalePlainHttpUrl('http://100.64.12.34:41688/file/tok')).toBe(true);
    expect(isTailscalePlainHttpUrl('https://100.64.12.34:41688/file/tok')).toBe(false);
    expect(isTailscalePlainHttpUrl('http://192.168.50.7:41688/file/tok')).toBe(false);
  });
});
