import path from 'node:path';
import {
  clickWithEffectMirror,
  verifyReloadPersistence,
} from '../lib/gui_e2e_mirrors.mjs';

async function waitHydrated(page, testId, timeoutMs = 15000) {
  const loc = page.getByTestId(testId).first();
  await loc.waitFor({ state: 'visible', timeout: timeoutMs });
  return loc;
}

async function captureShot(page, outDir, name, metrics) {
  const filePath = path.join(outDir, `${name}.png`);
  await page.screenshot({ path: filePath });
  metrics.screenshots.push(filePath);
  return filePath;
}

async function assertIpadHostContract(page) {
  const info = await page.evaluate(() => ({
    isControlOnly: window.bfHost?.isControlOnly,
    hostPlatform: window.bfHost?.hostPlatform,
    openDirDialogType: typeof window.bfHost?.openDirDialog,
    openFileDialogType: typeof window.bfHost?.openFileDialog,
    openPathSafeType: typeof window.bfHost?.openPathSafe,
    hidden: document.hidden,
  }));
  if (
    info.isControlOnly !== true ||
    info.hostPlatform !== 'ipad' ||
    info.openDirDialogType !== 'undefined' ||
    info.openFileDialogType !== 'undefined' ||
    info.openPathSafeType !== 'function' ||
    info.hidden !== false
  ) {
    throw new Error(`iPad ControlOnlyHost contract broken: ${JSON.stringify(info)}`);
  }
  return info;
}

