import { cleanup, render } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import ContextMenu from '../components/common/ContextMenu.svelte';

interface NodeFsLike {
  readdirSync(p: string, opts: { withFileTypes: true }): Array<{ name: string; isDirectory(): boolean }>;
  readFileSync(p: string, enc: 'utf8'): string;
  existsSync(p: string): boolean;
}

interface NodePathLike {
  join(...parts: string[]): string;
  resolve(...parts: string[]): string;
  dirname(p: string): string;
}

interface NodeUrlLike {
  fileURLToPath(u: string): string;
}

async function loadNodeHelpers(): Promise<{
  fs: NodeFsLike;
  path: NodePathLike;
  uiSrcDir: string;
  repoRoot: string;
}> {
  const fs = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as NodeFsLike;
  const path = (await import(/* @vite-ignore */ ['node', 'path'].join(':'))) as NodePathLike;
  const url = (await import(/* @vite-ignore */ ['node', 'url'].join(':'))) as NodeUrlLike;
  const testDir = path.dirname(url.fileURLToPath(import.meta.url));
  const uiSrcDir = path.resolve(testDir, '..');
  const repoRoot = path.resolve(testDir, '../../../..');
  return { fs, path, uiSrcDir, repoRoot };
}

function collectUiStyleFiles(fs: NodeFsLike, path: NodePathLike, dir: string, acc: string[] = []): string[] {
  for (const ent of fs.readdirSync(dir, { withFileTypes: true })) {
    if (ent.name === '__tests__' || ent.name === 'node_modules') continue;
    const full = path.join(dir, ent.name);
    if (ent.isDirectory()) collectUiStyleFiles(fs, path, full, acc);
    else if (ent.name.endsWith('.css') || ent.name.endsWith('.svelte')) acc.push(full);
  }
  return acc;
}

function stripCssComments(src: string): string {
  return src.replace(/\/\*[\s\S]*?\*\//g, '');
}

describe('Stage-2 Wave 2-FE-1 Track A: z-index tokens & UI hygiene guards', () => {
  afterEach(() => {
    cleanup();
  });

  it('A-7: enforces zero numeric z-index >= 12 across all Desktop UI CSS/Svelte and preserves relative --z-* hierarchy', async () => {
    const { fs, path, uiSrcDir } = await loadNodeHelpers();
    const violations: string[] = [];
    for (const file of collectUiStyleFiles(fs, path, uiSrcDir)) {
      const cleaned = stripCssComments(fs.readFileSync(file, 'utf8'));
      const lines = cleaned.split('\n');
      for (let i = 0; i < lines.length; i += 1) {
        const m = lines[i]!.match(/z-index\s*:\s*([1-9][0-9]+)/);
        if (m && Number(m[1]) >= 12) {
          violations.push(`${file.slice(uiSrcDir.length + 1)}:${i + 1}: ${lines[i]!.trim()}`);
        }
      }
    }
    expect(violations).toEqual([]);

    const pairModal = fs.readFileSync(path.join(uiSrcDir, 'components/modals/control_only_pair_modal.css'), 'utf8');
    const voiceBtn = fs.readFileSync(path.join(uiSrcDir, 'components/chat/composer_voice_btn.css'), 'utf8');
    const acpToast = fs.readFileSync(path.join(uiSrcDir, 'components/chat/ChatAcpToast.svelte'), 'utf8');
    const rail = fs.readFileSync(path.join(uiSrcDir, 'shells/wide/sidebar/activity_rail.css'), 'utf8');
    const chatPane = fs.readFileSync(path.join(uiSrcDir, 'components/chat/chat_pane.css'), 'utf8');
    const msgRail = fs.readFileSync(path.join(uiSrcDir, 'components/chat/ChatMessageRail.svelte'), 'utf8');

    expect(pairModal).toContain('z-index: var(--z-modal);');
    expect(voiceBtn).toContain('z-index: var(--z-toast);');
    expect(acpToast).toContain('z-index: var(--z-toast);');
    expect(rail).toContain('z-index: calc(var(--z-drawer) + 1);');
    expect(chatPane).toContain('z-index: calc(var(--z-sticky) + 1);');
    expect(msgRail).toContain('z-index: var(--z-sticky);');
  });

  it('C-8: ContextMenu uses linear <UiIcon name="check" size={12} /> with zero U+2713 glyph and retired ProjectSwitcher is deleted', async () => {
    const { fs, path, uiSrcDir } = await loadNodeHelpers();
    const ctxSrc = fs.readFileSync(path.join(uiSrcDir, 'components/common/ContextMenu.svelte'), 'utf8');
    expect(ctxSrc).not.toContain('\u2713');
    expect(ctxSrc).toContain('<UiIcon name="check" size={12} />');
    expect(fs.existsSync(path.join(uiSrcDir, 'shells/wide/sidebar/ProjectSwitcher.svelte'))).toBe(false);
    expect(fs.existsSync(path.join(uiSrcDir, 'shells/wide/sidebar/project_switcher.css'))).toBe(false);

    const { unmount } = render(ContextMenu, {
      open: true,
      x: 40,
      y: 40,
      items: [{ id: 'a', label: '已选中项', checked: true }],
      onClose: () => {},
    });
    const checkWrap = document.body.querySelector('.bf-menu-check');
    expect(checkWrap).not.toBeNull();
    expect(checkWrap?.querySelector('svg')).not.toBeNull();
    expect(checkWrap?.textContent ?? '').not.toContain('\u2713');
    unmount();
  });

  it('A-4 & A-6: BotFlowTablet pbxproj uses $(BOTFLOW_APPLE_TEAM_ID) with zero personal Team ID and rpc/client.ts has zero console.warn', async () => {
    const { fs, path, uiSrcDir, repoRoot } = await loadNodeHelpers();
    const pbxproj = fs.readFileSync(
      path.join(repoRoot, 'clients/mobile_shells/ios/BotFlowTablet.xcodeproj/project.pbxproj'),
      'utf8',
    );
    expect(pbxproj).not.toMatch(/DEVELOPMENT_TEAM = [A-Z0-9]{10};/);
    expect(pbxproj.match(/DEVELOPMENT_TEAM = "\$\(BOTFLOW_APPLE_TEAM_ID\)";/g)?.length).toBeGreaterThanOrEqual(2);

    const rpcClientSrc = fs.readFileSync(path.join(uiSrcDir, 'rpc/client.ts'), 'utf8');
    expect(rpcClientSrc).not.toContain('console.warn');
  });
});
