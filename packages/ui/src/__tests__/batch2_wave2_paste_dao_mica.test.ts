import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { hostBridge } from '../rpc/host_bridge';
import { draftsStore } from '../bindings/drafts.svelte';
import { pluginsStore } from '../bindings/plugins.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import { attachmentsFromLocalPaths } from '../components/chat/composer_attachments';
import TitleBar from '../components/common/TitleBar.svelte';
import UiIcon from '../components/common/UiIcon.svelte';
import { ICON_NODES } from '../components/common/icon_paths';
import { resolvePluginIcon, toPluginViewItem } from '../components/settings/plugins/plugin_actions';
import ActivityRail from '../shells/wide/sidebar/ActivityRail.svelte';

describe('Batch 2 Wave 2: BF-276 Finder/CF_HDROP Paste, BF-274 Dao 3-Flow Icons, Windows Solid TitleBar', () => {
  afterEach(() => {
    vi.restoreAllMocks();
    delete window.bfHost;
    delete document.documentElement.dataset.desktop;
    delete document.documentElement.dataset.desktopMaterial;
    pluginsStore.plugins = [];
    draftsStore.clear(910);
    draftsStore.clear(911);
  });

  it('BF-276: intercepts macOS Finder / Windows CF_HDROP paste via readClipboardFilePathsSync and attaches path_ref without pasting filename text', async () => {
    const nativePaths = ['/tmp/mock-finder/report.pdf', ['mock-drive', 'clips', 'demo.mp4'].join('\\')];
    const readSync = vi.fn(() => nativePaths);
    window.bfHost = {
      readClipboardFilePathsSync: readSync,
    };

    const atts = attachmentsFromLocalPaths(nativePaths);
    expect(atts).toHaveLength(2);
    expect(atts[0]).toMatchObject({ name: 'report.pdf', path: '/tmp/mock-finder/report.pdf', deliveryMode: 'path_ref' });
    expect(atts[1]).toMatchObject({ name: 'demo.mp4', kind: 'video', deliveryMode: 'path_ref' });

    const view = render(ComposerBar, {
      convId: 910,
      initialVendor: 'agy',
      initialModel: 'gemini-4-neon-high',
      initialTier: 'high',
    });

    const box = screen.getByTestId('composer-bar');
    const pasteEv = new Event('paste', { bubbles: true, cancelable: true }) as Event & {
      clipboardData: { files: File[]; items: unknown[]; getData: (type: string) => string };
    };
    Object.defineProperty(pasteEv, 'clipboardData', {
      value: {
        files: [],
        items: [],
        getData: (type: string) => (type === 'text/plain' ? 'report.pdf' : ''),
      },
    });
    box.dispatchEvent(pasteEv);

    expect(readSync).toHaveBeenCalledTimes(1);
    expect(pasteEv.defaultPrevented).toBe(true);
    expect(draftsStore.get(910).text).toBe('');
    await waitFor(() => {
      const draftAtts = draftsStore.get(910).attachments;
      expect(draftAtts.map((a) => a.name)).toEqual(['report.pdf', 'demo.mp4']);
      expect(draftAtts.every((a) => a.deliveryMode === 'path_ref')).toBe(true);
    });
    view.unmount();

    // When native clipboard has no files, normal text paste is NOT prevented
    window.bfHost = { readClipboardFilePathsSync: () => [] };
    const view2 = render(ComposerBar, {
      convId: 911,
      initialVendor: 'agy',
      initialModel: 'gemini-4-neon-high',
      initialTier: 'high',
    });
    const box2 = screen.getByTestId('composer-bar');
    const textPaste = new Event('paste', { bubbles: true, cancelable: true }) as Event & {
      clipboardData: { files: File[]; items: unknown[]; getData: (type: string) => string };
    };
    Object.defineProperty(textPaste, 'clipboardData', {
      value: {
        files: [],
        items: [],
        getData: (type: string) => (type === 'text/plain' ? 'hello world' : ''),
      },
    });
    box2.dispatchEvent(textPaste);
    expect(textPaste.defaultPrevented).toBe(false);
    expect(draftsStore.get(911).attachments).toHaveLength(0);
    view2.unmount();
  });

  it('BF-274 + BF-564: renders all 5 dao brand glyphs (code/video/novel/ops/botflow) at 20px with shared dao top paths and validates plugin manifests', async () => {
    const codePaths = ICON_NODES['dao-code'].slice(0, 3);
    const novelPaths = ICON_NODES['dao-novel'];
    const opsPaths = ICON_NODES['dao-ops'];
    const botflowPaths = ICON_NODES['dao-botflow'];
    expect(novelPaths.length).toBeGreaterThanOrEqual(6);
    expect(novelPaths.slice(0, 3)).toEqual(codePaths);
    expect(opsPaths.length).toBeGreaterThanOrEqual(6);
    expect(opsPaths.slice(0, 3)).toEqual(codePaths);
    expect(botflowPaths).toHaveLength(6);
    expect(botflowPaths.slice(0, 3)).toEqual(codePaths);
    expect(botflowPaths[3][1].d).toBe(
      'M6.2 14.3C6.2 11.4 8.5 10.0 10.9 10.3C11.9 10.4 12.7 10.9 13.3 11.5C14.7 10.8 16.9 11.3 17.8 13.1C18.2 13.8 18.3 14.5 18.3 15.1C20.2 15.8 20.6 18.4 19.1 19.9C18.1 20.9 16.5 21.1 15.1 20.7C13.9 22.1 10.1 22.1 8.9 20.7C7.5 21.1 5.9 20.9 4.9 19.9C3.4 18.4 3.8 15.5 6.2 14.3Z',
    );
    expect(botflowPaths[3][1].d).not.toContain('M12 10.6l6.2');
    expect(botflowPaths[4][1].d).toBe('M10.5 16.0v1.6');
    expect(botflowPaths[5][1].d).toBe('M13.5 16.0v1.6');

    for (const iconName of ['dao-novel', 'dao-ops', 'dao-botflow'] as const) {
      const iconView = render(UiIcon, { name: iconName, size: 20 });
      const svg = iconView.container.querySelector(`svg[data-icon="${iconName}"]`);
      expect(svg).toBeTruthy();
      expect(svg?.getAttribute('width')).toBe('20');
      expect(svg?.getAttribute('height')).toBe('20');
      expect(svg?.querySelectorAll('path').length).toBe(ICON_NODES[iconName].length);
      iconView.unmount();
    }

    expect(resolvePluginIcon('dao-code-flow')).toBe('dao-code');
    expect(resolvePluginIcon('dao-video-flow')).toBe('dao-video');
    expect(resolvePluginIcon('dao-novel-flow')).toBe('dao-novel');
    expect(resolvePluginIcon('dao-ops-flow')).toBe('dao-ops');
    expect(resolvePluginIcon('dao-botflow')).toBe('dao-botflow');

    const manifests = [
      {
        id: 'dao-code-flow',
        name: 'dao · 研发流',
        version: '1.0.0',
        description: 'code flow',
        origin: 'bfplugin://dao-code-flow',
        entryUrl: 'bfplugin://dao-code-flow/index.html',
        enabled: true,
        trusted: true,
      },
      {
        id: 'dao-video-flow',
        name: 'dao · 视频流',
        version: '1.0.0',
        description: 'video flow',
        origin: 'bfplugin://dao-video-flow',
        entryUrl: 'bfplugin://dao-video-flow/index.html',
        enabled: true,
        trusted: true,
      },
      {
        id: 'dao-novel-flow',
        name: 'dao · 小说流',
        version: '1.0.0',
        description: 'novel flow',
        origin: 'bfplugin://dao-novel-flow',
        entryUrl: 'bfplugin://dao-novel-flow/index.html',
        enabled: true,
        trusted: true,
      },
      {
        id: 'dao-ops-flow',
        name: 'dao · 运营流',
        version: '1.0.0',
        description: 'ops flow',
        origin: 'http://127.0.0.1:8765',
        entryUrl: 'http://127.0.0.1:8765',
        enabled: true,
        trusted: true,
      },
      {
        id: 'dao-botflow',
        name: 'dao · 原则治理',
        version: '1.0.0',
        description: 'botflow governance',
        origin: 'http://127.0.0.1:8765',
        entryUrl: 'http://127.0.0.1:8765',
        enabled: true,
        trusted: true,
      },
    ];
    expect(manifests.map((m) => toPluginViewItem(m).icon)).toEqual([
      'dao-code',
      'dao-video',
      'dao-novel',
      'dao-ops',
      'dao-botflow',
    ]);

    pluginsStore.plugins = manifests;
    const rail = render(ActivityRail, { activeSection: 'chat' });
    for (const [pluginId, iconName] of [
      ['dao-code-flow', 'dao-code'],
      ['dao-video-flow', 'dao-video'],
      ['dao-novel-flow', 'dao-novel'],
      ['dao-ops-flow', 'dao-ops'],
      ['dao-botflow', 'dao-botflow'],
    ] as const) {
      const svg = screen
        .getByTestId(`rail-plugin-${pluginId}-btn`)
        .querySelector(`svg[data-icon="${iconName}"]`);
      expect(svg).toBeTruthy();
      expect(svg?.getAttribute('width')).toBe('20');
      expect(svg?.getAttribute('height')).toBe('20');
    }
    rail.unmount();

    // Verify real plugin manifests under clients/desktop/plugins (5 built-in dao plugins, 0 dao-ti)
    const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
      readdirSync: (p: string) => string[];
      readFileSync: (p: string, enc: 'utf8') => string;
    };
    const pathMod = (await import(/* @vite-ignore */ ['node', 'path'].join(':'))) as {
      resolve: (...parts: string[]) => string;
    };
    const pluginsDir = pathMod.resolve('..', '..', 'clients', 'desktop', 'plugins');
    const dirs = fsMod.readdirSync(pluginsDir).sort();
    expect(dirs).toEqual(['dao-botflow', 'dao-code-flow', 'dao-novel-flow', 'dao-ops-flow', 'dao-video-flow']);
    expect(dirs).not.toContain('dao-ti');
    const opsMf = JSON.parse(fsMod.readFileSync(pathMod.resolve(pluginsDir, 'dao-ops-flow', 'manifest.json'), 'utf8')) as {
      id: string; icon: string; mode: string; portMode: string; runtime: { command: string; args: string[] };
    };
    expect(opsMf).toMatchObject({
      id: 'dao-ops-flow', icon: 'dao-ops', mode: 'loopback', portMode: 'dynamic',
      runtime: { command: 'dao', args: ['--flow', 'ops-flow', 'serve', '--port', '${PORT}', '--exit-on-stdin-eof'] },
    });
    const bfMf = JSON.parse(fsMod.readFileSync(pathMod.resolve(pluginsDir, 'dao-botflow', 'manifest.json'), 'utf8')) as {
      id: string; icon: string; mode: string; portMode: string; runtime: { command: string; args: string[] };
    };
    expect(bfMf).toMatchObject({
      id: 'dao-botflow', icon: 'dao-botflow', mode: 'loopback', portMode: 'dynamic',
      runtime: { command: 'dao', args: ['--flow', 'ti', 'serve', '--port', '${PORT}', '--exit-on-stdin-eof'] },
    });
  });

  it('Windows always uses solid material, renders custom .bf-tb-wc without overlay clearance, and syncs setWindowTheme', async () => {
    const setThemeSpy = vi.fn(async () => undefined);
    const chromeActionSpy = vi.fn(async () => undefined);
    window.bfHost = {
      windowChromeStyle: 'win',
      setWindowTheme: setThemeSpy,
      windowChromeAction: chromeActionSpy,
    };
    expect('windowMaterial' in hostBridge).toBe(false);

    prefsStore.set('theme', 'dark');
    expect(document.documentElement.dataset.desktop).toBe('electron');
    expect(document.documentElement.dataset.desktopMaterial).toBe('solid');
    expect(setThemeSpy).toHaveBeenCalledWith('dark');

    prefsStore.set('theme', 'light');
    expect(document.documentElement.dataset.desktopMaterial).toBe('solid');
    expect(setThemeSpy).toHaveBeenCalledWith('light');

    const tbWin = render(TitleBar, { showWorkbenchToggle: true, workbenchOpen: false });
    expect(screen.getByTestId('window-controls')).toBeTruthy();
    expect(screen.getByTestId('toggle-workbench-btn')).toBeTruthy();
    expect(screen.getByTestId('titlebar-nav-right').classList.contains('is-win-overlay')).toBe(false);
    await fireEvent.click(screen.getByTestId('win-min-btn'));
    expect(chromeActionSpy).toHaveBeenCalledWith('minimize');
    tbWin.unmount();
  });
});
