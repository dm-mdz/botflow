import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { beforeEach, describe, expect, it } from 'vitest';
import { BF_ERRORS } from '@botflow/core/protocol';
import { RpcError, rpcClient } from '../rpc/client';
import { connStore } from '../bindings/conn.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import HarnessInstallCard from '../components/settings/settings/HarnessInstallCard.svelte';
import TerminalTab from '../components/workbench/workbench/TerminalTab.svelte';
import { formatTerminalOpenError } from '../components/workbench/workbench/term_errors';
import { mockRpcTransport } from './test_harness';

describe('BF-310: Terminal BF_PROC_E_BAD_CWD friendly error formatting', () => {
  beforeEach(() => {
    connStore.status = 'connected';
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'proj-missing',
        name: 'MissingDirProj',
        description: '',
        workspacePath: '/tmp/nonexistent-workspace',
        archived: false,
        managerBotId: null,
        stages: [],
        homeModulesOrder: [],
      },
    ];
  });

  it('formatTerminalOpenError handles structured missing_cwd, English message, enum-only, and no-path cases without leaking enum name', () => {
    const rpcErr = new RpcError('tool.term.open', {
      code: BF_ERRORS.BF_PROC_E_BAD_CWD,
      name: 'BF_PROC_E_BAD_CWD',
      message: 'Workspace working directory does not exist: /tmp/deleted-dir',
      missing_cwd: '/tmp/deleted-dir',
      proj_id: 1,
    });
    expect(rpcErr.missing_cwd).toBe('/tmp/deleted-dir');
    expect(rpcErr.details?.missing_cwd).toBe('/tmp/deleted-dir');
    expect(rpcErr.details?.proj_id).toBe(1);

    const msg1 = formatTerminalOpenError(rpcErr);
    expect(msg1).toBe('工作区目录不存在：/tmp/deleted-dir，请检查或重新选择项目目录');
    expect(msg1).not.toContain('BF_PROC_E_BAD_CWD');

    const msgFromEnglish = formatTerminalOpenError(
      new Error('Workspace working directory does not exist: /tmp/parsed-from-msg'),
    );
    expect(msgFromEnglish).toBe('工作区目录不存在：/tmp/parsed-from-msg，请检查或重新选择项目目录');
    expect(msgFromEnglish).not.toContain('BF_PROC_E_BAD_CWD');

    const msgEnumWithFallback = formatTerminalOpenError(
      new Error('BF_PROC_E_BAD_CWD'),
      '/tmp/fallback-dir',
    );
    expect(msgEnumWithFallback).toBe('工作区目录不存在：/tmp/fallback-dir，请检查或重新选择项目目录');
    expect(msgEnumWithFallback).not.toContain('BF_PROC_E_BAD_CWD');

    const msgEnumNoPath = formatTerminalOpenError(new Error('BF_PROC_E_BAD_CWD'));
    expect(msgEnumNoPath).toBe('工作区目录不存在，请检查或重新选择项目目录');
    expect(msgEnumNoPath).not.toContain('BF_PROC_E_BAD_CWD');
  });

  it('rpcClient preserves missing_cwd and details from error payload', async () => {
    mockRpcTransport(async () => ({
      ok: false,
      error: {
        code: BF_ERRORS.BF_PROC_E_BAD_CWD,
        name: 'BF_PROC_E_BAD_CWD',
        message: 'Workspace working directory does not exist: /tmp/rpc-missing',
        missing_cwd: '/tmp/rpc-missing',
        proj_id: 9,
      },
    }));

    let caught: unknown = null;
    try {
      await rpcClient.call('tool.term.open', { proj_id: 9 });
    } catch (err) {
      caught = err;
    }
    expect(caught).toBeInstanceOf(RpcError);
    const rpcErr = caught as RpcError;
    expect(rpcErr.code).toBe(BF_ERRORS.BF_PROC_E_BAD_CWD);
    expect(rpcErr.errorName).toBe('BF_PROC_E_BAD_CWD');
    expect(rpcErr.missing_cwd).toBe('/tmp/rpc-missing');
    expect(rpcErr.details?.proj_id).toBe(9);
  });

  it('TerminalTab renders friendly Chinese error with missing_cwd and hides BF_PROC_E_BAD_CWD', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.term.open') {
        return {
          ok: false,
          error: {
            code: BF_ERRORS.BF_PROC_E_BAD_CWD,
            name: 'BF_PROC_E_BAD_CWD',
            message: 'Workspace working directory does not exist: /tmp/gone-folder',
            missing_cwd: '/tmp/gone-folder',
            proj_id: 1,
          },
        };
      }
      return { ok: true, result: { ok: true } };
    });

    const { container } = render(TerminalTab, { projId: 1, workdir: '/tmp/gone-folder' });

    await waitFor(() => {
      expect(
        screen.getByText('工作区目录不存在：/tmp/gone-folder，请检查或重新选择项目目录'),
      ).toBeTruthy();
    });
    expect(container.textContent).not.toContain('BF_PROC_E_BAD_CWD');
  });

  it('TerminalTab renders friendly Chinese error when backend returns enum name only', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.term.open') {
        return {
          ok: false,
          error: {
            code: BF_ERRORS.BF_PROC_E_BAD_CWD,
            name: 'BF_PROC_E_BAD_CWD',
            message: 'BF_PROC_E_BAD_CWD',
          },
        };
      }
      return { ok: true, result: { ok: true } };
    });

    const { container } = render(TerminalTab, { projId: 1, workdir: '/tmp/enum-only-cwd' });

    await waitFor(() => {
      expect(
        screen.getByText('工作区目录不存在：/tmp/enum-only-cwd，请检查或重新选择项目目录'),
      ).toBeTruthy();
    });
    expect(container.textContent).not.toContain('BF_PROC_E_BAD_CWD');
  });

  it('HarnessInstallCard formats BF_PROC_E_BAD_CWD cleanly on tool.term.open failure', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.diag.harness') {
        return {
          ok: true,
          result: {
            harnesses: [{ vendor: 'claude', exe_name: 'claude', status: 'missing', version: '-' }],
          },
        };
      }
      if (req.method === 'acct.env.check') {
        return { ok: true, result: { conflicts: [] } };
      }
      if (req.method === 'tool.term.open') {
        return {
          ok: false,
          error: {
            code: BF_ERRORS.BF_PROC_E_BAD_CWD,
            name: 'BF_PROC_E_BAD_CWD',
            message: 'Workspace working directory does not exist: /tmp/harness-missing',
            missing_cwd: '/tmp/harness-missing',
            proj_id: 1,
          },
        };
      }
      return { ok: true, result: { ok: true } };
    });

    const { container } = render(HarnessInstallCard);
    await waitFor(() => {
      expect(screen.getByTestId('harness-install-claude')).toBeTruthy();
    });

    await fireEvent.click(screen.getByTestId('harness-install-claude'));

    await waitFor(() => {
      const errEl = screen.getByTestId('harness-term-error');
      expect(errEl.textContent).toBe(
        '工作区目录不存在：/tmp/harness-missing，请检查或重新选择项目目录',
      );
    });
    expect(container.textContent).not.toContain('BF_PROC_E_BAD_CWD');
  });
});
