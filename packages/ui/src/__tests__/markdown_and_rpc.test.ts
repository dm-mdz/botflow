import { render } from '@testing-library/svelte';
import { describe, expect, it } from 'vitest';
import { BF_ERRORS, RPC_LINK_IDS } from '@botflow/core/protocol';
import { FRAME_FLAGS } from '@botflow/core/protocol';
import SafeMarkdown from '../components/common/SafeMarkdown.svelte';
import { parseMarkdownBlocks } from '../components/common/markdown_blocks';
import {
  DEFAULT_RPC_TIMEOUT_MS,
  QUOTA_RPC_TIMEOUT_MS,
  rpcClient,
  type RpcTransportRequest,
} from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { mockRpcTransport } from './test_harness';

describe('Markdown BF-267 wide-table wrapper & RPC sensitive frame zeroization', () => {
  it('wraps wide markdown tables in .bf-table-scroll and strips XSS', () => {
    const md = [
      '| Col1 | Col2 | Col3 | Col4 |',
      '| --- | --- | --- | --- |',
      '| A | B | C | D |',
      '',
      '<script>alert(1)</script><img src="x" onerror="alert(2)">',
    ].join('\n');

    const blocks = parseMarkdownBlocks(md, 'light');
    const combinedHtml = blocks.map((b) => b.html).join('\n');
    expect(combinedHtml).not.toContain('<script>');
    expect(combinedHtml).not.toContain('onerror');
    const tableBlock = blocks.find((b) => b.html.includes('<table>'));
    expect(tableBlock?.html).toContain('<div class="bf-md-table-wrap bf-table-scroll"><table>');

    const view = render(SafeMarkdown, { props: { source: md, theme: 'light' } });
    expect(view.container.querySelector('.bf-table-scroll table')).toBeTruthy();
    expect(view.container.querySelector('script')).toBeNull();
    expect(view.container.innerHTML).not.toContain('onerror');
    view.unmount();
  });

  it('sends DM_FRAME_F_SENSITIVE (0x04) and zeroizes payload buffer after callSensitive', async () => {
    let capturedBuf: Uint8Array | null = null;
    let capturedFlags = 0;
    let capturedUrl = '';
    let capturedContentType = '';
    let seenPayloadDuringSend = '';

    mockRpcTransport(async (req: RpcTransportRequest) => {
      capturedBuf = req.bodyBytes;
      capturedFlags = req.frameFlags;
      capturedUrl = req.url;
      capturedContentType = req.headers['Content-Type'];
      seenPayloadDuringSend = new TextDecoder().decode(req.bodyBytes);
      return { ok: true, result: { saved: true } };
    });

    const params: Record<string, unknown> = {
      key: 'demo_vault_item',
      secret_value: 'ephemeral-test-passphrase-001',
    };
    await rpcClient.callSensitive('sec.vault.upsert', params);

    expect(capturedFlags).toBe(FRAME_FLAGS.DM_FRAME_F_SENSITIVE);
    expect(capturedFlags).toBe(0x04);
    expect(capturedUrl).toContain('/rpc/sensitive');
    expect(capturedContentType).toContain('x-bf-frame-flags=sensitive');
    expect(seenPayloadDuringSend).toContain('ephemeral-test-passphrase-001');

    // Buffer must be fully zeroed after callSensitive resolves
    expect(capturedBuf).not.toBeNull();
    expect(Array.from(capturedBuf!).every((b) => b === 0)).toBe(true);
    // Input object keys must be wiped
    expect(Object.keys(params)).toHaveLength(0);
  });

  it('rejects calling sensitive RPC through non-sensitive call() and applies 28s timeout for quota', async () => {
    await expect(
      rpcClient.call('sec.vault.submit', { secret_value: 'blocked' })
    ).rejects.toThrow(/DM_FRAME_F_SENSITIVE/);

    const timeouts: Record<string, number> = {};
    mockRpcTransport(async (req) => {
      timeouts[req.method] = req.timeoutMs;
      return { ok: true, result: {} };
    });

    await rpcClient.call('dm.ping', {});
    await rpcClient.call('acct.quota.probe', { vendor: 'agy' });
    expect(timeouts['dm.ping']).toBe(DEFAULT_RPC_TIMEOUT_MS);
    expect(timeouts['acct.quota.probe']).toBe(QUOTA_RPC_TIMEOUT_MS);
  });

  it('triggers chat.snapshot (5914) on REPLAY_GAP push frame', async () => {
    let snapshotLinkId = 0;
    mockRpcTransport(async (req) => {
      snapshotLinkId = req.linkId;
      return { ok: true, result: { projects: [], bots: [] } };
    });

    let callbackHit = false;
    const unsub = pushRouter.onSnapshot(() => {
      callbackHit = true;
    });

    try {
      await pushRouter.handleMessage({
        topic: TOPICS.TOPIC_MSG,
        gap: true,
        errorCode: BF_ERRORS.BF_PUSH_E_REPLAY_GAP,
        payload: {},
      });
      expect(snapshotLinkId).toBe(RPC_LINK_IDS['chat.snapshot']);
      expect(snapshotLinkId).toBe(5914);
      expect(callbackHit).toBe(true);
    } finally {
      unsub();
    }
  });
});
