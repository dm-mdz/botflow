import { readFileSync } from 'node:fs';
import path from 'node:path';
import { describe, expect, it } from 'vitest';

const readUi = (rel: string): string => readFileSync(path.resolve(process.cwd(), rel), 'utf8');

describe('BF-840: Android/Compact Crisp Scale Calibration & Scoped .bf-phone-shell Tokens', () => {
  it('enforces -webkit-text-size-adjust: 100% & text-size-adjust: 100% in tokens.css within LOC budget', () => {
    const tokensCss = readUi('src/styles/tokens.css');
    expect(tokensCss.split('\n').length).toBeLessThanOrEqual(595);
    expect(tokensCss).toContain('-webkit-text-size-adjust: 100%;');
    expect(tokensCss).toContain('text-size-adjust: 100%;');
    // BF-840 compact geometry tokens MUST NOT leak into global :root (must stay scoped inside .bf-phone-shell)
    expect(tokensCss).not.toContain('--ph-topbar-pill-h:');
    expect(tokensCss).not.toContain('--ph-cap-btn-sz:');
  });

  it('defines all 14 calibrated f03e761b geometry tokens + <=365px micro-guard strictly inside .bf-phone-shell in compact_shell.css', () => {
    const shellCss = readUi('src/shells/compact/compact_shell.css');
    expect(shellCss.split('\n').length).toBeLessThanOrEqual(285);
    const phoneShellBlock = shellCss.match(/\.bf-phone-shell\s*\{([^}]*)\}/)?.[1] ?? '';
    expect(phoneShellBlock.length).toBeGreaterThan(100);
    for (const expected of [
      '--ph-topbar-pill-h: 36px;',
      '--ph-circle-btn-sz: 36px;',
      '--ph-topbar-proj-fs: 13.5px;',
      '--ph-dock-h: 58px;',
      '--ph-dock-item-h: 48px;',
      '--ph-cap-min-h: 44px;',
      '--ph-cap-btn-sz: 32px;',
      '--ph-cap-input-fs: 16px;',
      '--ph-chat-name-fs: 14.5px;',
      '--ph-chat-body-fs: 14.5px;',
      '--ph-search-h: 38px;',
      '--ph-card-radius: 16px;',
      '--ph-bot-name-fs: 14px;',
      '--ph-act-btn-h: 38px;',
    ]) {
      expect(phoneShellBlock).toContain(expected);
    }
    expect(shellCss).toMatch(
      /html\[data-host-platform='android'\]\s+\.bf-phone-shell,\s*html\[data-host-platform='harmonyos'\]\s+\.bf-phone-shell\s*\{[^}]*--ph-cap-input-fs:\s*14\.5px;/s,
    );
    expect(shellCss).toMatch(/@media\s*\(max-width:\s*365px\)\s*\{\s*\.bf-phone-shell\s*\{[^}]*--ph-dock-h:\s*56px;[^}]*--ph-topbar-pill-h:\s*34px;/s);
  });

  it('wires BF-840 tokens across compact_chrome.css, compact_chat.css (unified 32px composer buttons), and bot_sidebar.css .is-portrait', () => {
    const chromeCss = readUi('src/shells/compact/compact_chrome.css');
    const chatCss = readUi('src/shells/compact/compact_chat.css');
    const sidebarCss = readUi('src/shells/wide/sidebar/bot_sidebar.css');

    expect(chromeCss.split('\n').length).toBeLessThanOrEqual(400);
    expect(chatCss.split('\n').length).toBeLessThanOrEqual(378);

    // Chrome topbar & dock tokens
    expect(chromeCss).toContain('height: var(--ph-topbar-pill-h, 36px);');
    expect(chromeCss).toContain('width: var(--ph-circle-btn-sz, 36px);');
    expect(chromeCss).toContain('font-size: var(--ph-topbar-proj-fs, 13.5px);');
    expect(chromeCss).toContain('height: var(--ph-dock-h, 58px);');
    expect(chromeCss).toContain('height: var(--ph-dock-item-h, 48px);');

    // Chat header, body, and unified 32px +, Voice, Send circular buttons
    expect(chatCss).toContain('font-size: var(--ph-chat-name-fs, 14.5px);');
    expect(chatCss).toContain('font-size: var(--ph-chat-body-fs, 14.5px);');
    expect(chatCss).toContain('min-height: var(--ph-cap-min-h, 44px);');
    expect(chatCss).toContain('.ph-composer-wrap .phone-capsule .bf-voice-btn { width: var(--ph-cap-btn-sz, 32px); height: var(--ph-cap-btn-sz, 32px); }');
    expect(chatCss).toMatch(/\.ph-cap-ico-btn\s*\{[^}]*width:\s*var\(--ph-cap-btn-sz,\s*32px\);[^}]*height:\s*var\(--ph-cap-btn-sz,\s*32px\);/s);
    expect(chatCss).toMatch(/\.ph-cap-action-btn\s*\{[^}]*width:\s*var\(--ph-cap-btn-sz,\s*32px\);[^}]*height:\s*var\(--ph-cap-btn-sz,\s*32px\);/s);
    expect(chatCss).toMatch(/\.ph-cap-input\s*\{[^}]*font-size:\s*16px;/s);
    expect(chatCss).toMatch(
      /html\[data-host-platform='android'\]\s+\.ph-cap-input,\s*html\[data-host-platform='harmonyos'\]\s+\.ph-cap-input\s*\{[^}]*font-size:\s*var\(--ph-cap-input-fs,\s*14\.5px\);/s,
    );

    // BF-863: Portrait BotSidebar full-width touch-friendly tokens
    expect(sidebarCss).toContain('.bf-sidebar.is-portrait');
    expect(sidebarCss).toContain('width: 100%;');
    expect(sidebarCss).toContain('height: 36px;');
    expect(sidebarCss).toContain('min-height: 44px;');
    expect(sidebarCss).toContain('font-size: var(--ph-bot-name-fs, 14px);');
  });
});
