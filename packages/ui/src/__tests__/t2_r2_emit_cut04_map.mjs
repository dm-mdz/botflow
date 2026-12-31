#!/usr/bin/env node
/**
 * T2-M05B / TC-CUT-04 Standalone Artifact Emitter (`cut04_map.json`).
 *
 * Inspects `packages/ui/src/__tests__/t2_core_cut04_obligations.test.ts` to record
 * exact line numbers for ALL 7 retired-Dart runtime obligations, runs Vitest live
 * on that test file (0 skipped, 100% PASS), and emits `cut04_map.json` to `--out <path>`
 * (or stdout if `--out` is omitted).
 */
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const REPO_ROOT = path.resolve(__dirname, '../../../..');
const TEST_REL = 'packages/ui/src/__tests__/t2_core_cut04_obligations.test.ts';
const TEST_ABS = path.join(REPO_ROOT, TEST_REL);

function parseArgs(argv) {
  let outPath = '';
  for (let i = 0; i < argv.length; i += 1) {
    if ((argv[i] === '--out' || argv[i] === '--out-json') && argv[i + 1]) {
      outPath = path.resolve(argv[i + 1]);
      i += 1;
    }
  }
  return { outPath };
}

const OBLIGATIONS = [
  {
    id: 'CUT-04-1',
    legacyTest: 'primary_connector',
    contract: 'QR verifySignature fail-closed + role_tier=1 + 300s expiry',
    pattern: /Obligation #1 \(primary_connector\)/,
    prodModule: 'packages/core/transport/pair_qr.ts',
  },
  {
    id: 'CUT-04-2',
    legacyTest: 'remote_media_controller',
    contract: 'emergencyKill <100ms + 0x04 + inactive vs paused privacy',
    pattern: /Obligation #2 \(remote_media_controller\)/,
    prodModule: 'packages/core/state/remote/media_lifecycle.ts',
  },
  {
    id: 'CUT-04-3',
    legacyTest: 'rpc_wire_contract',
    contract: 'task.create C11 wire keys bot_id/desc/id',
    pattern: /Obligation #3 \(rpc_wire_contract\)/,
    prodModule: 'packages/ui/src/bindings/tasks_rpc_ops.ts',
  },
  {
    id: 'CUT-04-4',
    legacyTest: 'w3_bf679',
    contract: 'KeyedDebounce & ReconnectTimer pause vs dispose',
    pattern: /Obligation #4 \(w3_bf679\)/,
    prodModule: 'packages/core/state/shared/timer_guards.ts',
  },
  {
    id: 'CUT-04-5',
    legacyTest: 'w3_bf681',
    contract: 'WS_DISCONNECT 60s coalescing + totalSuppressed',
    pattern: /Obligation #5 \(w3_bf681\)/,
    prodModule: 'packages/ui/src/lib/client_diag_ring.ts',
  },
  {
    id: 'CUT-04-6',
    legacyTest: 'bf475',
    contract: 'resolveDeliveryMode steer vs auto + BF_CHAT_E_QUEUE_FULL (-207012)',
    pattern: /Obligation #6 \(bf475\)/,
    prodModule: 'packages/core/state/chat/delivery_mode.ts',
  },
  {
    id: 'CUT-04-7',
    legacyTest: 'bf662',
    contract: 'cross-host draftsByConv lossless migration',
    pattern: /Obligation #7 \(bf662\)/,
    prodModule: 'packages/ui/src/bindings/drafts.svelte.ts',
  },
];

function main() {
  const { outPath } = parseArgs(process.argv.slice(2));
  assert.ok(fs.existsSync(TEST_ABS), `Missing CUT-04 test file: ${TEST_ABS}`);
  const lines = fs.readFileSync(TEST_ABS, 'utf8').split(/\r?\n/);

  const vitestBin = path.join(REPO_ROOT, 'packages/ui/node_modules/.bin/vitest');
  const rawJson = execFileSync(
    vitestBin,
    ['run', 'src/__tests__/t2_core_cut04_obligations.test.ts', '--reporter=json'],
    {
      cwd: path.join(REPO_ROOT, 'packages/ui'),
      env: { ...process.env, TZ: 'UTC' },
      encoding: 'utf8',
    },
  );
  const parsed = JSON.parse(rawJson.slice(rawJson.indexOf('{')));
  assert.equal(parsed.success, true, 'CUT-04 Vitest run failed');
  assert.equal(parsed.numFailedTests, 0, 'CUT-04 must have 0 failed tests');
  assert.equal(parsed.numPendingTests, 0, 'CUT-04 must have 0 skipped/pending tests');
  const assertions = parsed.testResults?.[0]?.assertionResults ?? [];

  const entries = OBLIGATIONS.map((ob) => {
    const lineIdx = lines.findIndex((l) => ob.pattern.test(l));
    assert.ok(lineIdx >= 0, `Could not locate ${ob.id} in ${TEST_REL}`);
    const matched = assertions.find((a) => ob.pattern.test(a.title || a.fullName || ''));
    assert.ok(matched, `Vitest did not execute ${ob.id}`);
    assert.equal(matched.status, 'passed', `${ob.id} status=${matched.status}`);
    return {
      id: ob.id,
      legacy_test: ob.legacyTest,
      contract: ob.contract,
      prod_module: ob.prodModule,
      test_file: `${TEST_REL}:${lineIdx + 1}`,
      test_title: matched.title,
      status: 'PASS',
      duration_ms: matched.duration ?? 0,
    };
  });

  const payload = {
    schema: 'bf.t2.cut04_map.v1',
    generated_at: new Date().toISOString(),
    total_obligations: entries.length,
    passed_obligations: entries.filter((e) => e.status === 'PASS').length,
    skipped_tests: parsed.numPendingTests,
    total_vitest_cases: parsed.numTotalTests,
    entries,
  };
  assert.equal(payload.passed_obligations, 7, 'All 7/7 CUT-04 obligations MUST PASS');

  if (outPath) {
    fs.mkdirSync(path.dirname(outPath), { recursive: true });
    fs.writeFileSync(outPath, JSON.stringify(payload, null, 2) + '\n', 'utf8');
  }
  console.log(`T2_R2_CUT04_MAP PASS ${JSON.stringify({ total: 7, passed: 7, outPath: outPath || 'stdout' })}`);
}

main();
