import { describe, it, expect, beforeEach, afterEach, vi } from 'vitest';
import { render, fireEvent, screen, cleanup, waitFor } from '@testing-library/svelte';
import WorkbenchPane from '../components/workbench/workbench/WorkbenchPane.svelte';
import VaultSettingsPane from '../components/settings/settings/VaultSettingsPane.svelte';
import ChatPane from '../components/chat/ChatPane.svelte';
import PhoneChatView from '../shells/compact/CompactChatView.svelte';
import {
  attachKeyboardAvoidance,
  computeKeyboardAvoidanceState,
  parseCssPx,
} from '../components/chat/chat_pane_keyboard';
import { rpcClient } from '../rpc/client';
import { connStore } from '../bindings/conn.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { routerStore } from '../bindings/router.svelte';
import { vaultStore } from '../bindings/vault.svelte';
import { workspaceStore, type BotItem } from '../bindings/workspace.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';

function makeProject(id: number, name: string) {
  return {
    id,
    projUid: `proj-${id}`,
    name,
    description: '',
    workspacePath: '/tmp/demo',
    managerBotId: 11,
    archived: false,
    stages: [],
    homeModulesOrder: [],
  };
}

function makeBot(id: number, projId: number, name: string): BotItem {
  return normalizeBot({
    id,
    proj_id: projId,
    name,
    role: 'worker',
    vendor: 'codex',
    model: 'gpt-5',
    reasoning_tier: 'medium',
    perm_mode: 'default',
    vault_fill_mask: 0,
  });
}

