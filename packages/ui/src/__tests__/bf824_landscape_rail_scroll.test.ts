import fs from 'node:fs';
import path from 'node:path';
import { describe, expect, it } from 'vitest';
import { render, screen } from '@testing-library/svelte';
import { pluginsStore } from '../bindings/plugins.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import ActivityRail from '../shells/wide/sidebar/ActivityRail.svelte';

describe('BF-824: Mobile landscape ActivityRail pinned top brand + scrollable lower region', () => {
  it('enforces pinned brand overflow:visible, hidden-scrollbar touch scroll region, profile_menu landscape clamp, and <=230L/<=250L CSS split', () => {
    const railCss = fs.readFileSync(
      path.resolve(__dirname, '../shells/wide/sidebar/activity_rail.css'),
      'utf8',
    );
    const brandCss = fs.readFileSync(
      path.resolve(__dirname, '../shells/wide/sidebar/activity_rail_brand.css'),
      'utf8',
    );
    const pmCss = fs.readFileSync(
      path.resolve(__dirname, '../shells/wide/sidebar/profile_menu.css'),
      'utf8',
    );

    expect(railCss.split('\n').length).toBeLessThanOrEqual(230);
    expect(brandCss.split('\n').length).toBeLessThanOrEqual(250);
    expect(railCss).toContain("@import './activity_rail_brand.css';");
    expect(railCss).toMatch(/\.bf-rail-pin-top\s*\{[^}]*overflow:\s*visible/s);
    expect(railCss).toMatch(/\.bf-rail-scroll\s*\{[^}]*overflow-y:\s*auto/s);
    expect(railCss).toMatch(/\.bf-rail-scroll\s*\{[^}]*scrollbar-width:\s*none/s);
    expect(railCss).toMatch(/\.bf-rail-scroll\s*\{[^}]*-webkit-overflow-scrolling:\s*touch/s);
    expect(railCss).toMatch(/\.bf-rail-scroll::-webkit-scrollbar\s*\{[^}]*display:\s*none/s);
    expect(railCss).toMatch(/\.bf-rail-bottom-grp\s*\{[^}]*margin-top:\s*auto/s);
    expect(pmCss).toContain('max-height: calc(100vh - 24px);');
    expect(pmCss).toContain('overflow-y: auto;');
    expect(pmCss).toMatch(/@media\s*\(max-height:\s*500px\)\s*and\s*\(orientation:\s*landscape\)/);
  });

  it('mounts pinned brand outside rail-scroll-region and keeps primary, 6 plugins, quota, and user avatar reachable inside rail-scroll-region', () => {
    workspaceStore.projects = [normalizeProject({ id: 1, name: 'P1', work_dir: '/tmp', manager_bot_id: 1 })];
    workspaceStore.bots = [normalizeBot({ id: 1, proj_id: 1, name: 'Lead', vendor: 'agy', is_manager: true })];
    pluginsStore.plugins = Array.from({ length: 6 }, (_, i) => ({
      id: `plug-${i + 1}`,
      name: `Plugin ${i + 1}`,
      version: '1.0.0',
      description: '',
      origin: `http://127.0.0.1:${9100 + i}`,
      entryUrl: `http://127.0.0.1:${9100 + i}`,
      enabled: true,
      trusted: true,
    }));

    const { container, unmount } = render(ActivityRail, {
      props: { activeSection: 'home', activeProjId: 1 },
    });
    const nav = container.querySelector('nav.bf-rail');
    const pinTop = screen.getByTestId('rail-pinned-brand');
    const scrollRegion = screen.getByTestId('rail-scroll-region');
    expect(pinTop.parentElement).toBe(nav);
    expect(scrollRegion.parentElement).toBe(nav);
    expect(scrollRegion.contains(pinTop)).toBe(false);
    expect(scrollRegion.contains(screen.getByTestId('rail-primary-zone'))).toBe(true);
    expect(scrollRegion.contains(screen.getByTestId('rail-plugin-zone'))).toBe(true);
    expect(scrollRegion.contains(screen.getByTestId('rail-quota-btn'))).toBe(true);
    expect(scrollRegion.contains(screen.getByTestId('rail-user-btn'))).toBe(true);
    unmount();
  });
});
