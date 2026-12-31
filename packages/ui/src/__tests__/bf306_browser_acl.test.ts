import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { beforeEach, describe, expect, it } from 'vitest';
import { workspaceStore } from '../bindings/workspace.svelte';
import BrowserTab from '../components/workbench/workbench/BrowserTab.svelte';
import { mockRpcTransport } from './test_harness';

interface MockAclRow {
  id: number;
  proj_id: number;
  mode: 'whitelist' | 'blacklist';
  pattern: string;
  enabled: boolean;
}

function createAclMockBackend(initial: MockAclRow[]) {
  let nextId = initial.reduce((max, r) => Math.max(max, r.id), 0) + 1;
  let rows: MockAclRow[] = initial.map((r) => ({ ...r }));
  const calls: Array<{ method: string; params: Record<string, unknown> }> = [];

  mockRpcTransport(async (req) => {
    const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
      params?: Record<string, unknown>;
    };
    const params = body.params ?? {};
    calls.push({ method: req.method, params });

    if (req.method === 'tool.browser.acl.list') {
      const pid = Number(params.proj_id ?? 0);
      const filtered = pid > 0 ? rows.filter((r) => r.proj_id === pid) : rows;
      return { ok: true, result: { rules: filtered.map((r) => ({ ...r })) } };
    }

    if (req.method === 'tool.browser.acl.set') {
      const id = Number(params.id ?? 0);
      const projId = Number(params.proj_id ?? 0);
      const mode = params.mode === 'blacklist' ? 'blacklist' : 'whitelist';
      const pattern = String(params.pattern ?? '');
      const enabled = params.enabled !== false;

      if (id > 0) {
        rows = rows.map((r) =>
          r.id === id ? { ...r, proj_id: projId || r.proj_id, mode, pattern, enabled } : r,
        );
        return { ok: true, result: { ok: true, id } };
      }
      const createdId = nextId++;
      rows = [...rows, { id: createdId, proj_id: projId, mode, pattern, enabled }];
      return { ok: true, result: { ok: true, id: createdId } };
    }

    if (req.method === 'tool.browser.acl.delete') {
      const id = Number(params.id ?? 0);
      rows = rows.filter((r) => r.id !== id);
      return { ok: true, result: { ok: true, id, deleted_id: id } };
    }

    return { ok: true, result: { ok: true } };
  });

  return {
    calls,
    getRows: () => rows,
  };
}

describe('BF-306: Browser URL ACL full CRUD', () => {
  beforeEach(() => {
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'proj-alpha',
        name: 'Alpha 项目',
        description: '',
        workspacePath: '/tmp/proj-alpha',
        archived: false,
        managerBotId: null,
        stages: [],
        homeModulesOrder: [],
      },
      {
        id: 2,
        projUid: 'proj-beta',
        name: 'Beta 项目',
        description: '',
        workspacePath: '/tmp/proj-beta',
        archived: false,
        managerBotId: null,
        stages: [],
        homeModulesOrder: [],
      },
    ];
  });

  it('BrowserTab ACL panel sends id (not rule_id), supports inline edit and delete', async () => {
    const backend = createAclMockBackend([
      { id: 31, proj_id: 1, mode: 'whitelist', pattern: 'https://api.internal/*', enabled: true },
    ]);

    render(BrowserTab, { projId: 1 });

    await fireEvent.click(screen.getByTestId('browser-acl-badge'));
    await waitFor(() => {
      expect(screen.getByText('https://api.internal/*')).toBeTruthy();
    });

    // Toggle rule #31 sends id (never rule_id)
    await fireEvent.click(screen.getByTestId('browser-acl-toggle-31'));
    await waitFor(() => {
      const toggleCall = backend.calls.find(
        (c) => c.method === 'tool.browser.acl.set' && c.params.id === 31 && c.params.enabled === false,
      );
      expect(toggleCall).toBeTruthy();
      expect(toggleCall?.params).not.toHaveProperty('rule_id');
    });

    // Inline edit rule #31
    await fireEvent.click(screen.getByTestId('browser-acl-edit-31'));
    await fireEvent.change(screen.getByTestId('browser-acl-edit-mode-31'), {
      target: { value: 'blacklist' },
    });
    await fireEvent.input(screen.getByTestId('browser-acl-edit-pattern-31'), {
      target: { value: 'https://deny.internal/*' },
    });
    await fireEvent.click(screen.getByTestId('browser-acl-edit-save-31'));

    await waitFor(() => {
      expect(screen.getByText('https://deny.internal/*')).toBeTruthy();
    });

    // Delete rule #31
    await fireEvent.click(screen.getByTestId('browser-acl-delete-31'));
    await waitFor(() => {
      expect(screen.queryByText('https://deny.internal/*')).toBeNull();
    });
    expect(
      backend.calls.some(
        (c) => c.method === 'tool.browser.acl.delete' && c.params.id === 31 && c.params.proj_id === 1,
      ),
    ).toBe(true);
  });
});
