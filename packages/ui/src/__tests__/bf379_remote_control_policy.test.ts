import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import { clusterStore } from '../bindings/cluster.svelte';
import { routerStore } from '../bindings/router.svelte';
import SecuritySettingsPane from '../components/settings/settings/SecuritySettingsPane.svelte';
import TakeoverSurface from '../components/workbench/workbench/TakeoverSurface.svelte';
import { mockRpcTransport } from './test_harness';

function decodeBody(bytes: Uint8Array): Record<string, unknown> {
  if (!bytes || bytes.length === 0) return {};
  try {
    const parsed = JSON.parse(new TextDecoder().decode(bytes)) as Record<string, unknown>;
    if (parsed.params && typeof parsed.params === 'object') {
      return parsed.params as Record<string, unknown>;
    }
    return parsed;
  } catch {
    return {};
  }
}

describe('BF-379 & BF-484: CLI-only remote control policy (no UI toggle) & TakeoverSurface policy recovery', () => {
  afterEach(() => {
    mockRpcTransport(null);
    routerStore.settingsOpen = false;
    routerStore.settingsTab = 'prefs';
    clusterStore.status = {
      ...clusterStore.status,
      remoteControlEnabled: false,
      activeRemoteSessions: 0,
    };
  });

  // BF-484 & BF-579: NetworkProgramsPane removed; SecuritySettingsPane omits remote-control-policy-toggle while clusterStore.setRemoteControlPolicy preserves dev.remote_control.policy RPCs.
  it('omits remote-control-policy-toggle from SecuritySettingsPane while preserving clusterStore dev.remote_control.policy RPCs', async () => {
    let policyAllowed = false;
    const policyCalls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'dev.remote_control.policy') {
        const params = decodeBody(req.bodyBytes);
        policyCalls.push(params);
        if (params.action === 'set' || params.action === 'disconnect_all') {
          policyAllowed = Boolean(params.allow_desktop_takeover);
        }
        return {
          ok: true,
          result: {
            allow_desktop_takeover: policyAllowed,
            active_sessions: 0,
          },
        };
      }
      if (req.method === 'tool.browser.acl.list') {
        return { ok: true, result: { rules: [] } };
      }
      return { ok: true, result: {} };
    });

    const secView = render(SecuritySettingsPane, { projId: 1 });
    expect(screen.queryByTestId('remote-control-policy-toggle')).toBeNull();
    expect(screen.queryByTestId('remote-control-policy-card')).toBeNull();
    secView.unmount();

    // Underlying RPC contract via clusterStore remains intact (enable -> disable -> disconnect_all)
    await clusterStore.setRemoteControlPolicy(true, false);
    expect(clusterStore.status.remoteControlEnabled).toBe(true);
    expect(policyCalls).toContainEqual({ action: 'set', allow_desktop_takeover: true });

    await clusterStore.setRemoteControlPolicy(false, false);
    expect(clusterStore.status.remoteControlEnabled).toBe(false);
    expect(policyCalls).toContainEqual({ action: 'set', allow_desktop_takeover: false });

    await clusterStore.setRemoteControlPolicy(false, true);
    expect(policyCalls).toContainEqual({ action: 'disconnect_all', allow_desktop_takeover: false });
  });

  // BF-511:
  // Old expectation: TakeoverSurface rendered a dead "前往设置开启" (takeover-open-settings-btn) redirecting to Settings -> Tailscale, where BF-484 intentionally removed the UI toggle.
  // New expectation: TakeoverSurface omits the dead settings redirect button, displays the exact CLI enable command with a Copy Command button, and recovers once enabled via CLI/store.
  it('omits dead Open Settings redirect on policy-disabled TakeoverSurface, shows CLI enable command with copy action, and recovers once enabled', async () => {
    let policyAllowed = false;
    let streamStarts = 0;
    const copied: string[] = [];
    Object.defineProperty(navigator, 'clipboard', {
      configurable: true,
      value: {
        writeText: async (text: string) => {
          copied.push(text);
        },
      },
    });
    mockRpcTransport(async (req) => {
      if (req.method === 'dev.remote_control.policy') {
        const params = decodeBody(req.bodyBytes);
        if (params.action === 'set') {
          policyAllowed = Boolean(params.allow_desktop_takeover);
        }
        return { ok: true, result: { allow_desktop_takeover: policyAllowed } };
      }
      if (req.method === 'tool.cu.action') {
        const params = decodeBody(req.bodyBytes);
        if (params.action === 'stream_start') streamStarts += 1;
        return { ok: true, result: { ok: true } };
      }
      return { ok: true, result: { items: [] } };
    });

    // BF-557: TakeoverSurface skips self-connect for local/dev_local targets; use a remote device ID to test CLI policy recovery.
    const view = render(TakeoverSurface, { projId: 1, targetDeviceId: 'dev-remote-01' });

    await waitFor(() => {
      expect(screen.getByTestId('takeover-error-msg').textContent).toContain('桌面远控策略未开启');
    });

    expect(screen.queryByTestId('takeover-open-settings-btn')).toBeNull();
    expect(screen.getByTestId('takeover-cli-cmd').textContent?.trim()).toBe(
      'botflow-cli cluster remote-control set --allow true',
    );
    const copyBtn = screen.getByTestId('takeover-copy-cli-btn');
    expect(copyBtn.textContent).toContain('复制命令');
    expect(screen.getByTestId('takeover-overlay-reconnect-btn')).toBeTruthy();

    await fireEvent.click(copyBtn);
    await waitFor(() => {
      expect(copied).toEqual(['botflow-cli cluster remote-control set --allow true']);
      expect(copyBtn.textContent).toContain('已复制');
    });
    expect(routerStore.settingsOpen).toBe(false);

    // Enabling policy via store (or CLI) unblocks TakeoverSurface and triggers stream_start
    await clusterStore.setRemoteControlPolicy(true, false);
    await waitFor(() => {
      expect(streamStarts).toBeGreaterThanOrEqual(1);
    });

    view.unmount();
  });
});
