import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it } from 'vitest';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import {
  workspaceStore,
  type BotItem,
  type ProjectItem,
} from '../bindings/workspace.svelte';
import {
  mergeBotMetaPush,
  mergeProjectMetaPush,
  normalizeProject,
  parseStagesField,
} from '../bindings/workspace_normalizers';
import AppModals from '../app/AppModals.svelte';
import {
  resolveProjectStages,
  STANDARD_RD_STAGES,
  toProjectStages,
} from '../shells/wide/home/project_stages';
import BotModal from '../components/modals/BotModal.svelte';
import ProjectModal from '../components/modals/ProjectModal.svelte';
import ProjectStructureModal from '../components/modals/ProjectStructureModal.svelte';
import {
  copyProjectTeam,
  createProjectFromStructure,
  deepCopyProject,
  exportProjectStructure,
  parseProjectStructureJson,
} from '../components/modals/project_structure_helpers';
import StorageImportPane from '../components/settings/settings/StorageImportPane.svelte';
import {
  exportFullDbBackupPayload,
  normalizeImportReport,
} from '../components/settings/settings/storage_import_helpers';
import BotSidebarOverlays from '../shells/wide/sidebar/BotSidebarOverlays.svelte';
import { forkSingleBot } from '../shells/wide/sidebar/sidebar_actions';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function decodeParams(bodyBytes: Uint8Array): Record<string, unknown> {
  const parsed = JSON.parse(new TextDecoder().decode(bodyBytes)) as {
    params?: Record<string, unknown>;
  };
  return parsed.params ?? {};
}

function makeProject(overrides: Partial<ProjectItem> & { id: number }): ProjectItem {
  return {
    projUid: `proj-${overrides.id}`,
    name: `Project ${overrides.id}`,
    description: '',
    stage: '',
    workspacePath: `/tmp/proj-${overrides.id}`,
    archived: false,
    managerBotId: null,
    stages: [],
    homeModulesOrder: [],
    ...overrides,
  };
}

function makeBot(overrides: Partial<BotItem> & { id: number; projId: number }): BotItem {
  return {
    groupId: null,
    roleId: null,
    name: `Bot ${overrides.id}`,
    role: '助手',
    vendor: 'codex',
    model: 'gpt-5.4',
    reasoningTier: 'medium',
    permMode: 'default',
    serviceTier: '',
    isManager: false,
    sortOrder: 0,
    hidden: false,
    pinned: false,
    handoffSummary: '',
    execDeviceId: '',
    bindEpoch: 1,
    extraDirs: [],
    ...overrides,
  };
}

beforeEach(() => {
  workspaceStore.projects = [];
  workspaceStore.groups = [];
  workspaceStore.roles = [];
  workspaceStore.bots = [];
  routerStore.projId = 0;
  routerStore.homeScopeAll = true;
  routerStore.projectModalMode = null;
  routerStore.projectCopyModalProjId = null;
  routerStore.projectCopyModalMode = 'copy_team';
  routerStore.projectStructureModalProjId = null;
  routerStore.projectStructureModalMode = 'share';
  routerStore.botModalMode = null;
  routerStore.botModalTargetId = null;
  prefsStore.setLang('zh-CN');
});

afterEach(() => {
  cleanup();
  resetTestHarness();
});

