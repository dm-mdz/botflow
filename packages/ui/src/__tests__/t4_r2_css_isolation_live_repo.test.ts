import path from 'node:path';
import { describe, expect, it } from 'vitest';
import { assertZeroCssCollisionsAndOrphans } from './css_isolation_audit';

const UI_SRC_DIR = path.resolve(__dirname, '..');

describe('BF-798 Permanent 0-Allowlist Live-Repo CSS Isolation Gate', () => {
  it('enforces zero cross-file bare class collisions, zero :global() in .css, and zero orphaned Svelte <style> classes across packages/ui/src', () => {
    const report = assertZeroCssCollisionsAndOrphans(UI_SRC_DIR);
    expect(report.ok).toBe(true);
    expect(report.cssFilesScanned).toBeGreaterThan(20);
    expect(report.svelteFilesScanned).toBeGreaterThan(50);
    expect(report.bareClassCollisions).toEqual([]);
    expect(report.globalInCssViolations).toEqual([]);
    expect(report.orphanedSvelteStyles).toEqual([]);
  });
});