describe('BF-765: Wire VaultSettingsPane CRUD cleanly into live desktop routes (retired VaultDelegateTab/VaultCrudSection removed)', () => {
  beforeEach(() => {
    cleanup();
    connStore.status = 'connected';
    routerStore.projId = 7;
    routerStore.convId = 701;
    routerStore.workbenchOpen = true;
    routerStore.workbenchTab = 'dynamic';
    workspaceStore.projects = [makeProject(7, 'DemoProj')];
    workspaceStore.bots = [makeBot(11, 7, 'AlphaBot')];
    vaultStore.reset();
    vi.restoreAllMocks();
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('keeps Vault strictly in Settings (removes Workbench Vault tab per S1226-200321) and renders clean VaultSettingsPane without delegate sub-tab (BF-876)', async () => {
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method: string) => {
      if (method === 'sec.grant.list') return { grants: [] };
      if (method === 'sec.vault.list') return { items: [] };
      return {};
    });
    const wb = render(WorkbenchPane, { props: { projId: 7, activeBot: workspaceStore.bots[0] } });
    expect(screen.queryByTestId('wb-pill-vault')).toBeNull();
    expect(screen.getByTestId('wb-pill-dynamic')).toBeTruthy();
    expect(screen.getByTestId('wb-pill-library')).toBeTruthy();
    expect(screen.getByTestId('wb-pill-computer')).toBeTruthy();
    wb.unmount();

    const sp = render(VaultSettingsPane);
    expect(screen.getByTestId('vault-table')).toBeTruthy();
    expect(screen.queryByTestId('vsp-subtab-credentials')).toBeNull();
    expect(screen.queryByTestId('vsp-subtab-delegate')).toBeNull();
    expect(screen.queryByTestId('vault-tab')).toBeNull();
    sp.unmount();
  });

  it('performs Vault CRUD cleanly via VaultSettingsPane without Workbench Vault tab or per-role checkboxes', async () => {
    const vaultItems: Array<Record<string, unknown>> = [
      { ref_id: 'v-1', scope: 'https://gitea.local', username: 'dev', note: 'ci', updated_ms: 1000 },
    ];
    const callSpy = vi.spyOn(rpcClient, 'call').mockImplementation(async (method: string) => {
      if (method === 'sec.grant.list') return { grants: [] };
      if (method === 'sec.vault.list') return { items: [...vaultItems] };
      if (method === 'sec.delegate.set') return { ok: true };
      return {};
    });
    const sensitiveSpy = vi
      .spyOn(rpcClient, 'callSensitive')
      .mockImplementation(async (method: string, params: Record<string, unknown>) => {
        if (method === 'sec.vault.upsert') {
          vaultItems.push({
            ref_id: 'v-2',
            scope: String(params.scope ?? ''),
            username: String(params.username ?? ''),
            note: String(params.note ?? ''),
            updated_ms: 2000,
          });
          return { ref_id: 'v-2' };
        }
        return {};
      });

    render(VaultSettingsPane);
    await waitFor(() => expect(screen.getByTestId('vault-row-v-1')).toBeTruthy());
    expect(screen.queryByTestId('vault-bot-fill-section')).toBeNull();

    // Open Add form and create a credential via Settings Vault
    await fireEvent.click(screen.getByTestId('vault-add-btn'));
    await fireEvent.input(screen.getByTestId('vault-scope-input'), {
      target: { value: 'https://github.com' },
    });
    await fireEvent.input(screen.getByTestId('vault-username-input'), {
      target: { value: 'mdz' },
    });
    const secretInput = screen.getByTestId('vault-secret-input') as HTMLInputElement;
    secretInput.value = 'top-secret-token';
    await fireEvent.submit(screen.getByTestId('vault-editor-panel'));

    await waitFor(() => {
      expect(sensitiveSpy).toHaveBeenCalledWith(
        'sec.vault.upsert',
        expect.objectContaining({ scope: 'https://github.com', username: 'mdz', secret: 'top-secret-token' }),
      );
    });
    await waitFor(() => expect(screen.getByTestId('vault-row-v-2')).toBeTruthy());
    expect(callSpy).toHaveBeenCalledWith('sec.vault.list', {});
  });

  it('renders clean VaultSettingsPane without delegate sub-tab (BF-876) & confirms retired VaultDelegateTab/VaultCrudSection deleted', async () => {
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method: string) => {
      if (method === 'sec.vault.list') return { items: [] };
      if (method === 'sec.grant.list') return { grants: [] };
      return {};
    });

    const vsp = render(VaultSettingsPane);

    // VaultSettingsPane renders credentials table + 30m lease policy, ZERO delegate sub-tab or per-Bot checkboxes
    expect(screen.getByTestId('vault-table')).toBeTruthy();
    expect(screen.getByTestId('vault-lease-policy-banner')).toBeTruthy();
    expect(screen.queryByTestId('vsp-subtab-delegate')).toBeNull();
    expect(screen.queryByTestId('vault-bot-fill-section')).toBeNull();
    expect(screen.queryByTestId('vault-tab')).toBeNull();
    vsp.unmount();

    const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
      existsSync: (p: string) => boolean;
    };
    expect(fsMod.existsSync('src/components/workbench/workbench/VaultDelegateTab.svelte')).toBe(false);
    expect(fsMod.existsSync('src/components/workbench/workbench/VaultCrudSection.svelte')).toBe(false);
  });
});

