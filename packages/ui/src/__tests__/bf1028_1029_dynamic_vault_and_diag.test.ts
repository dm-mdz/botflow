// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { formatDynamicToolStepTitle, sanitizeDisplayPaths } from '../lib/tool_step_title';
import { buildDynamicTaskState, fetchBotDynamicFeed } from '../components/workbench/workbench/bot_dynamic_model';
import ClientDiagCard from '../components/settings/settings/ClientDiagCard.svelte';
import VaultSettingsPane from '../components/settings/settings/VaultSettingsPane.svelte';
import { clientDiagRing } from '../lib/client_diag_ring';
import { assertTargetFilesZeroCssIssues } from './css_isolation_audit';
import { mockRpcTransport, resetTestHarness } from './test_harness';

const UI_SRC_ROOT = path.resolve(process.cwd(), 'src');
const readUi = (rel: string): string => fs.readFileSync(path.join(UI_SRC_ROOT, rel), 'utf8');

describe('BF-1028 (Dynamic Path Sanitization), BF-1029 (Vault 360dp Wrap) & ClientDiagCard Real Platform', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    clientDiagRing.reset();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    vi.restoreAllMocks();
  });

  it('BF-1028-T1: sanitizeDisplayPaths strips multi-level relative & Unix/Windows host paths while preserving :line and clean relative paths', () => {
    const deepRel = ['..', '..', '..', '..', '..', '..', 'Users', 'example', 'repo', 'packages', 'ui', 'src', 'App.svelte:42'].join('/');
    const deepRelHomeFile = ['..', '..', '..', '..', '..', '..', 'Users', 'example', 'secret.txt'].join('/');
    const unixUsers = ['', 'Users', 'example', 'work', 'project', 'src', 'main.c:108'].join('/');
    const unixVol = ['', 'Volumes', 'SSD', 'Developer', 'Projects', 'BotFlow', 'src', 'core.c:19:4'].join('/');
    const unixPrivVar = ['', 'private', 'var', 'folders', 'nr', 'hash1234', 'T', 'diag.log'].join('/');
    const unixHome = ['', 'home', 'example', 'docs', 'guide.md'].join('/');
    const winUsers = ['C:', 'Users', 'example', 'workspace', 'src', 'index.ts:27'].join('\\');

    expect(sanitizeDisplayPaths(`读取 ${deepRel}`)).toBe('读取 …/src/App.svelte:42');
    expect(sanitizeDisplayPaths(deepRelHomeFile)).toBe('secret.txt');
    expect(sanitizeDisplayPaths(unixUsers)).toBe('…/src/main.c:108');
    expect(sanitizeDisplayPaths(unixVol)).toBe('…/src/core.c:19:4');
    expect(sanitizeDisplayPaths(unixPrivVar)).toBe('diag.log');
    expect(sanitizeDisplayPaths(unixHome)).toBe('…/docs/guide.md');
    expect(sanitizeDisplayPaths(winUsers)).toBe('…/src/index.ts:27');
    expect(sanitizeDisplayPaths('../../foo.ts')).toBe('foo.ts');
    expect(sanitizeDisplayPaths('../../../pkg/util.ts:7')).toBe('…/pkg/util.ts:7');

    // Never leaks ../../.. or user/volume prefix
    for (const sample of [deepRel, deepRelHomeFile, unixUsers, unixVol, unixPrivVar, unixHome, winUsers]) {
      const cleaned = sanitizeDisplayPaths(sample);
      expect(cleaned).not.toContain('../..');
      expect(cleaned).not.toContain('example');
      expect(cleaned).not.toContain('Volumes');
      expect(cleaned).not.toContain('private/var');
    }

    // Preserves clean workspace relative paths & URLs
    expect(sanitizeDisplayPaths('src/app.ts')).toBe('src/app.ts');
    expect(sanitizeDisplayPaths('https://example.com/Users/profile')).toBe('https://example.com/Users/profile');
  });

  it('BF-1028-T2: formatDynamicToolStepTitle, fetchBotDynamicFeed & buildDynamicTaskState sanitize all Dynamic step titles', async () => {
    const rawHostFile = ['', 'Users', 'example', 'Developer', 'BotFlow', 'packages', 'ui', 'src', 'VaultSettingsPane.svelte:320'].join('/');
    const rawRelFile = ['..', '..', '..', '..', 'Users', 'example', 'repo', 'tools', 'verify.mjs:88'].join('/');

    expect(formatDynamicToolStepTitle({ name: 'read_file', summary: rawHostFile })).toBe(
      '读取文件 · …/src/VaultSettingsPane.svelte:320',
    );
    expect(formatDynamicToolStepTitle({ title: `检查 ${rawRelFile}` })).toBe('检查 …/tools/verify.mjs:88');

    mockRpcTransport(async (req) => {
      if (req.method === 'bot.dynamic.list') {
        return {
          ok: true,
          result: {
            items: [
              { id: 1, kind: 'task', bot_id: 9, title: `修复 ${rawHostFile}`, status: 'IN_PROGRESS', ts_ms: 1700000000000 },
              { id: 2, kind: 'turn', bot_id: 9, summary: `校验 ${rawRelFile}`, status: 'DONE', ts_ms: 1700000000100 },
            ],
            next_cursor: null,
            has_more: false,
          },
        };
      }
      return { ok: true, result: {} };
    });

    const feed = await fetchBotDynamicFeed({ projId: 1, botId: 9 });
    expect(feed.items.map((x) => x.title)).toEqual([
      '修复 …/src/VaultSettingsPane.svelte:320',
      '校验 …/tools/verify.mjs:88',
    ]);

    const state = buildDynamicTaskState({
      projId: 1,
      bot: { id: 9, projId: 1, name: 'Worker', role: 'worker' } as never,
      isBusy: true,
      formalTasks: [
        {
          id: 501,
          projId: 1,
          title: `清理 ${rawHostFile}`,
          status: 'PENDING',
          assigneeBotId: 9,
          updatedAtMs: 1700000000000,
        } as never,
      ],
      activeStreams: [
        {
          turnId: 77,
          turnUid: 'tu_77',
          convId: 88,
          botId: 9,
          activeMsgId: 0,
          activeConvSeq: 0,
          active: true,
          phase: 'thinking',
          phaseLabel: '',
          startedAtMs: 1700000000000,
          plan: [
            { id: 'p1', title: `执行 ${rawRelFile}`, status: 'in_progress' },
          ],
          contextUsed: 0,
          contextSize: 0,
          contextRatio: 0,
          ttftMs: 0,
          tps: 0,
          cacheHitRate: 0,
        },
      ],
      pendingTodos: [],
      conversations: [{ id: 88, projId: 1, title: 'DM', memberBotIds: [9], isGroup: false, dissolved: false, unreadCount: 0 }],
      listMsgsByConv: () => [],
    });

    expect(state.turnSteps[0]?.title).toBe('执行 …/tools/verify.mjs:88');
    expect(state.formalTasks[0]?.title).toBe('清理 …/src/VaultSettingsPane.svelte:320');
    expect(state.currentTask?.detail).toBe('执行 …/tools/verify.mjs:88');
  });

  it('BF-1029: VaultSettingsPane adds .bf-vsp-user/.bf-vsp-ref with title tooltip & CSS enforces narrow-card 64-char username wrapping with 0 CSS issues', async () => {
    const longUser64 = 'architect_enterprise_vault_unbroken_identifier_64chars_012345678';
    expect(longUser64.length).toBe(64);

    mockRpcTransport(async (req) => {
      if (req.method === 'sec.vault.list') {
        return {
          ok: true,
          result: {
            items: [
              {
                ref_id: 'vault_ref_long_username_001',
                scope: 'https://enterprise-sso.internal.example.com/auth',
                username: longUser64,
                note: '360dp 竖屏长账号自动换行验证',
                source: 'manual',
                updated_ms: 1700000000000,
              },
            ],
          },
        };
      }
      return { ok: true, result: { items: [] } };
    });

    const view = render(VaultSettingsPane);
    await waitFor(() => {
      const userEl = view.container.querySelector('.bf-vsp-user') as HTMLElement | null;
      expect(userEl).toBeTruthy();
      expect(userEl?.textContent).toBe(longUser64);
      expect(userEl?.getAttribute('title')).toBe(longUser64);
      const refEl = view.container.querySelector('.bf-vsp-ref') as HTMLElement | null;
      expect(refEl).toBeTruthy();
      expect(refEl?.textContent).toBe('vault_ref_long_username_001');
    });
    view.unmount();

    const vaultCss = readUi('components/settings/settings/vault_settings_pane.css');
    expect(vaultCss).toMatch(/\.bf-vsp\s+\.bf-st-card\s*\{[^}]*min-width:\s*0;[^}]*max-width:\s*100%;/s);
    expect(vaultCss).toMatch(
      /\.bf-vsp-user,\s*\.bf-vsp-ref,\s*\.bf-vsp-table\s+td\s*>\s*div,\s*\.bf-vsp-table\s+\.bf-st-mono\s*\{[^}]*max-width:\s*100%;[^}]*min-width:\s*0;[^}]*overflow-wrap:\s*anywhere;[^}]*word-break:\s*break-word;[^}]*white-space:\s*normal;/s,
    );

    const iso = assertTargetFilesZeroCssIssues(UI_SRC_ROOT, [
      'components/settings/settings/vault_settings_pane.css',
    ]);
    expect(iso.collisionsInvolvingTargets).toEqual([]);
    expect(iso.globalInCssInTargets).toEqual([]);
    expect(iso.orphansInTargets).toEqual([]);
  });

  it('ClientDiagCard reports real getHostPlatform() across ios, ipad, harmonyos, android, android_tablet & desktop', async () => {
    const diagSrc = readUi('components/settings/settings/ClientDiagCard.svelte');
    expect(diagSrc).toContain('getHostPlatform');
    expect(diagSrc).not.toContain('isTouchTabletHost');

    const origClip = Object.getOwnPropertyDescriptor(navigator, 'clipboard');
    Object.defineProperty(navigator, 'clipboard', { value: undefined, configurable: true });
    (document as unknown as { execCommand: (cmd: string) => boolean }).execCommand = vi.fn(() => false);

    const cases: Array<{ host: Record<string, unknown>; expectedClient: string }> = [
      { host: { isControlOnly: true, hostPlatform: 'ios' }, expectedClient: 'ios' },
      { host: { isControlOnly: true, hostPlatform: 'ipad' }, expectedClient: 'ipad' },
      { host: { isControlOnly: true, hostPlatform: 'harmonyos' }, expectedClient: 'harmonyos' },
      { host: { isControlOnly: true, hostPlatform: 'android' }, expectedClient: 'android' },
      { host: { isControlOnly: true, hostPlatform: 'android_tablet' }, expectedClient: 'android_tablet' },
      { host: { isControlOnly: false, hostPlatform: 'desktop' }, expectedClient: 'desktop' },
    ];

    for (const c of cases) {
      (window as unknown as { bfHost?: unknown }).bfHost = c.host;
      const view = render(ClientDiagCard);
      await tick();
      await fireEvent.click(screen.getByTestId('diag-copy-btn'));
      await waitFor(() => {
        const box = screen.getByTestId('diag-manual-copy-box') as HTMLTextAreaElement;
        expect(box.value).toContain(`client=${c.expectedClient}`);
      });
      view.unmount();
    }

    if (origClip) Object.defineProperty(navigator, 'clipboard', origClip);
  });
});
