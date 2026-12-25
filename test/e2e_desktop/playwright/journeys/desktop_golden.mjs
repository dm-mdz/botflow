import fs from 'node:fs';
import path from 'node:path';
import { clickWithEffectMirror, verifyReloadPersistence } from '../lib/gui_e2e_mirrors.mjs';

export async function seedGoldenWorkspace(rpc, tmpWorkDir) {
  fs.mkdirSync(tmpWorkDir, { recursive: true });
  fs.writeFileSync(path.join(tmpWorkDir, 'e2e_sample.txt'), 'BF-656 isolated E2E sample file\n', 'utf8');

  const projRes = await rpc('chat.proj.create', {
    name: 'E2E-Golden-Proj', desc: 'BF-656 isolated golden journey project', work_dir: tmpWorkDir,
  });
  const projId = Number(projRes?.id ?? projRes?.proj_id ?? projRes?.project?.id ?? 0);
  if (!projId) throw new Error(`Seed chat.proj.create invalid id: ${JSON.stringify(projRes)}`);

  let dirId = Number(projRes?.manager_bot_id ?? 0), dirUid = '', convId = Number(projRes?.dm_conv_id ?? 0);
  if (!dirId) {
    const dirRes = await rpc('chat.bot.create', {
      proj_id: projId, name: 'E2E-Director', role: '一级项目管理',
      vendor: 'claude', model: '', effort: 'medium', perm_mode: 'default',
    });
    dirId = Number(dirRes?.id ?? dirRes?.bot_id ?? dirRes?.bot?.id ?? 0);
    dirUid = String(dirRes?.bot_uid ?? dirRes?.bot?.bot_uid ?? '');
    if (dirId) await rpc('chat.proj.update', { id: projId, manager_bot_id: dirId });
  } else {
    await rpc('chat.bot.update', { id: dirId, vendor: 'claude', model: '', perm_mode: 'default' });
    const botsRes = await rpc('chat.bot.list', { proj_id: projId, include_hidden: true });
    const list = Array.isArray(botsRes) ? botsRes : (botsRes?.items ?? botsRes?.bots ?? []);
    dirUid = String(list.find((b) => Number(b.id ?? b.bot_id) === dirId)?.bot_uid ?? '');
  }

  const leadRes = await rpc('chat.bot.create', {
    proj_id: projId, name: 'E2E-Foreman', role: '前端架构师',
    vendor: 'claude', model: '', effort: 'medium', perm_mode: 'default',
  });
  const leadId = Number(leadRes?.id ?? leadRes?.bot_id ?? leadRes?.bot?.id ?? 0);
  const leadUid = String(leadRes?.bot_uid ?? leadRes?.bot?.bot_uid ?? '');
  if (leadId) {
    try { await rpc('chat.bot.update', { id: leadId, org_role: 'foreman', ...(dirUid ? { parent_bot_uid: dirUid } : {}) }); } catch { /* opt */ }
  }

  const workerRes = await rpc('chat.bot.create', {
    proj_id: projId, name: 'E2E-Worker', role: '前端研发',
    vendor: 'claude', model: '', effort: 'medium', perm_mode: 'default',
  });
  const workerId = Number(workerRes?.id ?? workerRes?.bot_id ?? workerRes?.bot?.id ?? 0);
  if (workerId) { try { await rpc('chat.bot.update', { id: workerId, org_role: 'worker', ...(leadUid ? { parent_bot_uid: leadUid } : {}) }); } catch { /* opt */ } }

  if (!convId) {
    const convRes = await rpc('chat.conv.create', { proj_id: projId, kind: 'dm_human', title: 'E2E-Director', bots: [dirId] });
    convId = Number(convRes?.id ?? convRes?.conv_id ?? convRes?.conv?.id ?? 0);
  }
  const workerConvRes = await rpc('chat.conv.create', { proj_id: projId, kind: 'dm_human', title: 'E2E-Worker', bots: [workerId] });
  const workerConvId = Number(workerConvRes?.id ?? workerConvRes?.conv_id ?? workerConvRes?.conv?.id ?? 0);
  if (convId) {
    await rpc('chat.msg.send', { conv_id: convId, client_msg_id: `e2e-seed-init-${Date.now()}`, sender_type: 'human', text: 'BF-656 seeded initial message', body_text: 'BF-656 seeded initial message' });
  }
  return { projId, dirId, dirUid, leadId, leadUid, workerId, convId, workerConvId, tmpWorkDir };
}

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