describe('BF-768: iPad keyboard avoidance & bottom message bubble clearance', () => {
  const origVisualViewport = Object.getOwnPropertyDescriptor(window, 'visualViewport');
  const origInnerHeight = Object.getOwnPropertyDescriptor(window, 'innerHeight');

  beforeEach(() => {
    cleanup();
    vi.restoreAllMocks();
    routerStore.projId = 7;
    routerStore.convId = 701;
    routerStore.activePane = 'chat';
    workspaceStore.projects = [makeProject(7, 'DemoProj')];
    workspaceStore.bots = [makeBot(11, 7, 'AlphaBot')];
    chatStore.conversations = [
      {
        id: 701,
        projId: 7,
        title: 'AlphaBot',
        isGroup: false,
        memberBotIds: [11],
        lastMsgMs: Date.now(),
        dissolved: false,
      },
    ];
    chatStore.messagesByConv = {
      701: [
        {
          id: 1,
          convId: 701,
          convSeq: 1,
          status: 'SENT',
          senderRole: 'user',
          senderName: 'Boss',
          content: 'Check iPad keyboard clearance',
          createdAtMs: Date.now() - 1000,
        },
        {
          id: 2,
          convId: 701,
          convSeq: 2,
          status: 'SENT',
          senderRole: 'assistant',
          senderName: 'AlphaBot',
          senderBotId: 11,
          content: 'Last message bubble must stay completely visible above floating composer.',
          createdAtMs: Date.now(),
        },
      ],
    };
    vi.spyOn(rpcClient, 'call').mockResolvedValue({});
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
    if (origVisualViewport) Object.defineProperty(window, 'visualViewport', origVisualViewport);
    else Reflect.deleteProperty(window, 'visualViewport');
    if (origInnerHeight) Object.defineProperty(window, 'innerHeight', origInnerHeight);
  });

  it('uses native --bf-kb-height with priority and falls back to visualViewport when --bf-kb-height is 0', () => {
    expect(parseCssPx('310px')).toBe(310);
    expect(parseCssPx('0px')).toBe(0);

    const listeners = new Map<string, Set<EventListener>>();
    const mockVv = {
      height: 768,
      offsetTop: 0,
      addEventListener: (ev: string, fn: EventListener) => {
        if (!listeners.has(ev)) listeners.set(ev, new Set());
        listeners.get(ev)!.add(fn);
      },
      removeEventListener: (ev: string, fn: EventListener) => {
        listeners.get(ev)?.delete(fn);
      },
    };
    Object.defineProperty(window, 'innerHeight', { configurable: true, value: 768 });
    Object.defineProperty(window, 'visualViewport', { configurable: true, value: mockVv });

    const appHost = document.createElement('div');
    appHost.className = 'bf-app';
    appHost.style.setProperty('--bf-kb-height', '0px');
    const chatEl = document.createElement('section');
    appHost.appendChild(chatEl);
    document.body.appendChild(appHost);

    const events: Array<{ eff: number; fb: number; grew: boolean }> = [];
    const detach = attachKeyboardAvoidance(chatEl, (st, grew) => {
      events.push({ eff: st.effectiveKbPx, fb: st.fallbackKbPx, grew });
    });

    // Small toolbar shift (<40px) is ignored
    mockVv.height = 740;
    for (const fn of listeners.get('resize') ?? []) fn(new Event('resize'));
    expect(computeKeyboardAvoidanceState(chatEl).effectiveKbPx).toBe(0);

    // iPad virtual keyboard opens (310px via visualViewport fallback)
    mockVv.height = 458;
    for (const fn of listeners.get('resize') ?? []) fn(new Event('resize'));
    expect(computeKeyboardAvoidanceState(chatEl)).toEqual({
      cssKbPx: 0,
      fallbackKbPx: 310,
      effectiveKbPx: 310,
    });
    expect(events.at(-1)).toEqual({ eff: 310, fb: 310, grew: true });

    // Native --bf-kb-height arrives (320px) -> disables fallback so zero double-lift!
    appHost.style.setProperty('--bf-kb-height', '320px');
    expect(computeKeyboardAvoidanceState(chatEl)).toEqual({
      cssKbPx: 320,
      fallbackKbPx: 0,
      effectiveKbPx: 320,
    });

    detach();
    appHost.remove();
  });

  it('propagates --bf-kb-height changes to mounted 3-pane ChatPane and PhoneChatView and scrolls PhoneChatView to bottom', async () => {
    const appHost = document.createElement('div');
    appHost.className = 'bf-app';
    appHost.style.setProperty('--bf-kb-height', '0px');
    appHost.style.setProperty('--bf-safe-bottom', '20px');
    document.body.appendChild(appHost);

    const { unmount: unmountChat } = render(ChatPane, { target: appHost, props: { projId: 7, convId: 701 } });
    const chatPane = screen.getByTestId('chat-pane');
    expect(chatPane.getAttribute('data-kb-height')).toBe('0');

    appHost.style.setProperty('--bf-kb-height', '310px');
    await waitFor(() => {
      expect(chatPane.getAttribute('data-kb-height')).toBe('310');
    });
    unmountChat();

    appHost.style.setProperty('--bf-kb-height', '0px');
    render(PhoneChatView, {
      target: appHost,
      props: {
        convId: 701,
        projId: 7,
        botId: 11,
        onBack: () => undefined,
        onOpenBotSpace: () => undefined,
        onOpenPreviewUrl: () => undefined,
        onOpenVoiceSheet: () => undefined,
      },
    });
    const phoneChat = screen.getByTestId('phone-chat-view');
    const streamEl = screen.getByTestId('phone-chat-messages');
    Object.defineProperty(streamEl, 'scrollHeight', { configurable: true, value: 1420 });
    streamEl.scrollTop = 600;
    expect(phoneChat.getAttribute('data-kb-height')).toBe('0');

    appHost.style.setProperty('--bf-kb-height', '300px');
    await waitFor(() => {
      expect(phoneChat.getAttribute('data-kb-height')).toBe('300');
    });
    await waitFor(() => {
      expect(streamEl.scrollTop).toBe(1420);
    });
    appHost.remove();
  });

  it('keeps PhoneChatView streamEl.scrollTop pinned across iPad portrait 0->337px keyboard lift, 160ms shrink ResizeObserver, and settle timers', async () => {
    const origResizeObserver = globalThis.ResizeObserver;
    const origRaf = globalThis.requestAnimationFrame;
    const origCancelRaf = globalThis.cancelAnimationFrame;
    const roCallbacks: ResizeObserverCallback[] = [];
    const disconnectSpy = vi.fn();
    class MockResizeObserver {
      constructor(cb: ResizeObserverCallback) {
        roCallbacks.push(cb);
      }
      observe(): void {}
      unobserve(): void {}
      disconnect(): void {
        disconnectSpy();
      }
    }
    vi.stubGlobal('ResizeObserver', MockResizeObserver);
    vi.stubGlobal('requestAnimationFrame', (cb: FrameRequestCallback) => {
      cb(16);
      return 1;
    });
    vi.stubGlobal('cancelAnimationFrame', vi.fn());

    const appHost = document.createElement('div');
    appHost.className = 'bf-app';
    appHost.style.setProperty('--bf-kb-height', '0px');
    document.body.appendChild(appHost);

    try {
      const view = render(PhoneChatView, {
        target: appHost,
        props: {
          convId: 701,
          projId: 7,
          botId: 11,
          onBack: () => undefined,
          onOpenBotSpace: () => undefined,
          onOpenPreviewUrl: () => undefined,
          onOpenVoiceSheet: () => undefined,
        },
      });
      const phoneChat = screen.getByTestId('phone-chat-view');
      const streamEl = screen.getByTestId('phone-chat-messages');
      let clientH = 880;
      let scrollH = 2600;
      Object.defineProperty(streamEl, 'clientHeight', { configurable: true, get: () => clientH });
      Object.defineProperty(streamEl, 'scrollHeight', { configurable: true, get: () => scrollH });
      // Initial baseline size observed before keyboard opens
      for (const cb of roCallbacks) cb([], {} as ResizeObserver);
      streamEl.scrollTop = 1720;

      // iPad portrait keyboard lifts 0 -> 337px
      appHost.style.setProperty('--bf-kb-height', '337px');
      await waitFor(() => {
        expect(phoneChat.getAttribute('data-kb-height')).toBe('337');
        expect(streamEl.scrollTop).toBe(1720);
      });

      // Simulate 160ms CSS padding-bottom transition shrinking streamEl (880 -> 543px)
      // while WebKit leaves scrollTop lagging behind the new bottom
      streamEl.scrollTop = 1720;
      clientH = 543;
      scrollH = 2640;
      for (const cb of roCallbacks) {
        cb([{ contentRect: { height: 543 } } as ResizeObserverEntry], {} as ResizeObserver);
      }
      expect(streamEl.scrollTop).toBe(2097);

      // Simulate post-transition 180ms/320ms settle timer re-pinning after late layout shift
      streamEl.scrollTop = 1900;
      scrollH = 2700;
      await waitFor(() => expect(streamEl.scrollTop).toBe(2157), { timeout: 600 });

      view.unmount();
      expect(disconnectSpy).toHaveBeenCalled();
    } finally {
      appHost.remove();
      vi.stubGlobal('ResizeObserver', origResizeObserver);
      vi.stubGlobal('requestAnimationFrame', origRaf);
      vi.stubGlobal('cancelAnimationFrame', origCancelRaf);
    }
  });

  it('applies visualViewport fallback CSS variable onto ChatPane and PhoneChatView when native --bf-kb-height is 0', async () => {
    const listeners = new Map<string, Set<EventListener>>();
    const mockVv = {
      height: 768,
      offsetTop: 0,
      addEventListener: (ev: string, fn: EventListener) => {
        if (!listeners.has(ev)) listeners.set(ev, new Set());
        listeners.get(ev)!.add(fn);
      },
      removeEventListener: (ev: string, fn: EventListener) => {
        listeners.get(ev)?.delete(fn);
      },
    };
    Object.defineProperty(window, 'innerHeight', { configurable: true, value: 768 });
    Object.defineProperty(window, 'visualViewport', { configurable: true, value: mockVv });

    const appHost = document.createElement('div');
    appHost.className = 'bf-app';
    appHost.style.setProperty('--bf-kb-height', '0px');
    document.body.appendChild(appHost);

    render(ChatPane, { target: appHost, props: { projId: 7, convId: 701 } });
    const chatPane = screen.getByTestId('chat-pane');
    expect(chatPane.style.getPropertyValue('--bf-kb-fallback')).toBe('0px');

    mockVv.height = 478;
    for (const fn of listeners.get('resize') ?? []) fn(new Event('resize'));
    await waitFor(() => {
      expect(chatPane.style.getPropertyValue('--bf-kb-fallback')).toBe('290px');
      expect(chatPane.getAttribute('data-kb-height')).toBe('290');
    });

    appHost.remove();
  });

  it('locks viewport meta and enforces >=16px input font-size on phone composer and ControlOnlyPairModal to prevent iOS auto-zoom', async () => {
    const fsModName = ['node', 'fs'].join(':');
    const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
      readFileSync: (p: string, enc: 'utf-8') => string;
    };
    const indexHtml = fsMod.readFileSync('index.html', 'utf-8');
    expect(indexHtml).toMatch(
      /<meta\s+name="viewport"\s+content="[^"]*width=device-width[^"]*initial-scale=1\.0[^"]*maximum-scale=1\.0[^"]*user-scalable=no[^"]*viewport-fit=cover[^"]*"\s*\/>/,
    );

    const phoneChatCss = fsMod.readFileSync('src/shells/compact/compact_chat.css', 'utf-8');
    const capInputMatch = phoneChatCss.match(/\.ph-cap-input\s*\{[^}]*font-size:\s*(\d+)px/);
    expect(Number(capInputMatch?.[1] ?? 0)).toBeGreaterThanOrEqual(16);

    const pairCss = fsMod.readFileSync('src/components/modals/control_only_pair_modal.css', 'utf-8');
    expect(pairCss).toMatch(/@media\s*\(max-width:\s*768px\),\s*\(pointer:\s*coarse\)/);
    expect(pairCss).toMatch(/\.bf-pair-card\s+input[\s\S]*?\.bf-pair-input\s*\{[^}]*font-size:\s*16px/);
  });

  it('subtracts --bf-kb-inset in phone-chat.css and composer-bar.css so .bf-app + composer never double-lift keyboard', async () => {
    const fsModName = ['node', 'fs'].join(':');
    const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
      readFileSync: (p: string, enc: 'utf-8') => string;
    };
    const kbFormula =
      'max(0px, max(var(--bf-kb-height, 0px), var(--bf-kb-fallback, 0px)) - var(--bf-kb-inset, 0px)) + max(0px, var(--bf-safe-bottom, 0px) - var(--bf-kb-inset, 0px))';

    const phoneChatCss = fsMod.readFileSync('src/shells/compact/compact_chat.css', 'utf-8');
    expect(phoneChatCss).toContain(`calc(10px + ${kbFormula})`);

    const composerBarCss = fsMod.readFileSync('src/components/chat/composer_bar.css', 'utf-8');
    expect(composerBarCss).toContain(`calc(var(--space-4) + ${kbFormula})`);
    expect(composerBarCss).toContain(`calc(var(--space-3) + ${kbFormula})`);
  });
});