describe('Mac P0/P1 Closeout Regressions', () => {
  it('P0 #1a: BotSidebarOverlays forwards import and deep_copy modes to routerStore and modals', async () => {
    const srcProj = makeProject({ id: 7, name: 'Alpha' });
    workspaceStore.projects = [srcProj];
    routerStore.projId = 7;

    let structClosed = 0;
    let copyClosed = 0;

    render(BotSidebarOverlays, {
      props: {
        ctxMenu: { open: false, x: 0, y: 0, items: [] },
        structModal: { open: true, mode: 'import', project: srcProj, bot: null, conv: null },
        copyModal: { open: true, mode: 'deep_copy', project: srcProj },
        onCloseCtx: () => {},
        onCloseStruct: () => {
          structClosed += 1;
        },
        onCloseCopy: () => {
          copyClosed += 1;
        },
        onSelectProject: () => {},
      },
    });

    await waitFor(() => {
      expect(structClosed).toBeGreaterThanOrEqual(1);
      expect(copyClosed).toBeGreaterThanOrEqual(1);
      expect(routerStore.projectStructureModalProjId).toBe(7);
      expect(routerStore.projectStructureModalMode).toBe('import');
      expect(routerStore.projectCopyModalProjId).toBe(7);
      expect(routerStore.projectCopyModalMode).toBe('deep_copy');
    });

    // Verify ProjectStructureModal opens directly on the import tab
    const structView = render(ProjectStructureModal);
    const importTab = screen.getByRole('tab', { name: '导入人员结构' });
    expect(importTab.getAttribute('aria-selected')).toBe('true');
    expect(screen.getByRole('button', { name: '导入并创建项目' })).toBeTruthy();
    structView.unmount();

    // Verify ProjectCopyModal opens directly on deep_copy tab and AppModals switches to new project on copy
    const calls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const params = decodeParams(req.bodyBytes);
      calls.push({ method: req.method, params });
      if (req.method === 'chat.proj.deep_copy') {
        return { ok: true, result: { id: 88, name: 'Alpha（分叉）', work_dir: '/tmp/proj-7' } };
      }
      if (req.method === 'chat.snapshot') {
        return { ok: true, result: {} };
      }
      return { ok: true, result: { ok: true } };
    });

    routerStore.projectStructureModalProjId = null;
    routerStore.openProjectCopyModal(7, 'deep_copy');

    render(AppModals, {
      props: {
        notifOpen: false,
        onCloseNotif: () => {},
        onJumpTodo: () => {},
        onAnswerTodo: () => {},
      },
    });

    const deepTab = screen.getByRole('tab', { name: '深度复制（分叉）' });
    expect(deepTab.getAttribute('aria-selected')).toBe('true');
    expect(screen.getByTestId('proj-copy-submit-btn').textContent?.trim()).toBe('确认深度复制');

    await fireEvent.click(screen.getByTestId('proj-copy-submit-btn'));

    await waitFor(() => {
      expect(calls.some((c) => c.method === 'chat.proj.deep_copy')).toBe(true);
      expect(routerStore.projId).toBe(88);
      expect(routerStore.homeScopeAll).toBe(false);
    });
  });

  it('P0 #1b: export/createProjectFromStructure deduplicates groups, reuses Manager bot, and preserves full bot config', async () => {
    const srcProj = makeProject({ id: 1, name: '源团队', managerBotId: 101 });
    workspaceStore.projects = [srcProj];
    workspaceStore.groups = [
      { id: 10, projId: 1, name: '研发组', sortOrder: 0, isDefault: false },
      { id: 11, projId: 1, name: '质量组', sortOrder: 1, isDefault: false },
    ];
    workspaceStore.roles = [
      { id: 201, projId: 1, name: 'Manager', rolePrompt: '总控协调与任务编排' },
      { id: 202, projId: 1, name: '架构师', rolePrompt: '系统架构与接口契约' },
    ];
    workspaceStore.bots = [
      makeBot({
        id: 101,
        projId: 1,
        groupId: 10,
        roleId: 201,
        name: 'Manager',
        role: '总监',
        vendor: 'claude',
        model: 'claude-sonnet-4-5',
        reasoningTier: 'high',
        permMode: 'acceptEdits',
        isManager: true,
        pinned: true,
      }),
      makeBot({
        id: 102,
        projId: 1,
        groupId: 11,
        roleId: 202,
        name: '架构师',
        role: '系统架构师',
        vendor: 'codex',
        model: 'gpt-5.4',
        reasoningTier: 'xhigh',
        permMode: 'workspace-write',
        serviceTier: 'fast',
        extraDirs: ['/tmp/shared-lib', '/tmp/specs'],
      }),
    ];

    const exported = exportProjectStructure(srcProj);
    expect(exported.managerBotName).toBe('Manager');
    expect(exported.bots[0]?.isManager).toBe(true);
    expect(exported.bots[1]).toMatchObject({
      name: '架构师',
      role: '系统架构师',
      reasoningTier: 'xhigh',
      permMode: 'workspace-write',
      serviceTier: 'fast',
      extraDirs: ['/tmp/shared-lib', '/tmp/specs'],
      rolePrompt: '系统架构与接口契约',
    });

    // Inject duplicate groups & simulate backend DM_EXISTS on already-existing group
    const parsed = parseProjectStructureJson(
      JSON.stringify({
        ...exported,
        groups: ['研发组', '研发组', '默认', '质量组', '  '],
      }),
    );

    const createdBots: Record<string, unknown>[] = [];
    const updatedBots: Record<string, unknown>[] = [];
    const extraDirCalls: Record<string, unknown>[] = [];
    let groupUpsertCount = 0;
    let roleSeq = 500;
    let botSeq = 600;

    mockRpcTransport(async (req) => {
      const params = decodeParams(req.bodyBytes);
      if (req.method === 'chat.proj.create') {
        // Backend auto-creates Manager Bot id=599 and default group '默认'
        workspaceStore.groups = [
          ...workspaceStore.groups,
          { id: 900, projId: 50, name: '默认', sortOrder: 0, isDefault: true },
        ];
        return { ok: true, result: { id: 50, name: params.name, manager_bot_id: 599 } };
      }
      if (req.method === 'chat.bot.list') {
        return {
          ok: true,
          result: {
            items: [
              {
                id: 599,
                proj_id: 50,
                name: 'Manager',
                role: '管理',
                vendor: 'claude',
                model: '',
                perm_mode: 'default',
                is_manager: true,
              },
            ],
          },
        };
      }
      if (req.method === 'chat.group.upsert') {
        groupUpsertCount += 1;
        if (params.name === '研发组') {
          // Simulate backend already having 研发组 (DM_EXISTS)
          workspaceStore.groups = [
            ...workspaceStore.groups,
            { id: 901, projId: 50, name: '研发组', sortOrder: 1, isDefault: false },
          ];
          return { ok: false, error: { code: -17, name: 'DM_EXISTS', message: 'DM_EXISTS' } };
        }
        return { ok: true, result: { id: 902, proj_id: 50, name: params.name } };
      }
      if (req.method === 'chat.role.upsert') {
        roleSeq += 1;
        return { ok: true, result: { id: roleSeq, proj_id: 50, name: params.name, role_prompt: params.role_prompt } };
      }
      if (req.method === 'chat.bot.update') {
        updatedBots.push(params);
        return { ok: true, result: { ok: true } };
      }
      if (req.method === 'chat.bot.create') {
        botSeq += 1;
        createdBots.push(params);
        return { ok: true, result: { id: botSeq, ...params } };
      }
      if (req.method === 'chat.bot.extra_dirs.set') {
        extraDirCalls.push(params);
        return { ok: true, result: { ok: true } };
      }
      if (req.method === 'chat.role.list') {
        return { ok: true, result: { roles: [] } };
      }
      if (req.method === 'chat.snapshot') {
        return { ok: true, result: {} };
      }
      return { ok: true, result: { ok: true } };
    });

    const newProjId = await createProjectFromStructure(parsed, '导入后团队');
    expect(newProjId).toBe(50);

    // '默认' already existed in store so skipped; only 研发组 + 质量组 upserted (deduped)
    expect(groupUpsertCount).toBe(2);

    // Manager bot reused via updateBot instead of creating a duplicate Manager
    expect(updatedBots).toHaveLength(1);
    expect(updatedBots[0]).toMatchObject({
      id: 599,
      name: 'Manager',
      role: '总监',
      group_id: 901,
      effort: 'high',
      perm_mode: 'acceptEdits',
    });

    // Only the non-manager bot was created, with full role/tier/perm/serviceTier/extraDirs
    expect(createdBots).toHaveLength(1);
    expect(createdBots[0]).toMatchObject({
      proj_id: 50,
      name: '架构师',
      role: '系统架构师',
      group_id: 902,
      vendor: 'codex',
      model: 'gpt-5.4',
      effort: 'xhigh',
      perm_mode: 'workspace-write',
      service_tier: 'fast',
    });
    expect(extraDirCalls).toContainEqual({
      bot_id: botSeq,
      dirs: ['/tmp/shared-lib', '/tmp/specs'],
    });
  });

  it('P1 #2: ProjectModal edits name/desc/stage without touching stages_json and preserves all 4 stages + next_step', async () => {
    const fourStages = toProjectStages(
      STANDARD_RD_STAGES.map((s, idx) => ({ id: `rd-${idx}`, ...s })),
    );
    expect(fourStages).toHaveLength(4);
    expect(fourStages[0]).toMatchObject({
      name: '需求评审',
      done: 1,
      total: 1,
      next_step: '确认接口与验收标准',
      nextStep: '确认接口与验收标准',
    });

    // Verify snake_case next_step round-trips through parseStagesField and resolveProjectStages
    const fromBackend = normalizeProject({
      id: 21,
      proj_uid: 'proj-21',
      name: '多阶段项目',
      desc: '旧描述',
      stage: '核心开发期',
      work_dir: '/repo/p21',
      stages_json: JSON.stringify([
        { name: '需求评审', done: 1, total: 1, next_step: '确认接口与验收标准' },
        { name: '架构设计', done: 1, total: 2, next_step: '完成模块拆分与数据结构' },
        { name: '核心开发', done: 0, total: 3, next_step: '实现主链路并补充单元测试' },
        { name: '测试验收', done: 0, total: 2, next_step: '完成回归验证与发布准备' },
      ]),
    });
    expect(fromBackend.stage).toBe('核心开发期');
    expect(fromBackend.stages).toHaveLength(4);
    expect(fromBackend.stages[0]?.title).toBe('需求评审');
    expect(resolveProjectStages(fromBackend)[2]?.nextStep).toBe('实现主链路并补充单元测试');

    // Verify parseStagesField normalizes legacy {title, status} too
    const legacy = parseStagesField([{ id: 'm1', title: 'M1', status: 'doing', next: '联调' }]);
    expect(legacy[0]).toMatchObject({ title: 'M1', name: 'M1', status: 'doing', next_step: '联调' });

    // Verify mergeProjectMetaPush preserves stage updates
    const pushed = mergeProjectMetaPush(fromBackend, { stage: '封版验收' }, 21);
    expect(pushed.stage).toBe('封版验收');

    workspaceStore.projects = [fromBackend];
    routerStore.projId = 21;
    routerStore.projectModalMode = 'edit';

    let capturedUpdate: Record<string, unknown> | null = null;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.proj.update') {
        capturedUpdate = decodeParams(req.bodyBytes);
      }
      return { ok: true, result: { ok: true } };
    });

    render(ProjectModal);

    await fireEvent.input(screen.getByTestId('proj-name-input'), {
      target: { value: '多阶段项目（修订）' },
    });
    await fireEvent.input(screen.getByTestId('proj-desc-input'), {
      target: { value: '完整保留四阶段的新描述' },
    });
    await fireEvent.input(screen.getByTestId('proj-stage-input'), {
      target: { value: '集成收尾' },
    });
    await fireEvent.click(screen.getByTestId('proj-submit-btn'));

    await waitFor(() => {
      expect(capturedUpdate).not.toBeNull();
      expect(capturedUpdate).toMatchObject({
        id: 21,
        name: '多阶段项目（修订）',
        desc: '完整保留四阶段的新描述',
        stage: '集成收尾',
      });
      expect('stages_json' in capturedUpdate!).toBe(false);
      expect(routerStore.projectModalMode).toBeNull();
    });

    const afterProj = workspaceStore.getProject(21);
    expect(afterProj?.stages).toHaveLength(4);
    expect(afterProj?.stage).toBe('集成收尾');
    expect(afterProj?.description).toBe('完整保留四阶段的新描述');

    // Also verify create mode forwards stage to chat.proj.create
    cleanup();
    let capturedCreate: Record<string, unknown> | null = null;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.proj.create') {
        capturedCreate = decodeParams(req.bodyBytes);
        return { ok: true, result: { id: 22, name: capturedCreate.name, stage: capturedCreate.stage } };
      }
      return { ok: true, result: { ok: true } };
    });

    routerStore.projectModalMode = 'create';
    render(ProjectModal);
    await fireEvent.input(screen.getByTestId('proj-name-input'), { target: { value: '新项目' } });
    await fireEvent.input(screen.getByTestId('proj-stage-input'), { target: { value: '启动阶段' } });
    await fireEvent.click(screen.getByTestId('proj-submit-btn'));

    await waitFor(() => {
      expect(capturedCreate).toMatchObject({ name: '新项目', stage: '启动阶段' });
    });
  });

  it('P1 #4a: BotModal updates role and clears rolePrompt with explicit empty string while resisting late loadRoles overwrite', async () => {
    const proj = makeProject({ id: 3, name: 'Bot编辑测试' });
    const bot = makeBot({
      id: 301,
      projId: 3,
      roleId: 401,
      name: '后端工程师',
      role: '旧岗位',
      vendor: 'codex',
      model: 'gpt-5.4',
    });
    workspaceStore.projects = [proj];
    workspaceStore.bots = [bot];
    workspaceStore.roles = [{ id: 401, projId: 3, name: '后端工程师', rolePrompt: '初始提示词' }];
    routerStore.projId = 3;
    routerStore.botModalMode = 'edit';
    routerStore.botModalTargetId = 301;

    let resolveLateRoles!: (val: unknown) => void;
    const lateRolesPromise = new Promise((r) => {
      resolveLateRoles = r;
    });

    let roleUpsertParams: Record<string, unknown> | null = null;
    let botUpdateParams: Record<string, unknown> | null = null;
    mockRpcTransport(async (req) => {
      const params = decodeParams(req.bodyBytes);
      if (req.method === 'chat.role.list') {
        return (await lateRolesPromise) as { ok: true; result: unknown };
      }
      if (req.method === 'chat.role.upsert') {
        roleUpsertParams = params;
        return { ok: true, result: { id: 401, proj_id: 3, name: params.name, role_prompt: params.role_prompt } };
      }
      if (req.method === 'chat.bot.update') {
        botUpdateParams = params;
        return { ok: true, result: { ok: true } };
      }
      return { ok: true, result: { ok: true } };
    });

    render(BotModal);

    // User clears prompt & changes role before late loadRoles finishes
    const promptInput = screen.getByTestId('bot-prompt-input') as HTMLTextAreaElement;
    expect(promptInput.value).toBe('初始提示词');
    await fireEvent.input(promptInput, { target: { value: '' } });

    // Now late loadRoles resolves with old rolePrompt — must NOT overwrite user's cleared input
    resolveLateRoles({
      ok: true,
      result: { roles: [{ id: 401, proj_id: 3, name: '后端工程师', role_prompt: '晚到的旧提示词' }] },
    });
    await Promise.resolve();
    await Promise.resolve();
    expect((screen.getByTestId('bot-prompt-input') as HTMLTextAreaElement).value).toBe('');

    const roleInput = screen.getByTestId('bot-role-input') as HTMLInputElement;
    await fireEvent.input(roleInput, { target: { value: '资深内核研发' } });
    await fireEvent.click(screen.getByTestId('bot-submit-btn'));

    await waitFor(() => {
      expect(roleUpsertParams).toMatchObject({
        id: 401,
        proj_id: 3,
        role_prompt: '',
      });
      expect(botUpdateParams).toMatchObject({
        id: 301,
        role: '资深内核研发',
      });
    });

    // Verify bot_updated push merges role including empty string clearing
    const merged = mergeBotMetaPush(bot, { role: '' });
    expect(merged.role).toBe('');
  });

  it('P1 #4b: forkSingleBot sends fork_from_bot_id, preserves serviceTier/role/extraDirs, and reloads roles', async () => {
    const srcBot = makeBot({
      id: 77,
      projId: 9,
      roleId: 88,
      groupId: 12,
      name: '核心审查员',
      role: '代码审计',
      vendor: 'codex',
      model: 'gpt-5.4',
      reasoningTier: 'high',
      permMode: 'workspace-write',
      serviceTier: 'fast',
      extraDirs: ['/tmp/audit-a'],
    });

    let createParams: Record<string, unknown> = {};
    let roleListProjId: number | null = null;
    mockRpcTransport(async (req) => {
      const params = decodeParams(req.bodyBytes);
      if (req.method === 'chat.bot.create') {
        createParams = params;
        return { ok: true, result: { id: 78, ...params } };
      }
      if (req.method === 'chat.bot.extra_dirs.set') {
        return { ok: true, result: { ok: true } };
      }
      if (req.method === 'chat.role.list') {
        roleListProjId = Number(params.proj_id ?? 0);
        return { ok: true, result: { roles: [{ id: 89, proj_id: 9, name: '核心审查员（分叉）', role_prompt: 'cloned' }] } };
      }
      return { ok: true, result: { ok: true } };
    });

    const forked = await forkSingleBot(srcBot);
    expect(forked.id).toBe(78);
    expect(createParams).toMatchObject({
      proj_id: 9,
      name: '核心审查员（分叉）',
      role: '代码审计',
      group_id: 12,
      vendor: 'codex',
      model: 'gpt-5.4',
      effort: 'high',
      perm_mode: 'workspace-write',
      service_tier: 'fast',
      fork_from_bot_id: 77,
    });
    expect(createParams.role_id).toBeUndefined();
    expect(roleListProjId).toBe(9);
  });

  it('P1 #3: storage import/export helpers and StorageImportPane display tasks, schedules, and attachments counts cleanly', async () => {
    const report = normalizeImportReport({
      imported: {
        projects: 2,
        bots: 4,
        convs: 3,
        msgs: 12,
        tasks: 5,
        task_batches: 1,
        task_decisions: 2,
        schedules: 3,
        attachments: 6,
      },
      skipped_duplicates: 1,
    });
    expect(report.imported).toMatchObject({
      projects: 2,
      bots: 4,
      convs: 3,
      msgs: 12,
      tasks: 5,
      task_batches: 1,
      task_decisions: 2,
      schedules: 3,
      attachments: 6,
    });

    const v3Export = exportFullDbBackupPayload(
      {
        ok: true,
        payload_json: JSON.stringify({
          version: 3,
          projects: [{ id: 1 }],
          extra: {
            bots: [{ id: 1 }],
            convs: [{ id: 1 }],
            msgs: [{ id: 1 }],
            tasks: [{ task_uid: 't1' }, { task_uid: 't2' }],
            schedules: [{ sched_uid: 's1' }],
            attachments: [{ file_path: '/a.png' }, { file_path: '/b.png' }, { file_path: '/c.png' }],
          },
        }),
      },
      () => {},
    );
    expect(v3Export).toContain('任务 2');
    expect(v3Export).toContain('日程 1');
    expect(v3Export).toContain('附件 3');

    // Verify StorageImportPane renders the extra counts via real restore flow
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.import') {
        return {
          ok: true,
          result: {
            imported: { projects: 1, bots: 2, convs: 1, msgs: 3, tasks: 4, schedules: 2, attachments: 5 },
            skipped_duplicates: 0,
          },
        };
      }
      return { ok: true, result: {} };
    });

    render(StorageImportPane);
    const fileInput = screen.getByTestId('import-file-input') as HTMLInputElement;
    const sampleFile = new File([JSON.stringify({ version: 3, projects: [] })], 'backup-v3.json', {
      type: 'application/json',
    });
    await fireEvent.change(fileInput, { target: { files: [sampleFile] } });

    await waitFor(() => {
      const extra = screen.getByTestId('import-report-extra');
      expect(extra.textContent).toContain('任务 4');
      expect(extra.textContent).toContain('日程 2');
      expect(extra.textContent).toContain('附件 5');
    });
  });

  it('L3 FAIL-1: copy/deepCopy/import use full snapshot and scoped applySnapshot(snap, projId) preserves all existing projects', async () => {
    const p1 = makeProject({ id: 1, name: '已有项目 A' });
    const p2 = makeProject({ id: 2, name: '已有项目 B' });
    workspaceStore.projects = [p1, p2];
    workspaceStore.bots = [
      makeBot({ id: 10, projId: 1, name: 'A-Bot' }),
      makeBot({ id: 20, projId: 2, name: 'B-Bot' }),
    ];

    // 1. Direct scoped applySnapshot(snap, projId) must merge-upsert without wiping existing projects/bots
    workspaceStore.applySnapshot(
      {
        projects: [{ id: 3, proj_uid: 'proj-3', name: '单项目快照 C', work_dir: '/tmp/p3' }],
        bots: [{ id: 30, proj_id: 3, name: 'C-Bot', vendor: 'codex', model: 'gpt-5.4' }],
      },
      3,
    );
    expect(workspaceStore.projects.map((p) => p.id)).toEqual([1, 2, 3]);
    expect(workspaceStore.bots.map((b) => b.id)).toEqual([10, 20, 30]);

    // 2. copyProjectTeam, deepCopyProject, createProjectFromStructure all call no-arg chat.snapshot (no proj_id)
    const snapshotCalls: Record<string, unknown>[] = [];
    mockRpcTransport(async (req) => {
      const params = decodeParams(req.bodyBytes);
      if (req.method === 'chat.proj.copy_team') {
        return { ok: true, result: { id: 4, name: params.name, work_dir: '/tmp/p4' } };
      }
      if (req.method === 'chat.proj.deep_copy') {
        return { ok: true, result: { id: 5, name: params.name, work_dir: '/tmp/p5' } };
      }
      if (req.method === 'chat.proj.create') {
        return { ok: true, result: { id: 6, name: params.name, manager_bot_id: 60 } };
      }
      if (req.method === 'chat.bot.list') {
        return { ok: true, result: { items: [{ id: 60, proj_id: 6, name: 'Manager', is_manager: true }] } };
      }
      if (req.method === 'chat.bot.update' || req.method === 'chat.bot.create' || req.method === 'chat.role.list') {
        return { ok: true, result: { ok: true, id: 61, roles: [] } };
      }
      if (req.method === 'chat.snapshot') {
        snapshotCalls.push(params);
        // Simulate real C core: if proj_id is passed, return ONLY that project; if omitted, return all projects
        if (params.proj_id) {
          return { ok: true, result: { projects: [{ id: params.proj_id, name: `Only-${params.proj_id}` }] } };
        }
        return {
          ok: true,
          result: {
            projects: workspaceStore.projects.map((p) => ({ id: p.id, proj_uid: p.projUid, name: p.name })),
          },
        };
      }
      return { ok: true, result: { ok: true } };
    });

    await copyProjectTeam({ srcProjId: 1, name: '副本 D', copyMemory: false });
    expect(workspaceStore.projects.map((p) => p.id)).toEqual([1, 2, 3, 4]);

    await deepCopyProject({ srcProjId: 1, name: '分叉 E' });
    expect(workspaceStore.projects.map((p) => p.id)).toEqual([1, 2, 3, 4, 5]);

    await createProjectFromStructure({
      version: 1,
      projectName: '导入 F',
      groups: [],
      bots: [{ name: 'Manager', groupName: '默认', vendor: 'claude', model: '', isManager: true }],
    });
    expect(workspaceStore.projects.map((p) => p.id)).toEqual([1, 2, 3, 4, 5, 6]);
    expect(snapshotCalls.length).toBeGreaterThanOrEqual(3);
    for (const sc of snapshotCalls) {
      expect(sc.proj_id).toBeUndefined();
    }
  });

  it('L3 FAIL-2: concurrent TOPIC_PROJ push + copyProjectTeam/deepCopyProject never produces duplicate project IDs', async () => {
    workspaceStore.init();
    pushRouter.resetSeqs();
    workspaceStore.projects = [makeProject({ id: 1, name: '原项目' })];

    mockRpcTransport(async (req) => {
      const params = decodeParams(req.bodyBytes);
      if (req.method === 'chat.proj.copy_team') {
        // Simulate TOPIC_PROJ push arriving BEFORE RPC response settles
        await pushRouter.handleMessage({
          topic: TOPICS.TOPIC_PROJ,
          payload: { id: 101, proj_uid: 'proj-101', name: '并发复制项目', work_dir: '/tmp/p101' },
        });
        return { ok: true, result: { id: 101, proj_uid: 'proj-101', name: params.name, work_dir: '/tmp/p101' } };
      }
      if (req.method === 'chat.proj.deep_copy') {
        await pushRouter.handleMessage({
          topic: TOPICS.TOPIC_PROJ,
          payload: { id: 102, proj_uid: 'proj-102', name: '并发分叉项目', work_dir: '/tmp/p102' },
        });
        return { ok: true, result: { id: 102, proj_uid: 'proj-102', name: params.name, work_dir: '/tmp/p102' } };
      }
      return { ok: true, result: { ok: true } };
    });

    await workspaceStore.copyProjectTeam({ srcProjId: 1, name: '并发复制项目', workDir: '/tmp/p101' });
    await workspaceStore.deepCopyProject({ srcProjId: 1, name: '并发分叉项目', workDir: '/tmp/p102' });

    // Also simulate a late duplicate push arriving AFTER RPC response
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_PROJ,
      payload: { id: 102, proj_uid: 'proj-102', name: '并发分叉项目-刷新' },
    });

    const ids = workspaceStore.projects.map((p) => p.id);
    expect(ids).toEqual([1, 101, 102]);
    expect(new Set(ids).size).toBe(ids.length);
  });

  it('L3 FAIL-3: forked bot adopts backend role_id immediately, pre-fills cloned rolePrompt in BotModal, and updates same role_id without creating orphan role', async () => {
    const proj = makeProject({ id: 9, name: '分叉记忆项目' });
    const srcBot = makeBot({
      id: 70,
      projId: 9,
      roleId: 700,
      name: '架构师',
      role: '系统架构',
      vendor: 'codex',
      model: 'gpt-5.4',
      serviceTier: 'fast',
    });
    workspaceStore.projects = [proj];
    workspaceStore.bots = [srcBot];
    workspaceStore.roles = [{ id: 700, projId: 9, name: '架构师', rolePrompt: '原版角色提示词' }];
    routerStore.projId = 9;

    const roleUpsertCalls: Record<string, unknown>[] = [];
    mockRpcTransport(async (req) => {
      const params = decodeParams(req.bodyBytes);
      if (req.method === 'chat.bot.create') {
        // C backend clones role 700 -> new role_id 701 in same transaction and returns role_id
        return {
          ok: true,
          result: {
            id: 71,
            proj_id: 9,
            role_id: 701,
            name: params.name,
            role: params.role,
            vendor: params.vendor,
            model: params.model,
            perm_mode: params.perm_mode,
          },
        };
      }
      if (req.method === 'chat.role.list') {
        return {
          ok: true,
          result: {
            roles: [
              { id: 700, proj_id: 9, name: '架构师', role_prompt: '原版角色提示词' },
              { id: 701, proj_id: 9, name: '架构师（分叉）', role_prompt: '原版角色提示词' },
            ],
          },
        };
      }
      if (req.method === 'chat.role.upsert') {
        roleUpsertCalls.push(params);
        return { ok: true, result: { id: params.id ?? 999, proj_id: 9, name: params.name, role_prompt: params.role_prompt } };
      }
      if (req.method === 'chat.bot.update') {
        return { ok: true, result: { ok: true } };
      }
      return { ok: true, result: { ok: true } };
    });

    const forked = await forkSingleBot(srcBot);
    expect(forked.id).toBe(71);
    expect(forked.roleId).toBe(701);
    expect(workspaceStore.getBot(71)?.roleId).toBe(701);
    expect(workspaceStore.getRole(701)?.rolePrompt).toBe('原版角色提示词');

    // Immediately open BotModal for forked bot WITHOUT restart
    routerStore.botModalMode = 'edit';
    routerStore.botModalTargetId = 71;
    render(BotModal);

    const promptInput = screen.getByTestId('bot-prompt-input') as HTMLTextAreaElement;
    expect(promptInput.value).toBe('原版角色提示词');

    await fireEvent.input(promptInput, { target: { value: '分叉独立修订后的提示词' } });
    await fireEvent.click(screen.getByTestId('bot-submit-btn'));

    await waitFor(() => {
      expect(roleUpsertCalls).toHaveLength(1);
      expect(roleUpsertCalls[0]).toMatchObject({
        id: 701,
        proj_id: 9,
        role_prompt: '分叉独立修订后的提示词',
      });
    });
  });

  it('L3 Observation A: StorageImportPane clears "正在自动去重导入…" after backup restore finishes', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.import') {
        return {
          ok: true,
          result: {
            imported: { projects: 1, bots: 2, convs: 1, msgs: 3, tasks: 2, schedules: 1, attachments: 1 },
            skipped_duplicates: 0,
          },
        };
      }
      return { ok: true, result: {} };
    });

    const view = render(StorageImportPane);
    const fileInput = screen.getByTestId('import-file-input') as HTMLInputElement;
    const backupFile = new File([JSON.stringify({ version: 3, projects: [] })], 'done-test.json', {
      type: 'application/json',
    });
    await fireEvent.change(fileInput, { target: { files: [backupFile] } });

    await waitFor(() => {
      const report = screen.getByTestId('import-report');
      expect(report.textContent).toContain('导入完成');
      expect(view.container.textContent).not.toContain('正在自动去重导入…');
    });
  });
});
