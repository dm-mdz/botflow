import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { describe, expect, it, vi } from 'vitest';
import type { BrowserAclRule } from '../components/settings/settings/bot_exec_helpers';
import BrowserTab from '../components/workbench/workbench/BrowserTab.svelte';
import { evaluateBrowserUrlAcl } from '../components/workbench/workbench/browser_acl_match';
import { mockHostBridge, mockRpcTransport } from './test_harness';

function makeRule(partial: Partial<BrowserAclRule> & Pick<BrowserAclRule, 'mode' | 'pattern'>): BrowserAclRule {
  return {
    id: partial.id ?? 1,
    projId: partial.projId ?? 1,
    mode: partial.mode,
    pattern: partial.pattern,
    action: partial.mode === 'whitelist' ? 'allow' : 'block',
    enabled: partial.enabled ?? true,
  };
}

describe('BF-341: BrowserTab address bar ACL enforcement', () => {
  it('evaluateBrowserUrlAcl mirrors backend blacklist/whitelist/glob/userinfo/disabled semantics', () => {
    const rules: BrowserAclRule[] = [
      makeRule({ id: 1, mode: 'blacklist', pattern: '*.evil.com' }),
      makeRule({ id: 2, mode: 'blacklist', pattern: 'https://blocked.test/admin/*' }),
      makeRule({ id: 3, mode: 'blacklist', pattern: 'disabled.evil.org', enabled: false }),
    ];

    expect(evaluateBrowserUrlAcl('https://sub.evil.com/path', rules)).toEqual({
      allowed: false,
      reason: 'blacklist',
      matchedPattern: '*.evil.com',
    });

    // Userinfo smuggling attempt must still match real host
    expect(evaluateBrowserUrlAcl('https://safe.com@sub.evil.com/login', rules)).toEqual({
      allowed: false,
      reason: 'blacklist',
      matchedPattern: '*.evil.com',
    });

    // Full URL rule matches case-insensitively
    expect(evaluateBrowserUrlAcl('https://BLOCKED.TEST/admin/users', rules)).toEqual({
      allowed: false,
      reason: 'blacklist',
      matchedPattern: 'https://blocked.test/admin/*',
    });

    // Non-matching path on blocked.test is allowed
    expect(evaluateBrowserUrlAcl('https://blocked.test/public', rules)).toEqual({
      allowed: true,
    });

    // Disabled blacklist rule does not block
    expect(evaluateBrowserUrlAcl('https://disabled.evil.org', rules)).toEqual({
      allowed: true,
    });

    // Whitelist mode allows matched host and denies unmatched host
    const wlRules: BrowserAclRule[] = [
      makeRule({ id: 10, mode: 'whitelist', pattern: 'docs.example.com' }),
      makeRule({ id: 11, mode: 'whitelist', pattern: 'https://api.example.com/v1/*' }),
      makeRule({ id: 12, mode: 'blacklist', pattern: 'https://api.example.com/v1/secret*' }),
    ];
    expect(evaluateBrowserUrlAcl('https://docs.example.com/guide', wlRules)).toEqual({
      allowed: true,
    });
    expect(evaluateBrowserUrlAcl('https://api.example.com/v1/items', wlRules)).toEqual({
      allowed: true,
    });
    expect(evaluateBrowserUrlAcl('https://api.example.com/v1/secret-key', wlRules)).toEqual({
      allowed: false,
      reason: 'blacklist',
      matchedPattern: 'https://api.example.com/v1/secret*',
    });
    expect(evaluateBrowserUrlAcl('https://other.site.org', wlRules)).toEqual({
      allowed: false,
      reason: 'whitelist',
    });
  });

  it('BrowserTab blocks blacklisted URL before browserViewNavigate and shows red alert without hanging', async () => {
    const navSpy = vi.fn().mockResolvedValue({ ok: true });
    mockHostBridge({ browserViewNavigate: navSpy });

    const rpcCalls: string[] = [];
    mockRpcTransport(async (req) => {
      rpcCalls.push(req.method);
      if (req.method === 'tool.browser.acl.list') {
        return {
          ok: true,
          result: {
            rules: [
              { id: 1, proj_id: 3, mode: 'blacklist', pattern: '*blocked.example.com', enabled: true },
              { id: 2, proj_id: 3, mode: 'whitelist', pattern: 'allowed.example.com', enabled: true },
            ],
          },
        };
      }
      return { ok: true, result: { ok: true } };
    });

    render(BrowserTab, { projId: 3 });

    const urlInput = screen.getByTestId('browser-url-input') as HTMLInputElement;
    await fireEvent.input(urlInput, { target: { value: 'https://app.blocked.example.com/home' } });
    await fireEvent.click(screen.getByTestId('browser-go-btn'));

    await waitFor(() => {
      const alertEl = screen.getByTestId('browser-acl-blocked-alert');
      expect(alertEl.textContent).toContain('https://app.blocked.example.com/home');
      expect(alertEl.textContent).toContain('*blocked.example.com');
      expect(alertEl.classList.contains('is-err')).toBe(true);
    });
    expect(navSpy).toHaveBeenCalledTimes(0);
    expect(rpcCalls).not.toContain('tool.browser.cdp');
    expect(screen.getByTestId('browser-acl-blocked-stage')).toBeTruthy();
    expect(screen.queryByText('正在加载内置浏览器…')).toBeNull();

    // BF-487:
    // Old expectation: BrowserTab navigated via both browserViewNavigate AND redundant tool.browser.cdp (which broke human nav under takeover lock).
    // New expectation: Navigating to whitelisted URL succeeds via native hostBridge.browserViewNavigate without calling tool.browser.cdp.
    await fireEvent.input(urlInput, { target: { value: 'https://allowed.example.com/docs' } });
    await fireEvent.click(screen.getByTestId('browser-go-btn'));

    await waitFor(() => {
      expect(navSpy).toHaveBeenCalledTimes(1);
      expect(navSpy).toHaveBeenCalledWith(3, 'https://allowed.example.com/docs');
    });
    expect(rpcCalls).not.toContain('tool.browser.cdp');
    expect(screen.queryByTestId('browser-acl-blocked-alert')).toBeNull();
  });
});
