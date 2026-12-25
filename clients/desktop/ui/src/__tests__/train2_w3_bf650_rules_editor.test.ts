import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, waitFor } from '@testing-library/svelte';
import { clientDiagRing } from '../lib/client-diag-ring';
import * as clipboardMod from '../lib/clipboard';
import { clusterStore } from '../stores/cluster.svelte';
import { connStore } from '../stores/conn.svelte';
import GlobalRulesCard from '../view/settings/GlobalRulesCard.svelte';
import PrefsSettingsPane from '../view/settings/PrefsSettingsPane.svelte';
import {
  DM_INVALID_CODE,
  DM_OVERFLOW_CODE,
  measureUtf8Bytes,
  saveGlobalRules,
  validateGlobalRulesDraft,
} from '../view/settings/global-rules-helpers';
import { mockRpcTransport } from './test_harness';

function setBfHost(val: Record<string, unknown> | undefined): void {
  Object.defineProperty(window, 'bfHost', { value: val, configurable: true, writable: true });
}

describe('BF-650-FE Global AGENTS.md Editor & Mount Status', () => {
  beforeEach(() => {
    clientDiagRing.clear();
    connStore.status = 'connected';
    clusterStore.status = {
      ...clusterStore.status,
      role: 'STANDALONE',
      primaryDeviceId: '',
      primaryDeviceName: '本机',
    };
    clusterStore.nodes = [];
    setBfHost({ isControlOnly: false, windowChromeStyle: 'win' });
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('TC-BF650-FE-01: one-shot 5382 load, partial-payload resilience & cached mounts[] with 0 host paths', async () => {
    let getCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'agent.rules.get') {
        getCalls += 1;
        return {
          ok: true,
          result: {
            content: '# Global Rules\nUse English for bot-to-bot.',
            rev: 4,
            updated_ms: 1730000000000,
            updated_by: 'dev-main',
            max_bytes: 65536,
            mounts: [
              { vendor: 'claude', status: 'mounted', rev: 4 },
              { vendor: 'codex', status: 'skipped_missing_dir', rev: 0 },
              { vendor: 'agy', status: 'error', rev: 3 },
            ],
          },
        };
      }
      return { ok: true, result: {} };
    });

    const view = render(GlobalRulesCard);
    await waitFor(() => expect(view.getByTestId('global-rules-rev').textContent).toBe('rev #4'));
    expect(getCalls).toBe(1);
    expect(view.getByTestId('global-rules-nondestructive-notice').textContent).toContain('<!-- dao:begin/end -->');
    expect(view.getByTestId('global-rules-mount-claude').getAttribute('data-status')).toBe('mounted');
    expect(view.getByTestId('global-rules-mount-codex').getAttribute('data-status')).toBe('skipped_missing_dir');
    expect(view.getByTestId('global-rules-mount-agy').getAttribute('data-status')).toBe('error');
    expect(view.getByTestId('global-rules-mounts').textContent).not.toMatch(/\/Users\/|C:\\|AppData/i);
    cleanup();

    // Partial payload resilience (existing tests returning { enabled: false })
    let partialCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'agent.rules.get') {
        partialCalls += 1;
        return { ok: true, result: { enabled: false } };
      }
      return { ok: true, result: {} };
    });
    const partial = render(GlobalRulesCard);
    await waitFor(() => expect(partialCalls).toBe(1));
    expect(partial.getByTestId('global-rules-rev').textContent).toBe('rev #0');
    expect(partial.getByTestId('global-rules-byte-counter').textContent?.trim()).toBe('0 / 65536 B');
    expect(partial.container.textContent).not.toContain('NaN');
    expect(partial.container.textContent).not.toContain('undefined');
  });

  it('TC-BF650-FE-02: UTF-8 64 KiB byte counter, pre-flight guards & exact -100010/-100001 server mapping', async () => {
    expect(measureUtf8Bytes('中文规则')).toBe(12);
    expect(validateGlobalRulesDraft('a'.repeat(65537), 65536)).toBe('overflow');
    expect(validateGlobalRulesDraft('bad\u0001char', 65536)).toBe('control_char');
    expect(validateGlobalRulesDraft('x <!-- botflow:agents:begin --> y', 65536)).toBe('marker_collision');

    let setCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'agent.rules.get') return { ok: true, result: { content: '', rev: 1, max_bytes: 65536, mounts: [] } };
      if (req.method === 'agent.rules.set') { setCalls += 1; return { ok: true, result: { rev: 2, mounts: [] } }; }
      return { ok: true, result: {} };
    });

    const view = render(GlobalRulesCard);
    await waitFor(() => expect(view.getByTestId('global-rules-rev').textContent).toBe('rev #1'));
    const ta = view.getByTestId('global-rules-textarea') as HTMLTextAreaElement;
    const saveBtn = view.getByTestId('global-rules-save-btn') as HTMLButtonElement;

    await fireEvent.input(ta, { target: { value: '中文规则' } });
    expect(view.getByTestId('global-rules-byte-counter').textContent?.trim()).toBe('12 / 65536 B');
    expect(saveBtn.disabled).toBe(false);

    await fireEvent.input(ta, { target: { value: '<!-- botflow:agents:begin -->' } });
    expect(saveBtn.disabled).toBe(true);
    expect(view.getByTestId('global-rules-validation-err').textContent).toContain('botflow:agents:begin/end');
    expect(setCalls).toBe(0);

    // Server error code mapping: -100010 is DM_OVERFLOW, -100004 (DM_EXISTS) is NOT overflow, -100001 is DM_INVALID
    mockRpcTransport(async () => ({ ok: false, error: { code: DM_OVERFLOW_CODE, name: 'DM_OVERFLOW', message: 'too large' } }));
    expect(await saveGlobalRules('ok', 1)).toEqual({ ok: false, kind: 'overflow' });

    mockRpcTransport(async () => ({ ok: false, error: { code: -100004, name: 'DM_EXISTS', message: 'exists' } }));
    const existsRes = await saveGlobalRules('ok', 1);
    expect(existsRes.ok).toBe(false);
    if (!existsRes.ok) expect(existsRes.kind).not.toBe('overflow');

    mockRpcTransport(async () => ({ ok: false, error: { code: DM_INVALID_CODE, name: 'DM_INVALID', message: 'embedded marker' } }));
    expect(await saveGlobalRules('ok', 1)).toEqual({ ok: false, kind: 'invalid', markerCollision: true });
  });

  it('TC-BF650-FE-03: desktop primary save round-trip calls 5383 with expected_rev and updates rev & mounts', async () => {
    let sentPayload: Record<string, unknown> | null = null;
    mockRpcTransport(async (req) => {
      if (req.method === 'agent.rules.get') {
        return { ok: true, result: { content: 'v1', rev: 2, max_bytes: 65536, mounts: [{ vendor: 'claude', status: 'uninitialized', rev: 0 }] } };
      }
      if (req.method === 'agent.rules.set') {
        sentPayload = JSON.parse(new TextDecoder().decode(req.bodyBytes)).params as Record<string, unknown>;
        return { ok: true, result: { rev: 3, updated_ms: 1730000001000, updated_by: 'dev-1', mounts: [{ vendor: 'claude', status: 'mounted', rev: 3 }] } };
      }
      return { ok: true, result: {} };
    });

    const view = render(GlobalRulesCard);
    await waitFor(() => expect(view.getByTestId('global-rules-rev').textContent).toBe('rev #2'));
    await fireEvent.input(view.getByTestId('global-rules-textarea'), { target: { value: 'v2 updated' } });
    await fireEvent.click(view.getByTestId('global-rules-save-btn'));

    await waitFor(() => expect(view.getByTestId('global-rules-rev').textContent).toBe('rev #3'));
    expect(sentPayload).toEqual({ content: 'v2 updated', expected_rev: 2 });
    expect(view.getByTestId('global-rules-mount-claude').getAttribute('data-status')).toBe('mounted');
    expect((view.getByTestId('global-rules-save-btn') as HTMLButtonElement).disabled).toBe(true);
    expect(view.getByTestId('global-rules-feedback').textContent).toContain('rev #3');
  });

  it('TC-BF650-FE-04: -207021 conflict parses details/message rev, preserves draft, copy-draft true/false & reload', async () => {
    let getCount = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'agent.rules.get') {
        getCount += 1;
        return {
          ok: true,
          result: getCount === 1
            ? { content: 'base', rev: 5, max_bytes: 65536, mounts: [] }
            : { content: 'remote-latest', rev: 9, max_bytes: 65536, mounts: [] },
        };
      }
      if (req.method === 'agent.rules.set') {
        return {
          ok: false,
          error: { code: -207021, name: 'BF_CHAT_E_RULES_CONFLICT', message: 'rules revision conflict (rev=9)', rev: 9 },
        };
      }
      return { ok: true, result: {} };
    });

    const view = render(GlobalRulesCard);
    await waitFor(() => expect(view.getByTestId('global-rules-rev').textContent).toBe('rev #5'));
    const ta = view.getByTestId('global-rules-textarea') as HTMLTextAreaElement;
    await fireEvent.input(ta, { target: { value: 'my unsaved draft' } });
    await fireEvent.click(view.getByTestId('global-rules-save-btn'));

    await waitFor(() => expect(view.getByTestId('global-rules-conflict-banner').textContent).toContain('rev #9'));
    expect(ta.value).toBe('my unsaved draft');

    // (a) copy-draft returns true
    const copySpy = vi.spyOn(clipboardMod, 'copyTextToClipboard').mockResolvedValueOnce(true);
    await fireEvent.click(view.getByTestId('global-rules-copy-draft-btn'));
    await waitFor(() => expect(view.getByTestId('global-rules-feedback').textContent).toContain('已复制草稿'));
    expect(copySpy).toHaveBeenCalledWith('my unsaved draft');
    expect(ta.value).toBe('my unsaved draft');

    // (b) copy-draft returns false -> honest manual fallback, draft preserved
    copySpy.mockResolvedValueOnce(false);
    await fireEvent.click(view.getByTestId('global-rules-copy-draft-btn'));
    await waitFor(() => expect(view.getByTestId('global-rules-feedback').textContent).toContain('请手动全选复制'));
    expect(ta.value).toBe('my unsaved draft');

    // (c) conflict reload refreshes content & clears conflict banner
    await fireEvent.click(view.getByTestId('global-rules-conflict-reload-btn'));
    await waitFor(() => expect(view.getByTestId('global-rules-rev').textContent).toBe('rev #9'));
    expect(ta.value).toBe('remote-latest');
    expect(view.queryByTestId('global-rules-conflict-banner')).toBeNull();

    // Unit check: message regex fallback when details omits rev
    mockRpcTransport(async () => ({
      ok: false,
      error: { code: -207021, name: 'BF_CHAT_E_RULES_CONFLICT', message: 'conflict current_rev=12' },
    }));
    expect(await saveGlobalRules('x', 5)).toEqual({ ok: false, kind: 'conflict', serverRev: 12 });
  });

  it('TC-BF650-FE-05: ControlOnlyHost, Follower role & runtime -214002 (details + P2-1 primary= message regex)', async () => {
    let setCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'agent.rules.get') return { ok: true, result: { content: 'ro', rev: 1, max_bytes: 65536, mounts: [] } };
      if (req.method === 'agent.rules.set') { setCalls += 1; }
      return { ok: true, result: {} };
    });

    // (a) ControlOnlyHost read-only
    setBfHost({ isControlOnly: true, hostPlatform: 'ipad' });
    const ipadView = render(GlobalRulesCard);
    await waitFor(() => expect(ipadView.getByTestId('global-rules-readonly-banner').textContent).toContain('控制端只读'));
    expect((ipadView.getByTestId('global-rules-textarea') as HTMLTextAreaElement).readOnly).toBe(true);
    expect(ipadView.queryByTestId('global-rules-save-btn')).toBeNull();
    expect(setCalls).toBe(0);
    cleanup();

    // (b) Follower cluster role
    setBfHost({ isControlOnly: false });
    clusterStore.status = { ...clusterStore.status, role: 'FOLLOWER_SYNCED', primaryDeviceId: 'dev-mac', primaryDeviceName: 'MacMini' };
    const folView = render(GlobalRulesCard);
    await waitFor(() => expect(folView.getByTestId('global-rules-readonly-banner').textContent).toContain('MacMini'));
    expect(folView.queryByTestId('global-rules-save-btn')).toBeNull();
    cleanup();

    // (c) Runtime -214002 with live bf_rpc_dispatch_core.c:665 message `primary=dev-primary` (S3 R2 P2-1)
    clusterStore.status = { ...clusterStore.status, role: 'STANDALONE', primaryDeviceId: '', primaryDeviceName: '本机' };
    clusterStore.nodes = [{ deviceId: 'dev-primary', name: 'desktop-win-01-Primary', online: true } as never];
    mockRpcTransport(async (req) => {
      if (req.method === 'agent.rules.get') return { ok: true, result: { content: 'init', rev: 1, max_bytes: 65536, mounts: [] } };
      if (req.method === 'agent.rules.set') {
        return {
          ok: false,
          error: { code: -214002, name: 'BF_SCHED_E_NOT_PRIMARY', message: 'agent.rules.set requires primary (primary=dev-primary)' },
        };
      }
      return { ok: true, result: {} };
    });
    const rtView = render(GlobalRulesCard);
    await waitFor(() => expect(rtView.getByTestId('global-rules-rev').textContent).toBe('rev #1'));
    const ta = rtView.getByTestId('global-rules-textarea') as HTMLTextAreaElement;
    await fireEvent.input(ta, { target: { value: 'follower edit draft' } });
    await fireEvent.click(rtView.getByTestId('global-rules-save-btn'));
    await waitFor(() => expect(rtView.getByTestId('global-rules-readonly-banner').textContent).toContain('desktop-win-01-Primary'));
    expect(ta.value).toBe('follower edit draft');

    // Verify P2-1 ignores case-insensitive 'unknown'
    mockRpcTransport(async () => ({
      ok: false,
      error: { code: -214002, name: 'BF_SCHED_E_NOT_PRIMARY', message: 'agent.rules.set requires primary (primary=unknown)' },
    }));
    expect(await saveGlobalRules('x', 1)).toEqual({ ok: false, kind: 'not_primary', primaryDeviceId: '' });
  });

  it('TC-BF650-FE-06 & 07: DM_PERM secret-blocked zero-echo + PrefsSettingsPane mounts GlobalRulesCard', async () => {
    const fakeSecret = ['sk', 'ant', 'TESTSECRET1234567890'].join('-');
    mockRpcTransport(async (req) => {
      if (req.method === 'agent.rules.get') return { ok: true, result: { content: 'clean', rev: 1, max_bytes: 65536, mounts: [] } };
      if (req.method === 'agent.rules.set') {
        return { ok: false, error: { code: -100008, name: 'DM_PERM', message: `secret blocked: ${fakeSecret}` } };
      }
      return { ok: true, result: {} };
    });

    const view = render(GlobalRulesCard);
    await waitFor(() => expect(view.getByTestId('global-rules-rev').textContent).toBe('rev #1'));
    await fireEvent.input(view.getByTestId('global-rules-textarea'), { target: { value: fakeSecret } });
    await fireEvent.click(view.getByTestId('global-rules-save-btn'));
    await waitFor(() => expect(view.getByTestId('global-rules-feedback').textContent).toContain('安全拦截'));
    expect(view.getByTestId('global-rules-feedback').textContent).not.toContain(fakeSecret);
    expect(clientDiagRing.formatTextReport()).not.toContain(fakeSecret);
    cleanup();

    mockRpcTransport(async (req) => {
      if (req.method === 'agent.rules.get') return { ok: true, result: { content: '', rev: 0, max_bytes: 65536, mounts: [] } };
      return { ok: true, result: {} };
    });
    const prefs = render(PrefsSettingsPane);
    expect(prefs.getByTestId('global-rules-card')).toBeTruthy();
  });
});