export async function runIpadGoldenJourneys({ page, rpc, metrics, outDir, seed }) {
  await assertIpadHostContract(page);
  await waitHydrated(page, 'home-pane');

  // J1 (iPad): Home Board & Hierarchy (BF-641) + reload round-trip
  await waitHydrated(page, `home-project-card-${seed.projId}`);
  await verifyReloadPersistence(page, metrics, {
    label: 'iPad-J1-home-mode-compact',
    mutate: async () => {
      await clickWithEffectMirror(page, page.getByTestId('home-mode-compact-btn'), metrics, {
        label: 'iPad-J1:home-mode-compact-btn',
        effectTimeoutMs: 1200,
      });
      await waitHydrated(page, `home-compact-card-${seed.dirId}`);
      const leadTopCards = await page.getByTestId(`home-compact-card-${seed.leadId}`).count();
      if (leadTopCards !== 0) {
        throw new Error(`iPad BF-641 violated: Foreman ${seed.leadId} rendered as top-level compact card`);
      }
    },
    readServerId: async () => `ipad-proj-${seed.projId}:compact`,
    verifyAfterReload: async () => {
      await assertIpadHostContract(page);
      await waitHydrated(page, `home-compact-card-${seed.dirId}`);
    },
  });
  await clickWithEffectMirror(page, page.getByTestId('home-mode-detailed-btn'), metrics, {
    label: 'iPad-J1:home-mode-detailed-btn',
    effectTimeoutMs: 1200,
  });
  await captureShot(page, outDir, 'ipad_j1_home', metrics);
  metrics.journeys.push({ id: 'J1', mode: 'ipad', ok: true });

  // J2 + J3 (iPad): Sidebar & Real Chat Send via bf_tablet_host_shim -> rpc.http -> window.fetch
  await clickWithEffectMirror(page, page.getByTestId('rail-chat-btn'), metrics, {
    label: 'iPad-J2:rail-chat-btn',
    effectTimeoutMs: 1500,
  });
  await waitHydrated(page, `sidebar-tree-proj-${seed.projId}`);
  await clickWithEffectMirror(page, page.getByTestId(`sidebar-director-row-${seed.dirId}`), metrics, {
    label: 'iPad-J2:sidebar-director-row',
    effectTimeoutMs: 1500,
  });
  await waitHydrated(page, 'chat-pane');
  const ipadMsg = `BF-656 iPad ControlOnly msg ${Date.now()}`;
  await verifyReloadPersistence(page, metrics, {
    label: 'iPad-J3-chat-send-persist',
    mutate: async () => {
      await page.getByTestId('composer-textarea').fill(ipadMsg);
      await clickWithEffectMirror(page, page.getByTestId('composer-send-btn'), metrics, {
        label: 'iPad-J3:composer-send-btn',
        effectTimeoutMs: 2500,
      });
      await page.waitForTimeout(400);
    },
    readServerId: async () => {
      const hist = await rpc('chat.msg.history', { conv_id: seed.convId, limit: 20 });
      const items = Array.isArray(hist) ? hist : (hist?.items ?? hist?.messages ?? []);
      const hit = items.find((m) => String(m.body_text ?? m.text ?? '').includes(ipadMsg));
      return hit ? String(hit.id ?? hit.msg_id) : '';
    },
    verifyAfterReload: async (id) => {
      await assertIpadHostContract(page);
      const hist = await rpc('chat.msg.history', { conv_id: seed.convId, limit: 20 });
      const items = Array.isArray(hist) ? hist : (hist?.items ?? hist?.messages ?? []);
      if (!items.some((m) => String(m.id ?? m.msg_id) === String(id))) {
        throw new Error(`iPad message ${id} missing after reload`);
      }
      await clickWithEffectMirror(page, page.getByTestId('rail-chat-btn'), metrics, {
        label: 'iPad-J3:reopen-chat-after-reload',
        effectTimeoutMs: 1500,
      });
      await waitHydrated(page, `sidebar-director-row-${seed.dirId}`);
      await clickWithEffectMirror(page, page.getByTestId(`sidebar-director-row-${seed.dirId}`), metrics, {
        label: 'iPad-J3:reopen-director-after-reload',
        effectTimeoutMs: 1500,
      });
      await waitHydrated(page, 'chat-pane');
      await page.getByTestId('chat-pane').getByText(ipadMsg).first().waitFor({ state: 'visible', timeout: 10_000 });
    },
  });
  await captureShot(page, outDir, 'ipad_j3_chat', metrics);
  metrics.journeys.push({ id: 'J2+J3', mode: 'ipad', ok: true });

  // J4 (iPad): Settings Bot Model subtab & openPathSafe bridge
  await clickWithEffectMirror(page, page.getByTestId('rail-user-btn'), metrics, {
    label: 'iPad-J4:rail-user-btn',
    effectTimeoutMs: 1200,
  });
  await clickWithEffectMirror(page, page.getByTestId('profile-settings-btn'), metrics, {
    label: 'iPad-J4:profile-settings-btn',
    effectTimeoutMs: 1200,
  });
  await waitHydrated(page, 'settings-modal');
  await clickWithEffectMirror(page, page.getByTestId('settings-nav-permissions'), metrics, {
    label: 'iPad-J4:settings-nav-permissions',
    effectTimeoutMs: 1200,
  });
  await waitHydrated(page, 'bot-model-subtab');
  const openRes = await page.evaluate(() => window.bfHost.openPathSafe('https://example.com'));
  if (!openRes || openRes.ok !== true) {
    throw new Error(`iPad openPathSafe failed: ${JSON.stringify(openRes)}`);
  }
  await page.keyboard.press('Escape');
  await page.waitForTimeout(200);
  metrics.journeys.push({ id: 'J4', mode: 'ipad', ok: true });

  // J6 (iPad): Tools & Plugins (0 openDirDialog crash)
  await clickWithEffectMirror(page, page.getByTestId('rail-tools-btn'), metrics, {
    label: 'iPad-J6:rail-tools-btn',
    effectTimeoutMs: 1500,
  });
  await waitHydrated(page, 'tools-plugins-pane');
  await clickWithEffectMirror(page, page.getByTestId('tools-pill-plugins'), metrics, {
    label: 'iPad-J6:tools-pill-plugins',
    effectTimeoutMs: 1000,
  });
  await captureShot(page, outDir, 'ipad_j6_tools', metrics);
  metrics.journeys.push({ id: 'J6', mode: 'ipad', ok: true });

  // J7 (iPad): Files Pane (ControlOnlyHost path input, no native dir picker)
  await clickWithEffectMirror(page, page.getByTestId('rail-files-btn'), metrics, {
    label: 'iPad-J7:rail-files-btn',
    effectTimeoutMs: 1500,
  });
  await waitHydrated(page, 'files-pane');
  await waitHydrated(page, 'file-path-input');
  metrics.journeys.push({ id: 'J7', mode: 'ipad', ok: true });

  // J8 (iPad): Usage Stats (BF-633)
  await clickWithEffectMirror(page, page.getByTestId('rail-usage-btn'), metrics, {
    label: 'iPad-J8:rail-usage-btn',
    effectTimeoutMs: 1500,
  });
  await waitHydrated(page, 'usage-pane');
  await waitHydrated(page, 'usage-kpi-turns');
  await captureShot(page, outDir, 'ipad_j8_usage', metrics);
  metrics.journeys.push({ id: 'J8', mode: 'ipad', ok: true });

  // J9 (iPad): Tasks Pane
  await clickWithEffectMirror(page, page.getByTestId('rail-tasks-btn'), metrics, {
    label: 'iPad-J9:rail-tasks-btn',
    effectTimeoutMs: 1500,
  });
  await waitHydrated(page, 'tasks-pane');
  await clickWithEffectMirror(page, page.getByTestId('tasks-refresh-btn'), metrics, {
    label: 'iPad-J9:tasks-refresh-btn',
    effectTimeoutMs: 2000,
  });
  metrics.journeys.push({ id: 'J9', mode: 'ipad', ok: true });
}
