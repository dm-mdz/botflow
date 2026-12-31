import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { describe, expect, it } from 'vitest';
import {
  assertTargetFilesZeroCssIssues,
  assertZeroCssCollisionsAndOrphans,
  auditFilesForCssIsolation,
  auditUiCssIsolation,
} from './css_isolation_audit';

const UI_SRC_ROOT = path.resolve(__dirname, '..');

describe('T4-R2-S1 Permanent CSS Isolation Gate Engine', () => {
  it('passes clean isolated CSS and Svelte files with zero collisions, zero :global() in .css, and zero orphans', () => {
    const report = auditFilesForCssIsolation([
      {
        path: 'components/alpha/alpha.css',
        content: `
          /* .ignored-comment-class { color: red; } */
          .bf-alpha-card { padding: 8px; }
          .bf-alpha-card.is-open { opacity: 1; }
          @media (max-width: 600px) {
            .bf-alpha-title { font-size: 14px; }
          }
          @keyframes alphaPulse {
            from { opacity: 0.4; }
            to { opacity: 1; }
          }
        `,
      },
      {
        path: 'components/beta/beta.css',
        content: `
          .bf-beta-card { padding: 12px; }
          .bf-beta-card .is-open { opacity: 0.9; }
        `,
      },
      {
        path: 'components/gamma/Gamma.svelte',
        content: `
          <script lang="ts">
            let active = $state(true);
            const tone = 'ok';
          </script>
          <div class="bf-gamma-wrap" class:is-active={active}>
            <span class={\`bf-gamma-pill-\${tone}\`}>Hi</span>
          </div>
          <style>
            .bf-gamma-wrap { display: flex; }
            .bf-gamma-wrap.is-active { gap: 6px; }
            .bf-gamma-pill-ok { font-weight: 600; }
            :global(.bf-external-host) { margin: 0; }
          </style>
        `,
      },
    ]);

    expect(report.ok).toBe(true);
    expect(report.cssFilesScanned).toBe(2);
    expect(report.svelteFilesScanned).toBe(1);
    expect(report.bareClassCollisions).toEqual([]);
    expect(report.globalInCssViolations).toEqual([]);
    expect(report.orphanedSvelteStyles).toEqual([]);
  });

  it('catches cross-file bare class collisions in plain .css files (negative)', () => {
    const report = auditFilesForCssIsolation([
      { path: 'a.css', content: '.bf-shared-btn { color: var(--c1); }' },
      { path: 'b.css', content: '.bf-shared-btn { color: var(--c2); }' },
    ]);

    expect(report.ok).toBe(false);
    expect(report.bareClassCollisions).toHaveLength(1);
    expect(report.bareClassCollisions[0]?.className).toBe('bf-shared-btn');
    expect(report.bareClassCollisions[0]?.occurrences.map((o) => o.file)).toEqual(['a.css', 'b.css']);
  });

  it('catches :global( syntax leaked into plain .css files (negative)', () => {
    const report = auditFilesForCssIsolation([
      {
        path: 'bad_global.css',
        content: `
          /* :global(.commented-out) { display: block; } */
          :global(html[data-desktop='electron']) .bf-bar { border: none; }
        `,
      },
    ]);

    expect(report.ok).toBe(false);
    expect(report.globalInCssViolations).toHaveLength(1);
    expect(report.globalInCssViolations[0]?.file).toBe('bad_global.css');
    expect(report.globalInCssViolations[0]?.line).toBe(3);
  });

  it('catches orphaned scoped classes inside Svelte <style> blocks (negative)', () => {
    const report = auditFilesForCssIsolation([
      {
        path: 'Orphaned.svelte',
        content: `
          <div class="bf-live-box">hello</div>
          <style>
            .bf-live-box { display: block; }
            .bf-dead-orphan { color: var(--color-danger); }
          </style>
        `,
      },
    ]);

    expect(report.ok).toBe(false);
    expect(report.orphanedSvelteStyles).toHaveLength(1);
    expect(report.orphanedSvelteStyles[0]?.className).toBe('bf-dead-orphan');
    expect(report.orphanedSvelteStyles[0]?.file).toBe('Orphaned.svelte');
  });

  it('assertZeroCssCollisionsAndOrphans passes on clean temp dir and throws on dirty temp dir (T4-INT gate contract)', () => {
    const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'bf-css-iso-gate-'));
    try {
      const cleanDir = path.join(tmpDir, 'clean');
      fs.mkdirSync(cleanDir, { recursive: true });
      fs.writeFileSync(path.join(cleanDir, 'one.css'), '.bf-one { padding: 4px; }\n', 'utf8');
      fs.writeFileSync(path.join(cleanDir, 'two.css'), '.bf-two { padding: 8px; }\n', 'utf8');
      fs.writeFileSync(
        path.join(cleanDir, 'Card.svelte'),
        '<div class="bf-card-inner">ok</div><style>.bf-card-inner { display: flex; }</style>\n',
        'utf8',
      );
      const cleanReport = assertZeroCssCollisionsAndOrphans(cleanDir);
      expect(cleanReport.ok).toBe(true);

      const dirtyDir = path.join(tmpDir, 'dirty');
      fs.mkdirSync(dirtyDir, { recursive: true });
      fs.writeFileSync(path.join(dirtyDir, 'x.css'), '.bf-dup { margin: 0; }\n:global(.x) { gap: 4px; }\n', 'utf8');
      fs.writeFileSync(path.join(dirtyDir, 'y.css'), '.bf-dup { margin: 4px; }\n', 'utf8');
      fs.writeFileSync(
        path.join(dirtyDir, 'Dead.svelte'),
        '<div class="bf-used">x</div><style>.bf-used{display:block;}.bf-unused{display:none;}</style>\n',
        'utf8',
      );
      expect(() => assertZeroCssCollisionsAndOrphans(dirtyDir)).toThrow(/CSS Isolation Gate FAILED/);
    } finally {
      fs.rmSync(tmpDir, { recursive: true, force: true });
    }
  });

  it('verifies all T4-R2-S1 slice files introduce zero CSS collisions, zero :global() in .css, and zero Svelte style orphans against live repo', () => {
    const liveReport = auditUiCssIsolation(UI_SRC_ROOT);
    expect(liveReport.cssFilesScanned).toBeGreaterThan(20);
    expect(liveReport.svelteFilesScanned).toBeGreaterThan(50);

    const sliceRes = assertTargetFilesZeroCssIssues(UI_SRC_ROOT, [
      'components/workbench/workbench/device_remote_desk_popover.css',
      'components/workbench/workbench/bot_devices_tab.css',
      'components/workbench/workbench/DeviceRemoteDeskPopover.svelte',
      'components/workbench/workbench/DeviceSquareCard.svelte',
      'components/workbench/workbench/BotDevicesTab.svelte',
      'components/common/PrimaryUnreachableBanner.svelte',
      'shells/wide/sidebar/ActivityRail.svelte',
      'components/settings/settings/PrefsSettingsPane.svelte',
    ]);
    expect(sliceRes.collisionsInvolvingTargets).toEqual([]);
    expect(sliceRes.globalInCssInTargets).toEqual([]);
    expect(sliceRes.orphansInTargets).toEqual([]);
  });
});
