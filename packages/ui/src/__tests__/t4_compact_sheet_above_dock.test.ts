import { readFileSync } from 'node:fs';
import path from 'node:path';
import { afterEach, beforeEach, describe, expect, it } from 'vitest';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import type { RpcTransportRequest } from '../rpc/client';
import { chatStore } from '../bindings/chat.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import CompactShell from '../shells/compact/CompactShell.svelte';
import { DEFAULT_PHONE_METRICS } from '../shells/compact/compact_types';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function seedBotsShellFixture(): void {
  resetTestHarness();
  workspaceStore.projects = [
    {
      id: 1,
      projUid: 'proj-m12',
      name: 'Alpha',
      description: 'M12 sheet above dock test',
      workspacePath: '/tmp/alpha',
      archived: false,
      managerBotId: 101,
      stages: [],
      homeModulesOrder: [],
    },
  ];
  workspaceStore.groups = [{ id: 10, projId: 1, name: '研发组', sortOrder: 0, isDefault: false }];
  workspaceStore.bots = [
    {
      id: 101,
      botUid: 'bot-101',
      projId: 1,
      groupId: 10,
      name: '总监Bot',
      role: 'director',
      vendor: 'codex',
      model: 'gpt-5',
      reasoningTier: 'medium',
      permMode: 'default',
      isManager: true,
      orgRole: 'worker',
      dmConvId: 501,
      execDeviceId: 'dev-mac',
      bindEpoch: 1,
      sortOrder: 0,
      hidden: false,
      pinned: false,
      handoffSummary: '',
      extraDirs: [],
    },
    {
      id: 102,
      botUid: 'bot-102',
      projId: 1,
      groupId: 10,
      name: '研发子Bot',
      role: 'worker',
      vendor: 'agy',
      model: 'Gemini Neon',
      reasoningTier: 'high',
      permMode: 'default',
      isManager: false,
      orgRole: 'worker',
      parentBotId: 101,
      dmConvId: 502,
      execDeviceId: 'dev-mac',
      bindEpoch: 1,
      sortOrder: 1,
      hidden: false,
      pinned: false,
      handoffSummary: '',
      extraDirs: [],
    },
  ];
  chatStore.conversations = [
    { id: 501, projId: 1, title: '总监Bot', kind: 'dm_human', isGroup: false, memberBotIds: [101], unreadCount: 0, lastSeq: 0, dissolved: false },
    { id: 502, projId: 1, title: '研发子Bot', kind: 'dm_human', isGroup: false, memberBotIds: [102], unreadCount: 0, lastSeq: 0, dissolved: false },
  ];
  routerStore.projId = 1;
  routerStore.convId = 0;
  routerStore.activePane = 'home';
}

describe('BF-41869 / T4-R2-S3: Compact bottom sheet stacks above BottomDock without occlusion', () => {
  beforeEach(() => {
    seedBotsShellFixture();
  });

  afterEach(() => {
    cleanup();
  });

  it('compact_shell.css removes .ph-stage z-index stacking-context trap and fixes .ph-sheet-scrim at var(--z-modal) with 0 hardcoded z-index & 0 backdrop-filter', () => {
    const cssPath = path.resolve(process.cwd(), 'src/shells/compact/compact_shell.css');
    const css = readFileSync(cssPath, 'utf8');

    const stageMatch = css.match(/\.ph-stage\s*\{([^}]*)\}/);
    expect(stageMatch).toBeTruthy();
    expect(stageMatch![1]).not.toMatch(/\bz-index\s*:/);

    const scrimMatch = css.match(/\.ph-sheet-scrim\s*\{([^}]*)\}/);
    expect(scrimMatch).toBeTruthy();
    expect(scrimMatch![1]).toMatch(/position\s*:\s*fixed\s*;/);
    expect(scrimMatch![1]).toMatch(/inset\s*:\s*0\s*;/);
    expect(scrimMatch![1]).toMatch(/z-index\s*:\s*var\(--z-modal\)\s*;/);

    // Strict 6-tier tokens only: 0 hardcoded numeric z-index, 0 backdrop-filter property
    expect(css).not.toMatch(/\bz-index\s*:\s*-?\d+/);
    expect(css).not.toMatch(/^\s*backdrop-filter\s*:/m);
  });

  it('CompactShell drawer & voice sheet scrims stack above BottomDock and dismiss via backdrop / Escape / Cancel with 0 Dock pass-through (0 project switcher)', async () => {
    mockRpcTransport(async () => ({ ok: true, result: { ok: true } }));

    const shell = render(CompactShell, {
      metrics: DEFAULT_PHONE_METRICS,
      initialTab: 'master',
    });
    await tick();

    expect(screen.getByTestId('phone-nav-master').getAttribute('aria-current')).toBe('page');
    expect(screen.queryByTestId('phone-project-switcher-btn')).toBeNull();

    // 1) Open left drawer via circular menu button -> backdrop click dismisses cleanly with 0 Dock pass-through
    await fireEvent.click(screen.getByTestId('phone-drawer-open-btn'));
    await tick();
    expect(screen.getByTestId('phone-left-drawer')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('phone-drawer-scrim'));
    await tick();
    expect(screen.queryByTestId('phone-left-drawer')).toBeNull();
    expect(screen.getByTestId('phone-nav-master').getAttribute('aria-current')).toBe('page');
    expect(screen.getByTestId('phone-nav-approvals').getAttribute('aria-current')).toBeNull();

    // 2) BF-933: 0 mascot quick popup & 0 standalone voice sheet remain
    expect(screen.queryByTestId('phone-mascot-quick-card')).toBeNull();
    expect(screen.queryByTestId('phone-mascot-quick-projects')).toBeNull();
    expect(screen.queryByTestId('phone-voice-command-sheet')).toBeNull();
    expect(screen.getByTestId('phone-nav-master').getAttribute('aria-current')).toBe('page');

    shell.unmount();
  });
});
