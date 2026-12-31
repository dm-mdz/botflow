// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { routerStore } from '../bindings/router.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import McpConnectionsSection from '../components/workbench/tools/McpConnectionsSection.svelte';
import CompactShell from '../shells/compact/CompactShell.svelte';
import { assertTargetFilesZeroCssIssues } from './css_isolation_audit';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

const UI_SRC_ROOT = path.resolve(process.cwd(), 'src');
const readUi = (rel: string): string => fs.readFileSync(path.join(UI_SRC_ROOT, rel), 'utf8');

describe('P1 BF-1054 (Approvals Badge Dedup + Project Scope) & P1 BF-1055 (MCP Portrait Path Wrap)', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    mockHostBridge(null);
    mockRpcTransport(async () => ({ ok: true, result: {} }));
    workspaceStore.projects = [
      { id: 1, projUid: 'p1', name: 'Proj A', description: '', workspacePath: '/workspace/a', archived: false, managerBotId: 10, stages: [], homeModulesOrder: [] },
      { id: 2, projUid: 'p2', name: 'Proj B', description: '', workspacePath: '/workspace/b', archived: false, managerBotId: 20, stages: [], homeModulesOrder: [] },
    ];
    routerStore.projId = 1;
    routerStore.activePane = 'home';
    routerStore.convId = 0;
  });

  afterEach(() => {
    cleanup();
    mockHostBridge(null);
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('BF-1054 + BF-1185: CompactShell pendingApprovalsCount deduplicates decision-mirror todos & tracks global pending SSOT across all projects identically to BotSidebar & ApprovalsCenterPane', async () => {
    tasksStore.decisions = [
      { id: 501, decisionUid: 'dec-501', projId: 1, botId: 10, title: 'Decision in Proj 1', question: 'Proceed?', status: 'OPEN', options: ['Yes', 'No'], createdAtMs: 1000 } as never,
      { id: 502, decisionUid: 'dec-502', projId: 2, botId: 20, title: 'Decision in Proj 2', question: 'Other?', status: 'OPEN', options: ['Yes'], createdAtMs: 1001 } as never,
      { id: 503, decisionUid: 'dec-503', projId: 1, botId: 10, title: 'Closed decision', question: 'Done', status: 'RESOLVED', options: ['Yes'], createdAtMs: 1002 } as never,
    ];
    todosStore.items = [
      // Mirror todo of OPEN decision 501 -> MUST NOT double-count!
      { id: 'dec:501', projId: 1, convId: 10, botId: 10, kind: 'decision', title: 'Decision in Proj 1', detail: '', createdAtMs: 1000, decisionId: 501 } as never,
      // Genuine pending approval in active Proj 1 -> counts (1)
      { id: 'todo-p1', projId: 1, convId: 10, botId: 10, kind: 'approval', title: 'Approve deploy', detail: '', createdAtMs: 1003 } as never,
      // Pending approval in OTHER Proj 2 -> included in BF-1185 global SSOT badge!
      { id: 'todo-p2', projId: 2, convId: 20, botId: 20, kind: 'approval', title: 'Other proj todo', detail: '', createdAtMs: 1004 } as never,
    ];

    const view = render(CompactShell);
    await tick();
    // Global SSOT (BF-1185): 2 OPEN decisions (501, 502) + 2 non-mirror todos (todo-p1, todo-p2) = 4 (mirror dec:501 deduped, NOT 5!)
    const badge = screen.getByTestId('phone-nav-approvals-badge');
    expect(badge.textContent?.trim()).toBe('4');

    // Switching active project to Proj 2 keeps identical global SSOT count = 4
    routerStore.projId = 2;
    await tick();
    expect(screen.getByTestId('phone-nav-approvals-badge').textContent?.trim()).toBe('4');

    // Clear Proj 2 decision -> drops globally from 4 to 3
    tasksStore.decisions = tasksStore.decisions.filter((d) => d.id !== 502);
    await tick();
    expect(screen.getByTestId('phone-nav-approvals-badge').textContent?.trim()).toBe('3');
    view.unmount();
  });

  it('BF-1055: McpConnectionsSection wraps long portrait command paths cleanly inside 393px cards with 0 CSS isolation issues', () => {
    const longPath = '/Applications/BotFlow.app/Contents/Resources/sidecars/cua-driver/bin/darwin-arm64/cua-driver --stdio --workspace=/workspace/very/deep/nested/path';
    const view = render(McpConnectionsSection, {
      mcpList: [
        {
          id: 'mcp-cua',
          name: 'cua-driver',
          command: longPath,
          args: [],
          transport: 'stdio',
          projId: 'all',
          scope: 'all',
          enabled: true,
          source: 'local',
        },
      ],
      onUpdateMcp: vi.fn(),
    });

    const rowMain = view.container.querySelector('.bf-row .bf-row-main');
    const cmdEl = view.container.querySelector('.bf-row .bf-cmd');
    expect(rowMain).toBeTruthy();
    expect(cmdEl?.textContent).toBe(longPath);

    const svelteSrc = readUi('components/workbench/tools/McpConnectionsSection.svelte');
    expect(svelteSrc).toMatch(/\.bf-row-main\s*\{[^}]*min-width:\s*0;[^}]*flex:\s*1 1 0%;[^}]*max-width:\s*100%;/s);
    expect(svelteSrc).toMatch(/\.bf-cmd\s*\{[^}]*display:\s*block;[^}]*max-width:\s*100%;[^}]*overflow-wrap:\s*anywhere;[^}]*word-break:\s*break-word;[^}]*white-space:\s*pre-wrap;/s);

    const sharedCss = readUi('components/workbench/tools/tools_shared.css');
    expect(sharedCss).toMatch(/\.bf-tools-card\s*\{[^}]*min-width:\s*0;[^}]*max-width:\s*100%;/s);

    const iso = assertTargetFilesZeroCssIssues(UI_SRC_ROOT, [
      'components/workbench/tools/McpConnectionsSection.svelte',
      'components/workbench/tools/tools_shared.css',
    ]);
    expect(iso.collisionsInvolvingTargets).toEqual([]);
    expect(iso.globalInCssInTargets).toEqual([]);
    view.unmount();
  });
});
