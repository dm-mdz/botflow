import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import { connStore } from '../bindings/conn.svelte';
import { terminalSessionsStore } from '../bindings/terminal_sessions.svelte';
import TerminalTab from '../components/workbench/workbench/TerminalTab.svelte';
import { mockRpcTransport } from './test_harness';

afterEach(() => {
  terminalSessionsStore.resetAll();
});

describe('BF-530 UI: TerminalTab PTY session reuse across tab switches', () => {
  it('TC-L1-24: reuses term_id=101 across 5 unmount/remount cycles with only 1 tool.term.open and cleans up on explicit close', async () => {
    connStore.status = 'connected';
    let openCalls = 0;
    let historyCalls = 0;
    const closedIds: number[] = [];

    mockRpcTransport(async (req) => {
      const body =
        req.bodyBytes.byteLength > 0
          ? (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> })
          : {};
      if (req.method === 'tool.term.open') {
        openCalls += 1;
        return { ok: true, result: { term_id: 100 + openCalls } };
      }
      if (req.method === 'tool.term.history') {
        historyCalls += 1;
        return { ok: true, result: { raw_ring: 'ready\n' } };
      }
      if (req.method === 'tool.term.close') {
        closedIds.push(Number(body.params?.term_id ?? 0));
        return { ok: true, result: { ok: true } };
      }
      return { ok: true, result: { ok: true } };
    });

    // Initial mount opens term 101
    let view = render(TerminalTab, { projId: 7 });
    await waitFor(() => expect(openCalls).toBe(1));
    await waitFor(() => expect(screen.getByTestId('term-viewport')).toBeTruthy());
    view.unmount();

    // Switch away and back 5 times -> strictly reuses term 101 without calling tool.term.open again
    for (let i = 0; i < 5; i += 1) {
      view = render(TerminalTab, { projId: 7 });
      await waitFor(() => expect(screen.getByTestId('term-viewport')).toBeTruthy());
      expect(openCalls).toBe(1);
      if (i < 4) view.unmount();
    }

    expect(historyCalls).toBeGreaterThanOrEqual(5);

    // Explicit close invokes tool.term.close(101) and clears cached project state
    await fireEvent.click(screen.getByTestId('term-close-btn'));
    await waitFor(() => expect(closedIds).toContain(101));
    expect(terminalSessionsStore.get(7)).toBeNull();
    view.unmount();
  });
});