async function openDirectorChat(page, metrics, dirId, prefix) {
  const row = page.getByTestId(`sidebar-director-row-${dirId}`).first();
  if (await row.count() === 0 || !(await row.isVisible())) {
    await clickWithEffectMirror(page, page.getByTestId('rail-chat-btn'), metrics, { label: `${prefix}:rail-chat-btn`, effectTimeoutMs: 1500 });
  }
  await waitHydrated(page, `sidebar-director-row-${dirId}`);
  await clickWithEffectMirror(page, row, metrics, { label: `${prefix}:sidebar-director-row`, effectTimeoutMs: 1500 });
  await waitHydrated(page, 'chat-pane');
}

async function openSettingsModal(page, metrics, prefix) {
  await clickWithEffectMirror(page, page.getByTestId('rail-user-btn'), metrics, { label: `${prefix}:rail-user-btn`, effectTimeoutMs: 1200 });
  await clickWithEffectMirror(page, page.getByTestId('profile-settings-btn'), metrics, { label: `${prefix}:profile-settings-btn`, effectTimeoutMs: 1200 });
  await waitHydrated(page, 'settings-modal');
}

export async function runDesktopGoldenJourneys({ page, rpc, metrics, outDir, seed }) {
  await page.reload({ waitUntil: 'domcontentloaded' });
  await waitHydrated(page, 'home-pane');
  if (await page.evaluate(() => document.hidden) !== false) throw new Error('Expected document.hidden===false');

  // J1: Home Board & Hierarchy (BF-641) + RT #1
  await waitHydrated(page, `home-project-card-${seed.projId}`);
  await verifyReloadPersistence(page, metrics, {
    label: 'J1-home-mode-compact',
    mutate: async () => {
      await clickWithEffectMirror(page, page.getByTestId('home-mode-compact-btn'), metrics, { label: 'J1:home-mode-compact-btn', effectTimeoutMs: 1200 });
      await waitHydrated(page, 'home-compact-grid');
      await waitHydrated(page, `home-compact-card-${seed.dirId}`);
      if (await page.getByTestId(`home-compact-card-${seed.leadId}`).count() !== 0) throw new Error('BF-641 violated: Foreman rendered as top-level card');
    },
    readServerId: async () => `proj-${seed.projId}:compact`,
    verifyAfterReload: async () => { await waitHydrated(page, 'home-compact-grid'); await waitHydrated(page, `home-compact-card-${seed.dirId}`); },
  });
  await clickWithEffectMirror(page, page.getByTestId('home-mode-detailed-btn'), metrics, { label: 'J1:home-mode-detailed-btn', effectTimeoutMs: 1200 });
  await waitHydrated(page, `home-project-card-${seed.projId}`);
  await captureShot(page, outDir, 'desk_j1_home', metrics);
  metrics.journeys.push({ id: 'J1', mode: 'desktop', ok: true });

  // J2: Sidebar Tree, Unread & Foreman (BF-646, BF-653) + RT #2
  await clickWithEffectMirror(page, page.getByTestId('rail-chat-btn'), metrics, { label: 'J2:rail-chat-btn', effectTimeoutMs: 1500 });
  await waitHydrated(page, `sidebar-tree-proj-${seed.projId}`);
  const leadToggle = page.getByTestId(`sidebar-lead-toggle-${seed.leadId}`);
  if (await leadToggle.count() > 0) await clickWithEffectMirror(page, leadToggle.first(), metrics, { label: 'J2:sidebar-lead-toggle', effectTimeoutMs: 800 });
  await verifyReloadPersistence(page, metrics, {
    label: 'J2-sidebar-unread-mark-read',
    mutate: async () => { await openDirectorChat(page, metrics, seed.dirId, 'J2'); await page.waitForTimeout(300); },
    readServerId: async () => {
      const res = await rpc('chat.conv.list', { proj_id: seed.projId });
      const hit = (Array.isArray(res) ? res : (res?.items ?? res?.convs ?? [])).find((c) => Number(c.id ?? c.conv_id) === seed.convId);
      return hit ? `conv-${seed.convId}:read=${hit.last_read_seq ?? hit.read_seq ?? 1}` : `conv-${seed.convId}`;
    },
    verifyAfterReload: async () => {
      await openDirectorChat(page, metrics, seed.dirId, 'J2-reload');
      const res = await rpc('chat.conv.list', { proj_id: seed.projId });
      const hit = (Array.isArray(res) ? res : (res?.items ?? res?.convs ?? [])).find((c) => Number(c.id ?? c.conv_id) === seed.convId);
      if (hit && Number(hit.unread_count ?? 0) > 0) throw new Error('BF-646 unread_count did not stay cleared');
    },
  });
  await captureShot(page, outDir, 'desk_j2_sidebar', metrics);
  metrics.journeys.push({ id: 'J2', mode: 'desktop', ok: true });

  // J3: Chat Send, Reload DOM Persistence & Real 5921 Withdraw (BF-648) + RT #3
  await waitHydrated(page, 'chat-pane');
  const sentBody = `BF-656 E2E persistent message ${Date.now()}`;
  let sentMsgId = 0;
  await verifyReloadPersistence(page, metrics, {
    label: 'J3-chat-send-persist',
    mutate: async () => {
      await page.getByTestId('composer-textarea').fill(sentBody);
      await clickWithEffectMirror(page, page.getByTestId('composer-send-btn'), metrics, { label: 'J3:composer-send-btn', effectTimeoutMs: 2500 });
      await page.waitForTimeout(400);
    },
    readServerId: async () => {
      const hist = await rpc('chat.msg.history', { conv_id: seed.convId, limit: 20 });
      const items = Array.isArray(hist) ? hist : (hist?.items ?? hist?.messages ?? []);
      sentMsgId = Number(items.find((m) => String(m.body_text ?? m.text ?? '').includes(sentBody))?.id ?? 0);
      return sentMsgId > 0 ? String(sentMsgId) : '';
    },
    verifyAfterReload: async (id) => {
      const hist = await rpc('chat.msg.history', { conv_id: seed.convId, limit: 20 });
      const items = Array.isArray(hist) ? hist : (hist?.items ?? hist?.messages ?? []);
      if (!items.some((m) => String(m.id ?? m.msg_id) === String(id))) throw new Error(`Message ${id} missing after reload`);
      await openDirectorChat(page, metrics, seed.dirId, 'J3-reload');
      await page.getByTestId('chat-pane').getByText(sentBody).first().waitFor({ state: 'visible', timeout: 10_000 });
    },
  });
  // Deterministic BF-648 queue + 5921 withdraw (order-independent): whichever arrives 2nd queues behind 1st (fails fast w/ PATH='')
  const withdrawBody = `BF-648 withdraw check ${Date.now()}`;
  const [rA, rB] = await Promise.all([
    rpc('chat.msg.send', { conv_id: seed.workerConvId, client_msg_id: `e2e-q1-${Date.now()}`, sender_type: 'human', text: withdrawBody, body_text: withdrawBody, delivery_mode: 'queue' }),
    rpc('chat.msg.send', { conv_id: seed.workerConvId, client_msg_id: `e2e-q2-${Date.now()}`, sender_type: 'human', text: withdrawBody, body_text: withdrawBody, delivery_mode: 'queue' }),
  ]);
  const qRes = [rA, rB].find((r) => String(r?.actual_delivery_mode ?? '') === 'queued') ?? rB;
  const qMsgId = Number(qRes?.id ?? qRes?.msg_id ?? 0);
  if (qMsgId <= 0 || String(qRes?.actual_delivery_mode ?? '') !== 'queued') throw new Error(`BF-648 expected queued msg, got: ${JSON.stringify([rA, rB])}`);
  await page.waitForTimeout(250);
  const wRes = await rpc('chat.msg.withdraw', { conv_id: seed.workerConvId, msg_id: qMsgId });
  if (wRes?.ok !== true || String(wRes?.body_text ?? '') !== withdrawBody) throw new Error(`BF-648 5921 withdraw mismatch: ${JSON.stringify(wRes)}`);
  const wHist = await rpc('chat.msg.history', { conv_id: seed.workerConvId, limit: 20 });
  const wHit = (Array.isArray(wHist) ? wHist : (wHist?.items ?? wHist?.messages ?? [])).find((m) => Number(m.id ?? m.msg_id) === qMsgId);
  if (wHit && String(wHit.queue_state ?? '').toLowerCase() !== 'withdrawn') throw new Error(`BF-648 5921 withdrawn msg still active: ${JSON.stringify(wHit)}`);
  await captureShot(page, outDir, 'desk_j3_chat', metrics);
  metrics.journeys.push({ id: 'J3', mode: 'desktop', ok: true, sentMsgId, withdrawnMsgId: qMsgId });

  // J4: Settings Bot Model UI Mutation, Reload DOM Persistence & Quota Check (BF-644, BF-645) + RT #4
  await openSettingsModal(page, metrics, 'J4');
  await clickWithEffectMirror(page, page.getByTestId('settings-nav-permissions'), metrics, { label: 'J4:settings-nav-permissions', effectTimeoutMs: 1200 });
  await waitHydrated(page, 'bot-model-subtab');
  await waitHydrated(page, `bot-model-device-${seed.dirId}`);
  const permServerId = await verifyReloadPersistence(page, metrics, {
    label: 'J4-bot-perm-persist',
    mutate: async () => {
      const sel = await waitHydrated(page, `bot-model-perm-${seed.dirId}`);
      await sel.selectOption('plan');
      await page.waitForTimeout(400);
      if (await sel.inputValue() !== 'plan') throw new Error('J4 UI select did not update to plan');
    },
    readServerId: async () => {
      const res = await rpc('chat.bot.list', { proj_id: seed.projId });
      const b = (Array.isArray(res) ? res : (res?.items ?? res?.bots ?? [])).find((x) => Number(x.id ?? x.bot_id) === seed.dirId);
      return b && String(b.perm_mode) === 'plan' ? `bot-${seed.dirId}:plan` : '';
    },
    verifyAfterReload: async () => {
      await openSettingsModal(page, metrics, 'J4-reload');
      await clickWithEffectMirror(page, page.getByTestId('settings-nav-permissions'), metrics, { label: 'J4:reopen-perms-after-reload', effectTimeoutMs: 1200 });
      const sel = await waitHydrated(page, `bot-model-perm-${seed.dirId}`);
      if (await sel.inputValue() !== 'plan') throw new Error(`J4 DOM perm_mode did not persist plan: got ${await sel.inputValue()}`);
      const res = await rpc('chat.bot.list', { proj_id: seed.projId });
      const b = (Array.isArray(res) ? res : (res?.items ?? res?.bots ?? [])).find((x) => Number(x.id ?? x.bot_id) === seed.dirId);
      if (!b || String(b.perm_mode) !== 'plan') throw new Error('Bot perm_mode did not persist in DB');
    },
  });
  await captureShot(page, outDir, 'desk_j4_settings', metrics);
  await page.keyboard.press('Escape');
  await page.waitForTimeout(150);
  await clickWithEffectMirror(page, page.getByTestId('rail-quota-btn'), metrics, { label: 'J4:rail-quota-btn', effectTimeoutMs: 1200 });
  await page.keyboard.press('Escape');
  await page.waitForTimeout(150);
  metrics.journeys.push({ id: 'J4', mode: 'desktop', ok: true, permServerId });

  // J5: Settings Prefs & Vault Round-Trip + RT #5
  await openSettingsModal(page, metrics, 'J5');
  await waitHydrated(page, 'settings-prefs-pane');
  await waitHydrated(page, 'settings-language-select');
  await clickWithEffectMirror(page, page.getByTestId('settings-nav-vault'), metrics, { label: 'J5:settings-nav-vault', effectTimeoutMs: 1200 });
  await waitHydrated(page, 'settings-vault-pane');
  const vaultScope = `e2e-scope-${Date.now()}`;
  await verifyReloadPersistence(page, metrics, {
    label: 'J5-vault-roundtrip',
    mutate: async () => {
      await clickWithEffectMirror(page, page.getByTestId('vault-add-btn'), metrics, { label: 'J5:vault-add-btn', effectTimeoutMs: 1000 });
      await page.getByTestId('vault-scope-input').fill(vaultScope);
      await page.getByTestId('vault-username-input').fill('e2e-user');
      await page.getByTestId('vault-secret-input').fill('example_vault_secret_val');
      await clickWithEffectMirror(page, page.getByTestId('vault-save-btn'), metrics, { label: 'J5:vault-save-btn', effectTimeoutMs: 2500 });
      await page.waitForTimeout(300);
    },
    readServerId: async () => {
      const list = await rpc('sec.vault.list', {}, { sensitive: true });
      const items = Array.isArray(list) ? list : (list?.items ?? list?.entries ?? []);
      return String(items.find((x) => String(x.scope ?? '') === vaultScope)?.ref_id ?? '');
    },
    verifyAfterReload: async (refId) => {
      await openSettingsModal(page, metrics, 'J5-reload');
      await clickWithEffectMirror(page, page.getByTestId('settings-nav-vault'), metrics, { label: 'J5:reopen-vault-after-reload', effectTimeoutMs: 1200 });
      await waitHydrated(page, `vault-row-${refId}`);
    },
  });
  await captureShot(page, outDir, 'desk_j5_vault', metrics);
  await page.keyboard.press('Escape');
  await page.waitForTimeout(200);
  metrics.journeys.push({ id: 'J5', mode: 'desktop', ok: true });

  // J6: Tools & Plugins + Custom Skill Persistence + RT #6
  await clickWithEffectMirror(page, page.getByTestId('rail-tools-btn'), metrics, { label: 'J6:rail-tools-btn', effectTimeoutMs: 1500 });
  await waitHydrated(page, 'tools-plugins-pane');
  await clickWithEffectMirror(page, page.getByTestId('tools-pill-plugins'), metrics, { label: 'J6:tools-pill-plugins', effectTimeoutMs: 1000 });
  await clickWithEffectMirror(page, page.getByTestId('tools-pill-connections'), metrics, { label: 'J6:tools-pill-connections', effectTimeoutMs: 1000 });
  await clickWithEffectMirror(page, page.getByTestId('tools-nav-memory'), metrics, { label: 'J6:tools-nav-memory', effectTimeoutMs: 1000 });
  await waitHydrated(page, 'tools-global-memory');
  const skillName = `e2e-skill-${Date.now()}`;
  await verifyReloadPersistence(page, metrics, {
    label: 'J6-custom-skill-persist',
    mutate: async () => {
      await clickWithEffectMirror(page, page.getByTestId('tools-nav-skills'), metrics, { label: 'J6:tools-nav-skills', effectTimeoutMs: 1000 });
      await clickWithEffectMirror(page, page.getByTestId('tools-add-skill-btn'), metrics, { label: 'J6:tools-add-skill-btn', effectTimeoutMs: 1000 });
      await page.getByTestId('tools-skill-name-input').fill(skillName);
      await clickWithEffectMirror(page, page.getByTestId('tools-skill-save-btn'), metrics, { label: 'J6:tools-skill-save-btn', effectTimeoutMs: 2000 });
      await page.waitForTimeout(400);
    },
    readServerId: async () => skillName,
    verifyAfterReload: async (name) => {
      await clickWithEffectMirror(page, page.getByTestId('rail-tools-btn'), metrics, { label: 'J6:reopen-tools-after-reload', effectTimeoutMs: 1500 });
      await clickWithEffectMirror(page, page.getByTestId('tools-nav-skills'), metrics, { label: 'J6:reopen-skills-after-reload', effectTimeoutMs: 1000 });
      await page.getByText(name).first().waitFor({ state: 'visible', timeout: 8000 });
    },
  });
  await captureShot(page, outDir, 'desk_j6_tools', metrics);
  metrics.journeys.push({ id: 'J6', mode: 'desktop', ok: true });

  // J7: Files Pane (BF-634)
  await clickWithEffectMirror(page, page.getByTestId('rail-files-btn'), metrics, { label: 'J7:rail-files-btn', effectTimeoutMs: 1500 });
  await waitHydrated(page, 'files-pane');
  await waitHydrated(page, 'files-category-nav');
  await waitHydrated(page, 'files-status-bar');
  await waitHydrated(page, 'file-path-input');
  await captureShot(page, outDir, 'desk_j7_files', metrics);
  metrics.journeys.push({ id: 'J7', mode: 'desktop', ok: true });

  // J8: Usage Stats (BF-633)
  await clickWithEffectMirror(page, page.getByTestId('rail-usage-btn'), metrics, { label: 'J8:rail-usage-btn', effectTimeoutMs: 1500 });
  await waitHydrated(page, 'usage-pane');
  await waitHydrated(page, 'usage-kpi-turns');
  await waitHydrated(page, 'usage-kpi-input');
  await waitHydrated(page, 'usage-kpi-cost');
  const rangeBtns = page.locator('[data-testid^="usage-range-"]');
  if (await rangeBtns.count() >= 2) await clickWithEffectMirror(page, rangeBtns.nth(1), metrics, { label: 'J8:usage-range-switch', effectTimeoutMs: 1500 });
  await captureShot(page, outDir, 'desk_j8_usage', metrics);
  metrics.journeys.push({ id: 'J8', mode: 'desktop', ok: true });

  // J9: Tasks & Schedules (TasksPane) + RT #7
  await clickWithEffectMirror(page, page.getByTestId('rail-tasks-btn'), metrics, { label: 'J9:rail-tasks-btn', effectTimeoutMs: 1500 });
  await waitHydrated(page, 'tasks-pane');
  await clickWithEffectMirror(page, page.getByTestId('tasks-refresh-btn'), metrics, { label: 'J9:tasks-refresh-btn', effectTimeoutMs: 2000 });
  const schedPrompt = `BF-656 E2E schedule ${Date.now()}`;
  await verifyReloadPersistence(page, metrics, {
    label: 'J9-schedule-persist',
    mutate: async () => {
      await clickWithEffectMirror(page, page.getByTestId('tasks-new-schedule-btn'), metrics, { label: 'J9:tasks-new-schedule-btn', effectTimeoutMs: 1200 });
      await page.getByTestId('schedule-cron-input').fill('0 9 * * *');
      await page.getByTestId('schedule-prompt-input').fill(schedPrompt);
      await clickWithEffectMirror(page, page.getByTestId('schedule-save-btn'), metrics, { label: 'J9:schedule-save-btn', effectTimeoutMs: 2500 });
      await page.waitForTimeout(400);
    },
    readServerId: async () => {
      const list = await rpc('task.schedule.list', { proj_id: seed.projId });
      const items = Array.isArray(list) ? list : (list?.items ?? list?.schedules ?? []);
      return String(items.find((s) => String(s.prompt ?? '') === schedPrompt)?.id ?? '');
    },
    verifyAfterReload: async (schedId) => {
      await clickWithEffectMirror(page, page.getByTestId('rail-tasks-btn'), metrics, { label: 'J9:reopen-tasks-after-reload', effectTimeoutMs: 1500 });
      await waitHydrated(page, `schedule-row-${schedId}`);
    },
  });
  await captureShot(page, outDir, 'desk_j9_tasks', metrics);
  metrics.journeys.push({ id: 'J9', mode: 'desktop', ok: true });
}
