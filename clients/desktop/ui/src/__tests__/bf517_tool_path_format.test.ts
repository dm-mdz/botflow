import { fireEvent, render, screen } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it } from 'vitest';
import type { BfHostApi } from '../rpc/host_bridge';
import { chatStore } from '../stores/chat.svelte';
import { prefsStore } from '../stores/prefs.svelte';
import { workspaceStore } from '../stores/workspace.svelte';
import TurnProcessPanel from '../view/chat/TurnProcessPanel.svelte';
import {
  formatToolStepDisplayTitle,
  resolveToolImageTarget,
} from '../view/chat/tool-media-path';
import { classifyToolStep } from '../view/chat/turn-process-model';

const DEMO_WORKSPACE = ['', 'Volumes', 'Example', 'Developer', 'BotFlow'].join('/');
const DEMO_USER_ROOT = ['', 'Users', 'example'].join('/');
const DEMO_WIN_HOME_POSIX = ['C:', 'Users', 'example'].join('/');
const DEMO_WIN_HOME_BS = ['C:', 'Users', 'example'].join('\\');

describe('BF-517 tool step path formatting & legacy truncation handling', () => {
  let prevBfHost: Partial<BfHostApi> | undefined;

  beforeEach(() => {
    prevBfHost = window.bfHost;
    window.bfHost = { ...(prevBfHost ?? {}), windowChromeStyle: 'mac' };
  });

  afterEach(() => {
    if (prevBfHost === undefined) delete window.bfHost;
    else window.bfHost = prevBfHost;
    prefsStore.setProcessFoldMode('auto');
    chatStore.conversations = [];
    workspaceStore.projects = [];
  });

  it('collapses deep home-relative File ../../../../Users/... image paths to ~/.../<file> while preserving canonical tooltip & inline image resolution', () => {
    const raw =
      'File ../../../../Users/example/.gemini/antigravity-cli/brain/e723c5c0/scratch/shot.png';
    const expectedAbs = `${DEMO_USER_ROOT}/.gemini/antigravity-cli/brain/e723c5c0/scratch/shot.png`;
    const formatted = formatToolStepDisplayTitle(raw, DEMO_WORKSPACE);

    expect(formatted.label).toBe('~/.gemini/.../shot.png');
    expect(formatted.label).not.toContain('File ');
    expect(formatted.label).not.toMatch(/(?:^|\/)\.\.\//);
    expect(formatted.tooltip).toBe(expectedAbs);

    // Classification and inline image resolution still work off the raw title
    const step = classifyToolStep({ id: 'img-1', title: raw, status: 'completed' });
    expect(step.category).toBe('image');
    expect(step.icon).toBe('image');
    expect(step.imagePath).toBe(
      '../../../../Users/example/.gemini/antigravity-cli/brain/e723c5c0/scratch/shot.png',
    );
    const resolvedImg = resolveToolImageTarget(step.imagePath, DEMO_WORKSPACE);
    expect(resolvedImg).toEqual({
      absPath: expectedAbs,
      fileUri: `file://${expectedAbs}`,
      name: 'shot.png',
    });
  });

  it('formats adjacent project relative paths cleanly without File or ../ and keeps read_file classification', () => {
    const raw = 'File ../Projects/BotFlow_C_wt_opt/clients/desktop/ui/src/rpc/client.ts';
    const formatted = formatToolStepDisplayTitle(raw, DEMO_WORKSPACE);

    expect(formatted.label).toBe('BotFlow_C_wt_opt/.../src/rpc/client.ts');
    expect(formatted.label).not.toContain('File ');
    expect(formatted.label).not.toMatch(/(?:^|\/)\.\.\//);
    expect(formatted.tooltip).toBe(
      '/Volumes/Example/Developer/Projects/BotFlow_C_wt_opt/clients/desktop/ui/src/rpc/client.ts',
    );

    const step = classifyToolStep({ id: 'src-1', title: raw, status: 'completed' });
    expect(step.category).toBe('read_file');
    expect(step.icon).toBe('file-code');

    // Works cleanly even when workspacePath is unavailable
    const noWs = formatToolStepDisplayTitle(raw);
    expect(noWs.label).toBe('BotFlow_C_wt_opt/.../src/rpc/client.ts');
    expect(noWs.label).not.toContain('File ');
    expect(noWs.label).not.toMatch(/(?:^|\/)\.\.\//);
  });

  it('displays workspace-internal files as clean workspace-relative paths', () => {
    const rel = formatToolStepDisplayTitle('File src/rpc/client.ts', DEMO_WORKSPACE);
    expect(rel.label).toBe('src/rpc/client.ts');
    expect(rel.tooltip).toBe(`${DEMO_WORKSPACE}/src/rpc/client.ts`);

    const absInside = formatToolStepDisplayTitle(
      `read_file ${DEMO_WORKSPACE}/clients/desktop/ui/src/rpc/client.ts`,
      DEMO_WORKSPACE,
    );
    expect(absInside.label).toBe('clients/desktop/ui/src/rpc/client.ts');
    expect(absInside.tooltip).toBe(`${DEMO_WORKSPACE}/clients/desktop/ui/src/rpc/client.ts`);
  });

  it('gracefully cleans legacy 63-byte truncated DB entries', () => {
    const legacyHome = formatToolStepDisplayTitle(
      'File ../../../../Users/example/.gemini/antigravity-cli/brain/e723c5',
      DEMO_WORKSPACE,
    );
    expect(legacyHome.label).toBe('~/.gemini/.../e723c5');
    expect(legacyHome.label).not.toContain('File ');
    expect(legacyHome.label).not.toMatch(/(?:^|\/)\.\.\//);
    expect(legacyHome.tooltip).toBe(`${DEMO_USER_ROOT}/.gemini/antigravity-cli/brain/e723c5`);

    const legacyHomeNoWs = formatToolStepDisplayTitle(
      'File ../../../../Users/example/.gemini/antigravity-cli/brain/e723c5',
    );
    expect(legacyHomeNoWs.label).toBe('~/.gemini/.../e723c5');

    const legacyAdj = formatToolStepDisplayTitle(
      'File ../Projects/BotFlow_C_wt_opt/clients/desktop/ui/src/view/s',
      DEMO_WORKSPACE,
    );
    expect(legacyAdj.label).toBe('BotFlow_C_wt_opt/.../src/view/s');
    expect(legacyAdj.label).not.toContain('File ');
    expect(legacyAdj.label).not.toMatch(/(?:^|\/)\.\.\//);
  });

  it('handles Windows user paths and preserves non-file tool titles untouched', () => {
    const winHome = formatToolStepDisplayTitle(
      `File ${DEMO_WIN_HOME_BS}\\.gemini\\brain\\abc\\scratch\\shot.png`,
    );
    expect(winHome.label).toBe('~/.gemini/.../shot.png');
    expect(winHome.tooltip).toBe(`${DEMO_WIN_HOME_POSIX}/.gemini/brain/abc/scratch/shot.png`);

    expect(formatToolStepDisplayTitle('MCP Tool get_window_state', DEMO_WORKSPACE)).toEqual({
      label: 'MCP Tool get_window_state',
      tooltip: 'MCP Tool get_window_state',
    });
    expect(formatToolStepDisplayTitle('Run git status', DEMO_WORKSPACE)).toEqual({
      label: 'Run git status',
      tooltip: 'Run git status',
    });
  });

  it('wires formatted labels and canonical tooltips into TurnProcessPanel detail rows without breaking inline image thumbnails', async () => {
    workspaceStore.projects = [
      {
        id: 517,
        projUid: 'p-517',
        name: 'BF517',
        description: '',
        workspacePath: DEMO_WORKSPACE,
        managerBotId: 1,
        archived: false,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    chatStore.conversations = [
      {
        id: 5170,
        projId: 517,
        title: 'BF-517 Test',
        isGroup: false,
        memberBotIds: [1],
        dissolved: false,
      },
    ];

    const expectedShotAbs = `${DEMO_USER_ROOT}/.gemini/antigravity-cli/brain/e723c5c0/scratch/01_settings_general_clean.png`;
    const panel = render(TurnProcessPanel, {
      status: 'done',
      convId: 5170,
      toolSteps: [
        {
          id: 't-img',
          title:
            'File ../../../../Users/example/.gemini/antigravity-cli/brain/e723c5c0/scratch/01_settings_general_clean.png',
          status: 'completed',
        },
        {
          id: 't-src',
          title: 'File ../Projects/BotFlow_C_wt_opt/clients/desktop/ui/src/rpc/client.ts',
          status: 'completed',
        },
      ],
    });

    await fireEvent.click(screen.getByTestId('turn-process-toggle'));
    // Inline image strip renders before expanding group details
    const strip = screen.getByTestId('turn-image-inline-strip');
    const thumb = strip.querySelector('img') as HTMLImageElement;
    expect(thumb.getAttribute('src')).toBe(`file://${expectedShotAbs}`);

    // Expand both tool groups and verify formatted labels & canonical tooltips
    const imgGroupBtn = screen.getByText('已查看 1 张图像').closest('button')!;
    const readGroupBtn = screen.getByText('已读取文件').closest('button')!;
    await fireEvent.click(imgGroupBtn);
    await fireEvent.click(readGroupBtn);

    const imgRowText = screen.getByText('~/.gemini/.../01_settings_general_clean.png');
    expect(imgRowText.getAttribute('title')).toBe(expectedShotAbs);
    const srcRowText = screen.getByText('BotFlow_C_wt_opt/.../src/rpc/client.ts');
    expect(srcRowText.getAttribute('title')).toBe(
      '/Volumes/Example/Developer/Projects/BotFlow_C_wt_opt/clients/desktop/ui/src/rpc/client.ts',
    );

    // Raw ugly prefixes never leak into rendered text
    expect(panel.container.textContent).not.toContain('File ../../../../');
    expect(panel.container.textContent).not.toContain('File ../Projects/');
    panel.unmount();
  });

  it('resolves Linux /home/... images and blocks macOS /Users/... paths on simulated Linux host', () => {
    const procObj = (globalThis as { process?: { platform?: string } }).process;
    const origPlatform = procObj ? Object.getOwnPropertyDescriptor(procObj, 'platform') : undefined;
    const savedHost = window.bfHost;
    try {
      if (procObj) Object.defineProperty(procObj, 'platform', { value: 'linux', configurable: true });
      window.bfHost = { ...(savedHost ?? {}), windowChromeStyle: 'linux' };
      const linuxWs = '/home/example/workspace/BotFlow';
      const linuxImg = '/home/example/.cache/botflow/shot.png';
      expect(resolveToolImageTarget(linuxImg, linuxWs)).toEqual({
        absPath: linuxImg,
        fileUri: `file://${linuxImg}`,
        name: 'shot.png',
      });
      expect(
        resolveToolImageTarget(`${DEMO_USER_ROOT}/.gemini/antigravity-cli/brain/e723c5c0/scratch/shot.png`, linuxWs),
      ).toBeNull();
    } finally {
      if (savedHost === undefined) delete window.bfHost;
      else window.bfHost = savedHost;
      if (procObj && origPlatform) Object.defineProperty(procObj, 'platform', origPlatform);
    }
  });
});
