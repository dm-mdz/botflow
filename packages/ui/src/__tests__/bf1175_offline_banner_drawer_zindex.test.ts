// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import PrimaryUnreachableBanner from '../components/common/PrimaryUnreachableBanner.svelte';
import CompactLeftDrawer from '../shells/compact/CompactLeftDrawer.svelte';
import { mockHostBridge, resetTestHarness } from './test_harness';

function parseZToken(tokensCss: string, name: string): number {
  const m = tokensCss.match(new RegExp(`${name}\\s*:\\s*(\\d+)\\s*;`));
  expect(m, `token ${name} missing from tokens.css`).toBeTruthy();
  return Number(m![1]);
}

function extractRuleBlock(source: string, selectorRe: RegExp): string {
  const m = source.match(selectorRe);
  expect(m, `CSS rule ${selectorRe} not found`).toBeTruthy();
  return m![1] ?? '';
}

describe('BF-1175 (#1509): Offline PrimaryUnreachableBanner z-index stays strictly below CompactLeftDrawer (--z-drawer)', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    mockHostBridge({
      apiBaseUrl: 'http://127.0.0.1:41688',
      authToken: 'tok_test',
      isControlOnly: true,
      hostPlatform: 'android',
      formFactor: 'phone',
    });
  });

  afterEach(() => {
    cleanup();
    mockHostBridge(null);
    vi.restoreAllMocks();
  });

  it('enforces strict 6-tier z-index hierarchy in tokens.css and keeps .bf-pub / .bf-pub.is-in-flow / sibling banners below --z-drawer', () => {
    const tokensCss = fs.readFileSync(path.resolve(__dirname, '../styles/tokens.css'), 'utf8');
    const bannerSrc = fs.readFileSync(
      path.resolve(__dirname, '../components/common/PrimaryUnreachableBanner.svelte'),
      'utf8',
    );
    const drawerCss = fs.readFileSync(
      path.resolve(__dirname, '../shells/compact/compact_drawer.css'),
      'utf8',
    );
    const shellCss = fs.readFileSync(
      path.resolve(__dirname, '../shells/compact/compact_shell.css'),
      'utf8',
    );
    const chromeCss = fs.readFileSync(
      path.resolve(__dirname, '../shells/compact/compact_chrome.css'),
      'utf8',
    );
    const titleBarCss = fs.readFileSync(
      path.resolve(__dirname, '../components/common/title_bar.css'),
      'utf8',
    );

    // 1) Parse numeric 6-tier tokens from tokens.css
    const zBase = parseZToken(tokensCss, '--z-base');
    const zSticky = parseZToken(tokensCss, '--z-sticky');
    const zDrawer = parseZToken(tokensCss, '--z-drawer');
    const zPopover = parseZToken(tokensCss, '--z-popover');
    const zModal = parseZToken(tokensCss, '--z-modal');
    const zToast = parseZToken(tokensCss, '--z-toast');
    expect(zBase).toBeLessThan(zSticky);
    expect(zSticky).toBeLessThan(zDrawer);
    expect(zDrawer).toBeLessThan(zPopover);
    expect(zPopover).toBeLessThan(zModal);
    expect(zModal).toBeLessThan(zToast);

    // 2) .bf-pub uses --z-sticky (never --z-popover/--z-modal/--z-toast) and .bf-pub.is-in-flow uses --z-base
    const pubBlock = extractRuleBlock(bannerSrc, /\.bf-pub\s*\{([^}]*)\}/);
    expect(pubBlock).toMatch(/z-index\s*:\s*var\(--z-sticky\)\s*;/);
    expect(pubBlock).not.toMatch(/var\(--z-(?:popover|modal|toast|drawer)\)/);

    const inFlowBlock = extractRuleBlock(bannerSrc, /\.bf-pub\.is-in-flow\s*\{([^}]*)\}/);
    expect(inFlowBlock).toMatch(/position\s*:\s*relative\s*;/);
    expect(inFlowBlock).toMatch(/z-index\s*:\s*var\(--z-base\)\s*;/);

    // 3) LeftDrawer & scrim sit on --z-drawer (strictly above --z-sticky and --z-base)
    const drawerBlock = extractRuleBlock(drawerCss, /\.ph-drawer\s*\{([^}]*)\}/);
    expect(drawerBlock).toMatch(/z-index\s*:\s*var\(--z-drawer\)\s*;/);
    const scrimBlock = extractRuleBlock(shellCss, /\.ph-scrim\s*\{([^}]*)\}/);
    expect(scrimBlock).toMatch(/z-index\s*:\s*var\(--z-drawer\)\s*;/);

    // 4) Audit sibling banners (.ph-conn-banner & .bf-tb-bn) have 0 z-index exceeding --z-sticky
    const connBannerBlock = extractRuleBlock(chromeCss, /\.ph-conn-banner\s*\{([^}]*)\}/);
    expect(connBannerBlock).not.toMatch(/z-index\s*:/);
    const tbBannerBlock = extractRuleBlock(titleBarCss, /\.bf-tb-bn\s*\{([^}]*)\}/);
    expect(tbBannerBlock).not.toMatch(/z-index\s*:/);

    expect(zBase).toBeLessThan(zDrawer);
    expect(zSticky).toBeLessThan(zDrawer);
  });

  it('live renders PrimaryUnreachableBanner (inFlow=true & inFlow=false) alongside open CompactLeftDrawer with .ph-drawer-account intact', async () => {
    // 1) CompactShell inFlow=true banner + open LeftDrawer
    const inFlowBanner = render(PrimaryUnreachableBanner, {
      props: { forceVisible: true, inFlow: true },
    });
    const drawer = render(CompactLeftDrawer, {
      props: { open: true, onClose: vi.fn(), onOpenSubpage: vi.fn() },
    });
    await tick();

    const bannerEl = screen.getByTestId('primary-unreachable-banner');
    expect(bannerEl.classList.contains('bf-pub')).toBe(true);
    expect(bannerEl.classList.contains('is-in-flow')).toBe(true);

    const drawerEl = screen.getByTestId('phone-left-drawer');
    const scrimEl = screen.getByTestId('phone-drawer-scrim');
    const accountEl = drawerEl.querySelector('.ph-drawer-account');
    expect(drawerEl.classList.contains('ph-drawer')).toBe(true);
    expect(scrimEl.classList.contains('ph-scrim')).toBe(true);
    expect(accountEl).toBeTruthy();

    inFlowBanner.unmount();

    // 2) Non-in-flow floating banner (App.svelte) + open LeftDrawer
    const floatingBanner = render(PrimaryUnreachableBanner, {
      props: { forceVisible: true, inFlow: false },
    });
    await tick();

    const floatEl = screen.getByTestId('primary-unreachable-banner');
    expect(floatEl.classList.contains('bf-pub')).toBe(true);
    expect(floatEl.classList.contains('is-in-flow')).toBe(false);
    expect(screen.getByTestId('phone-left-drawer').querySelector('.ph-drawer-account')).toBeTruthy();

    floatingBanner.unmount();
    drawer.unmount();
  });
});
