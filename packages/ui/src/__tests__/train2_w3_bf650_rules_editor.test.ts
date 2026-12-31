import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, render } from '@testing-library/svelte';
import { connStore } from '../bindings/conn.svelte';
import PrefsSettingsPane from '../components/settings/settings/PrefsSettingsPane.svelte';
import { mockRpcTransport } from './test_harness';

const SRC_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');

describe('BF-650 / BF-876 (S1228-033836-POWERPC): GlobalRulesCard permanently retired from Settings UI (T1-FE-S1A)', () => {
  beforeEach(() => {
    connStore.status = 'connected';
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('PrefsSettingsPane omits GlobalRulesCard, never fires agent.rules.get/set on mount, and retired files are deleted', () => {
    const rpcMethods: string[] = [];
    mockRpcTransport(async (req) => {
      rpcMethods.push(req.method);
      return { ok: true, result: {} };
    });

    const prefs = render(PrefsSettingsPane);
    expect(prefs.queryByTestId('global-rules-card')).toBeNull();
    expect(prefs.queryByTestId('global-rules-textarea')).toBeNull();
    expect(rpcMethods).not.toContain('agent.rules.get');
    expect(rpcMethods).not.toContain('agent.rules.set');

    expect(fs.existsSync(path.join(SRC_ROOT, 'components/settings/settings/GlobalRulesCard.svelte'))).toBe(false);
    expect(fs.existsSync(path.join(SRC_ROOT, 'components/settings/settings/global_rules_helpers.ts'))).toBe(false);
    expect(fs.existsSync(path.join(SRC_ROOT, 'components/settings/settings/global_rules_card.css'))).toBe(false);
  });
});
