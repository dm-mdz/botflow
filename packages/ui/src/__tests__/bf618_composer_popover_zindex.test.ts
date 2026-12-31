import { fireEvent, render, screen } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { chatStore } from '../bindings/chat.svelte';
import { normalizeConv } from '../bindings/chat_normalizers';
import { clusterStore, normalizeClusterNode } from '../bindings/cluster.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ChatPane from '../components/chat/ChatPane.svelte';
import { mockRpcTransport, resetTestHarness, seedDefaultWorkspace } from './test_harness';

async function readTextFile(relPathFromTestFile: string): Promise<string> {
  const fsId: string = 'node:fs';
  const fsMod = (await import(/* @vite-ignore */ fsId)) as {
    readFileSync: (p: URL, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(new URL(relPathFromTestFile, import.meta.url), 'utf-8');
}

function extractCssRule(source: string, selectorRegex: RegExp): string {
  const match = source.match(selectorRegex);
  expect(match, `Missing CSS rule for ${selectorRegex}`).not.toBeNull();
  return match?.[1] ?? '';
}

function parseTokenInt(tokensCss: string, tokenName: string): number {
  const re = new RegExp(`${tokenName}:\\s*(\\d+)\\s*;`);
  const match = tokensCss.match(re);
  expect(match, `Missing numeric token ${tokenName}`).not.toBeNull();
  return Number(match?.[1] ?? 0);
}

describe('BF-618 Track 2: composer bottom popovers stacking context vs BotAvatar & chat list', () => {
  beforeEach(() => {
    resetTestHarness();
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    clusterStore.nodes = [];
    workspaceStore.projects = [];
    workspaceStore.bots = [];
  });

  afterEach(() => {
    resetTestHarness();
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    clusterStore.nodes = [];
    workspaceStore.projects = [];
    workspaceStore.bots = [];
  });

  it('enforces strict stacking-context hierarchy across tokens, chat-pane, composer-bar, and all bottom popovers', async () => {
    const tokensCss = await readTextFile('../styles/tokens.css');
    const appCss = await readTextFile('../styles/app.css');
    const chatPaneCss = await readTextFile('../components/chat/chat_pane.css');
    const composerBarCss = `${await readTextFile('../components/chat/composer_bar.css')}\n${await readTextFile('../components/chat/composer_bar_popovers.css')}`;
    const permPopoverSvelte = await readTextFile('../components/chat/ComposerPermPopover.svelte');
    const telPillCss = await readTextFile('../components/chat/composer_telemetry_pill.css');
    const mentionSvelte = await readTextFile('../components/chat/ComposerMentionMenu.svelte');
    const botAvatarCss = await readTextFile('../components/common/bot_avatar.css');
    const groupAvatarSvelte = await readTextFile('../components/common/GroupAvatar.svelte');

    // 1. Z-index token monotonicity
    const zBase = parseTokenInt(tokensCss, '--z-base');
    const zSticky = parseTokenInt(tokensCss, '--z-sticky');
    const zPopover = parseTokenInt(tokensCss, '--z-popover');
    const zModal = parseTokenInt(tokensCss, '--z-modal');
    const zToast = parseTokenInt(tokensCss, '--z-toast');
    expect(zBase).toBeLessThan(zSticky);
    expect(zSticky).toBeLessThan(zPopover);
    expect(zPopover).toBeLessThan(zModal);
    expect(zModal).toBeLessThan(zToast);

    // 2. .bf-main scopes chat stacking context below global sidebar/rail/modals/context-menu
    const mainRule = extractCssRule(appCss, /\.bf-main\s*\{([^}]*)\}/);
    expect(mainRule).toMatch(/position:\s*relative/);
    expect(mainRule).toMatch(/z-index:\s*1\s*;/);

    // 3. .bf-list isolates message-area z-index descendants (BotAvatar 1..6, scroll button 25, rail 14)
    const listRule = extractCssRule(chatPaneCss, /\.bf-list\s*\{([^}]*)\}/);
    expect(listRule).toMatch(/position:\s*relative/);
    expect(listRule).toMatch(/z-index:\s*var\(--z-base\)/);
    expect(listRule).toMatch(/isolation:\s*isolate/);

    // 4. .bf-cp-wrap container-type stacking context stays above .bf-list and elevates when any bottom popover is open
    const cpWrapRule = extractCssRule(composerBarCss, /\.bf-cp-wrap\s*\{([^}]*)\}/);
    expect(cpWrapRule).toMatch(/container-type:\s*inline-size/);
    expect(cpWrapRule).toMatch(/position:\s*relative/);
    expect(cpWrapRule).toMatch(/z-index:\s*var\(--z-sticky\)/);
    expect(cpWrapRule).not.toMatch(/overflow:\s*hidden/);

    const cpWrapHasRule = extractCssRule(
      composerBarCss,
      /\.bf-cp-wrap:has\(([^)]*)\)\s*\{([^}]*)\}/,
    );
    expect(cpWrapHasRule).toContain('.bf-cp-pop.is-open');
    expect(cpWrapHasRule).toContain('.bf-perm-pop.is-open');
    expect(cpWrapHasRule).toContain('.bf-cp-tel-tip.is-open');
    expect(cpWrapHasRule).toContain('.bf-ctx-pop.is-fallback-open');
    expect(cpWrapHasRule).toContain('.slash-menu');
    expect(cpWrapHasRule).toContain('.bf-mention-menu');
    const cpWrapHasBody = composerBarCss.match(/\.bf-cp-wrap:has\([^)]*\)\s*\{([^}]*)\}/)?.[1] ?? '';
    expect(cpWrapHasBody).toMatch(/z-index:\s*var\(--z-popover\)/);

    // 5. .bf-cp-bar container-type stacking context must not trap model/perm/telemetry popovers below .bf-cp-att-rm / ::before (z-index: 2)
    const cpBarRule = extractCssRule(composerBarCss, /\.bf-cp-bar\s*\{([^}]*)\}/);
    expect(cpBarRule).toMatch(/container-type:\s*inline-size/);
    expect(cpBarRule).toMatch(/position:\s*relative/);
    expect(cpBarRule).toMatch(/z-index:\s*var\(--z-popover\)/);
    expect(cpBarRule).not.toMatch(/overflow:\s*hidden/);

    // 6. All bottom popovers consistently declare z-index: var(--z-popover)
    expect(extractCssRule(composerBarCss, /\.bf-cp-pop\s*\{([^}]*)\}/)).toMatch(
      /z-index:\s*var\(--z-popover\)/,
    );
    expect(extractCssRule(composerBarCss, /\.bf-ctx-pop\s*\{([^}]*)\}/)).toMatch(
      /z-index:\s*var\(--z-popover\)/,
    );
    expect(extractCssRule(composerBarCss, /\.slash-menu\s*\{([^}]*)\}/)).toMatch(
      /z-index:\s*var\(--z-popover\)/,
    );
    expect(extractCssRule(permPopoverSvelte, /\.bf-perm-pop\s*\{([^}]*)\}/)).toMatch(
      /z-index:\s*var\(--z-popover\)/,
    );
    expect(extractCssRule(telPillCss, /\.bf-cp-tel-tip\s*\{([^}]*)\}/)).toMatch(
      /z-index:\s*var\(--z-popover\)/,
    );
    expect(extractCssRule(mentionSvelte, /\.bf-mention-menu\s*\{([^}]*)\}/)).toMatch(
      /z-index:\s*var\(--z-popover\)/,
    );

    // 7. BotAvatar and GroupAvatar isolate internal plush/grid z-index layers while keeping interactive poke bubble elevated
    const avatarRule = extractCssRule(botAvatarCss, /\.bf-avatar\s*\{([^}]*)\}/);
    expect(avatarRule).toMatch(/isolation:\s*isolate/);
    const avatarPokedRule = extractCssRule(
      botAvatarCss,
      /\.bf-avatar\.is-poked,\s*\.bf-avatar:has\(\.bf-poke-bubble\)\s*\{([^}]*)\}/,
    );
    expect(avatarPokedRule).toMatch(/z-index:\s*var\(--z-popover\)/);
    const groupAvatarRule = extractCssRule(groupAvatarSvelte, /\.bf-grp-ava\s*\{([^}]*)\}/);
    expect(groupAvatarRule).toMatch(/isolation:\s*isolate/);

    // 8. Windows solid frameless & macOS vibrancy material definitions remain intact
    expect(tokensCss).toContain("html[data-desktop-material='solid']");
    expect(tokensCss).toContain("html[data-desktop-material='vibrancy']");
  });

  it('renders ChatPane with BotAvatar inside .bf-list and bottom popovers inside .bf-cp-wrap without stacking leak', async () => {
    mockRpcTransport(async () => ({ ok: true, result: { items: [], messages: [] } }));
    seedDefaultWorkspace();
    clusterStore.nodes = [
      normalizeClusterNode(
        {
          device_id: 'dev-win',
          name: 'desktop-win-01',
          platform: 'windows',
          device_form_factor: 'desktop',
          bot_cap: 'harness_ready',
          online: true,
          is_local: true,
          role_tier: ROLE_TIER.WORKSTATION,
        },
        'dev-win',
        'dev-win',
      ),
    ];
    chatStore.conversations = [
      normalizeConv({
        id: 501,
        proj_id: 1,
        title: 'Alpha Lead',
        is_group: false,
        member_bot_ids: [101],
      }),
    ];
    chatStore.messagesByConv = {
      501: [
        {
          id: 9001,
          convId: 501,
          convSeq: 1,
          senderRole: 'assistant',
          senderBotId: 101,
          senderName: 'Alpha Lead',
          content: '测试 BotAvatar 层叠上下文',
          status: 'SENT',
          createdAtMs: Date.now(),
        },
      ],
    };

    const view = render(ChatPane, { projId: 1, convId: 501 });

    const listEl = view.container.querySelector('.bf-list');
    const cpWrapEl = view.container.querySelector('.bf-cp-wrap');
    const cpBarEl = view.container.querySelector('.bf-cp-bar');
    expect(listEl).toBeTruthy();
    expect(cpWrapEl).toBeTruthy();
    expect(cpBarEl).toBeTruthy();

    // BotAvatar is contained inside isolated .bf-list
    const avatarsInList = listEl?.querySelectorAll('[data-testid="bot-avatar"]') ?? [];
    expect(avatarsInList.length).toBeGreaterThanOrEqual(1);

    // Open model selector popover (models + thinking tiers + exec device section)
    await fireEvent.click(screen.getByTestId('composer-model-trigger'));
    const modelPopover = screen.getByTestId('composer-model-popover');
    expect(modelPopover.classList.contains('is-open')).toBe(true);
    expect(cpWrapEl?.contains(modelPopover)).toBe(true);
    expect(cpBarEl?.contains(modelPopover)).toBe(true);
    expect(listEl?.contains(modelPopover)).toBe(false);
    expect(screen.getByTestId('composer-exec-device-section')).toBeTruthy();

    // Expand working device list inside model popover
    await fireEvent.click(screen.getByTestId('composer-exec-device-toggle'));
    expect(screen.getByTestId('composer-exec-device-list')).toBeTruthy();

    // Open permission mode popover
    await fireEvent.click(screen.getByTestId('composer-perm-trigger'));
    const permPopover = screen.getByTestId('composer-perm-popover');
    expect(permPopover.classList.contains('is-open')).toBe(true);
    expect(cpWrapEl?.contains(permPopover)).toBe(true);
    expect(cpBarEl?.contains(permPopover)).toBe(true);

    // Open telemetry / context popover
    await fireEvent.click(screen.getByTestId('composer-telemetry-pill'));
    const telPopover = screen.getByTestId('composer-telemetry-popover');
    expect(telPopover.classList.contains('is-open')).toBe(true);
    expect(cpWrapEl?.contains(telPopover)).toBe(true);
    expect(cpBarEl?.contains(telPopover)).toBe(true);

    // Context add popover exists inside composer bar with popover="auto"
    const ctxPopover = screen.getByTestId('composer-context-menu');
    expect(ctxPopover.getAttribute('popover')).toBe('auto');
    expect(cpBarEl?.contains(ctxPopover)).toBe(true);

    view.unmount();
  });
});
