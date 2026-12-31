<script lang="ts">
  import './terminal_tab.css';
  import { untrack } from 'svelte';
  import { callWorkbenchRpc } from '../../../bindings/actions/workbench_rpc_actions';
  import { isControlOnlyHost } from '../../../app/host_platform_adapter';
  import { pushRouter, TOPICS } from '../../../bindings/actions/workbench_rpc_actions';
  import { connStore } from '../../../bindings/conn.svelte';
  import { prefsStore } from '../../../bindings/prefs.svelte';
  import { terminalSessionsStore } from '../../../bindings/terminal_sessions.svelte';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import { UiIcon } from '../../common';
  import TerminalSessionSidebar from './TerminalSessionSidebar.svelte';
  import { formatTerminalOpenError } from './term_errors';
  import { mountTerminalView, type MountedTerminal } from './term_xterm';
  import {
    createTerminalWriteQueue,
    extractTerminalPushChunk,
    fetchTerminalHistoryToXterm,
    resolveTerminalHostLabel,
    resolveTerminalTargetDevice,
  } from './terminal_tab_helpers';

  interface Props {
    termId?: number;
    projId?: number | null;
    workdir?: string;
    targetDeviceId?: string;
  }

  let { termId, projId = null, workdir, targetDeviceId = '' }: Props = $props();

  const controlOnly = $derived(isControlOnlyHost());
  const resolvedTargetDeviceId = $derived(
    resolveTerminalTargetDevice(targetDeviceId, controlOnly, projId),
  );
  const missingControlOnlyTarget = $derived(controlOnly && !resolvedTargetDeviceId);
  const targetHostLabel = $derived(resolveTerminalHostLabel(resolvedTargetDeviceId, controlOnly));
  const resolvedCwd = $derived(
    workdir ?? (projId ? workspaceStore.getProject(projId)?.workspacePath : undefined),
  );

  const initCached = untrack(() => (!termId ? terminalSessionsStore.get(projId) : null));
  let nextSeq = untrack(() => (termId ? 2 : (initCached?.nextSeq ?? 1)));
  let sessions = $state<Array<{ id: number; label: string; exited?: boolean }>>(
    untrack(() => (termId ? [{ id: termId, label: 'shell 1' }] : (initCached?.sessions ?? []))),
  );
  let activeTermId = $state<number | null>(
    untrack(() => termId ?? initCached?.activeTermId ?? null),
  );
  let showSessionList = $state(false);
  let viewportEl: HTMLDivElement | undefined = $state();
  let rendererMode = $state<'webgl' | 'canvas-dom'>('canvas-dom');
  let opening = $state(false);
  let autoAttempted = $state(untrack(() => Boolean(termId || (initCached?.sessions.length ?? 0) > 0)));
  let lastBoundProjId = untrack(() => projId);
  let lastBoundDeviceId = untrack(() => (targetDeviceId ?? '').trim());
  let statusMsg = $state<string | null>(null);
  let mountedTerm: MountedTerminal | null = null;
  const writeQueue = createTerminalWriteQueue((tid, data) =>
    callWorkbenchRpc('tool.term.write', { term_id: tid, data }),
  );

  function syncCache(targetProjId: number | null | undefined = projId): void {
    terminalSessionsStore.save(targetProjId, { sessions, activeTermId, nextSeq });
  }

  $effect(() => {
    const curPid = projId;
    if (curPid === lastBoundProjId) return;
    untrack(() => {
      syncCache(lastBoundProjId);
      lastBoundProjId = curPid;
      const cached = terminalSessionsStore.get(curPid);
      if (cached && cached.sessions.length > 0) {
        sessions = cached.sessions;
        activeTermId = cached.activeTermId ?? cached.sessions[0]?.id ?? null;
        nextSeq = cached.nextSeq;
        autoAttempted = true;
      } else {
        sessions = [];
        activeTermId = null;
        nextSeq = 1;
        autoAttempted = false;
      }
      statusMsg = null;
    });
  });

  const activeSession = $derived(sessions.find((s) => s.id === activeTermId) ?? null);

  function fitAndNotifyResize(tid: number | null): void {
    const size = mountedTerm?.fit();
    if (size && tid) {
      void callWorkbenchRpc('tool.term.resize', { term_id: tid, cols: size.cols, rows: size.rows })
        .catch(() => undefined);
    }
  }

  $effect(() => {
    const nextDev = resolvedTargetDeviceId;
    if (nextDev === lastBoundDeviceId) return;
    lastBoundDeviceId = nextDev;
    if (nextDev && connStore.status === 'connected' && !untrack(() => opening)) {
      void handleOpenTerminal();
    }
  });

  async function handleOpenTerminal(): Promise<void> {
    if (opening) return;
    const devId = resolvedTargetDeviceId;
    if (controlOnly && !devId) {
      statusMsg = '当前无在线执行电脑，无法打开远端终端';
      return;
    }
    opening = true;
    statusMsg = null;
    try {
      const pid = typeof projId === 'number' && projId > 0 ? projId : 0;
      const res = await callWorkbenchRpc<{ term_id?: number }>('tool.term.open', {
        ...(pid > 0 ? { proj_id: pid } : {}),
        ...(resolvedCwd && !devId ? { cwd: resolvedCwd } : {}),
        ...(devId ? { device_id: devId } : {}),
        program: '@shell',
        pty: true,
        cols: 80,
        rows: 24,
      });
      const newId = typeof res?.term_id === 'number' && res.term_id > 0 ? res.term_id : null;
      if (!newId) {
        statusMsg = '后端未返回有效终端 ID';
      } else {
        if (!sessions.some((s) => s.id === newId)) {
          const label = devId ? `${targetHostLabel} #${nextSeq}` : `shell ${nextSeq}`;
          nextSeq += 1;
          sessions = [...sessions, { id: newId, label }];
        }
        activeTermId = newId;
        syncCache();
      }
    } catch (err) {
      statusMsg = formatTerminalOpenError(err, resolvedCwd);
    } finally {
      opening = false;
    }
  }

  async function handleCloseTerminal(id: number): Promise<void> {
    writeQueue.disposeTerm(id);
    await callWorkbenchRpc('tool.term.close', { term_id: id }).catch(() => undefined);
    sessions = sessions.filter((s) => s.id !== id);
    if (activeTermId === id) activeTermId = sessions[sessions.length - 1]?.id ?? null;
    if (sessions.length === 0) {
      showSessionList = false;
      terminalSessionsStore.clearProject(projId);
    } else {
      syncCache();
    }
  }

  function selectSession(id: number): void {
    activeTermId = id;
    syncCache();
    mountedTerm?.focus();
  }

  $effect(() => {
    const isConnected = connStore.status === 'connected';
    const hasAlive = sessions.some((s) => !s.exited);
    if (!isConnected || autoAttempted || opening || hasAlive || missingControlOnlyTarget) return;
    untrack(() => { autoAttempted = true; });
    void handleOpenTerminal();
  });

  $effect(() => {
    const el = viewportEl;
    const currentId = activeTermId;
    if (!el || !currentId) return;
    const mounted = mountTerminalView(el, {
      onRendererModeChange: (mode) => (rendererMode = mode),
    });
    mountedTerm = mounted;
    untrack(() => { rendererMode = mounted.rendererMode; });

    let disposed = false;
    const dataSub = mounted.xterm.onData((data) => {
      writeQueue.enqueue(currentId, data);
    });
    const handleTermPush = (payload: Record<string, unknown>): void => {
      const payloadTermId = Number(payload.term_id ?? 0);
      if (payloadTermId > 0 && payloadTermId !== currentId) return;
      const chunk = extractTerminalPushChunk(payload);
      if (chunk) mounted.xterm.write(chunk);
      if (payload.exited === true) {
        const code = typeof payload.exit_code === 'number' && Number.isFinite(payload.exit_code) ? payload.exit_code : undefined;
        sessions = sessions.map((s) => (s.id === currentId ? { ...s, exited: true } : s));
        terminalSessionsStore.markExited(projId, currentId);
        mounted.xterm.write(`\r\n[终端进程已退出${code !== undefined ? ` (code ${code})` : ''}]\r\n`);
        statusMsg = `终端 #${currentId} 进程已退出${code !== undefined ? `（退出码 ${code}）` : ''}`;
      }
    };
    const pushUnsub = pushRouter.onTopic(TOPICS.TOPIC_TERM_STREAM, handleTermPush);
    const toolStateUnsub = pushRouter.onTopic(TOPICS.TOPIC_TOOL_STATE, (payload) => {
      const k = String(payload.kind ?? '').toLowerCase();
      if (k === 'term.output' || k === 'term_output' || k === 'term_stream' || k === 'term.exit') {
        handleTermPush(payload);
      }
    });

    void fetchTerminalHistoryToXterm(currentId, mounted, () => disposed);
    fitAndNotifyResize(currentId);
    mounted.focus();

    const ro = typeof ResizeObserver === 'undefined' ? null : new ResizeObserver(() => fitAndNotifyResize(currentId));
    ro?.observe(el);

    return () => {
      disposed = true;
      writeQueue.disposeTerm(currentId);
      ro?.disconnect();
      dataSub.dispose();
      pushUnsub();
      toolStateUnsub();
      mounted.dispose();
      if (mountedTerm === mounted) mountedTerm = null;
    };
  });

  $effect(() => {
    void showSessionList;
    if (!mountedTerm) return;
    if (typeof requestAnimationFrame === 'function') {
      const id = requestAnimationFrame(() => fitAndNotifyResize(activeTermId));
      return () => cancelAnimationFrame(id);
    }
    const timer = setTimeout(() => fitAndNotifyResize(activeTermId), 0);
    return () => clearTimeout(timer);
  });

  $effect(() => {
    void prefsStore.resolvedTheme;
    mountedTerm?.syncTheme();
  });
</script>

<section class="bf-term" aria-label="内置终端" data-testid="terminal-tab">
  <header class="bf-t-bar bf-t-head">
    <button
      type="button"
      class="bf-t-title-btn"
      disabled={sessions.length === 0}
      title={activeTermId ? '点击切换终端列表' : '终端'}
      onclick={() => { if (sessions.length > 0) showSessionList = !showSessionList; }}
    >
      <UiIcon name="terminal" size={14} />
      <span class="bf-t-title-txt">{activeSession ? activeSession.label : '终端'}</span>
      {#if resolvedTargetDeviceId}
        <span class="bf-t-host-badge" data-testid="term-host-badge" title={targetHostLabel}>{targetHostLabel}</span>
      {/if}
    </button>
    <div class="bf-t-actions">
      <button type="button" class="bf-t-btn bf-t-icon-btn" disabled={opening || missingControlOnlyTarget} title="新建终端" onclick={() => void handleOpenTerminal()} data-testid="term-new-btn">
        <UiIcon name="plus" size={12} />
        <span>新建</span>
      </button>
      {#if activeTermId}
        <button type="button" class="bf-t-btn" onclick={() => mountedTerm?.sendInput('\x03')} data-testid="term-ctrlc-btn">Ctrl+C</button>
        <button type="button" class="bf-t-btn" onclick={() => mountedTerm?.clearScreen()}>清空</button>
        <button type="button" class="bf-t-btn bf-t-icon-btn" title="关闭当前终端" aria-label="关闭当前终端" onclick={() => void handleCloseTerminal(activeTermId!)} data-testid="term-close-btn">
          <UiIcon name="trash" size={12} />
        </button>
      {/if}
      {#if sessions.length > 0}
        <button
          type="button"
          class="bf-t-btn bf-t-icon-btn"
          class:is-active={showSessionList}
          aria-expanded={showSessionList}
          aria-label={showSessionList ? '收起终端列表' : '展开终端列表'}
          title={showSessionList ? '收起终端列表' : '展开终端列表'}
          data-testid="term-sessions-toggle"
          onclick={() => (showSessionList = !showSessionList)}
        >
          <UiIcon name="panel-right" size={12} />
          <span>{sessions.length}</span>
        </button>
      {/if}
    </div>
  </header>

  {#if statusMsg}<div class="bf-t-msg" role="status">{statusMsg}</div>{/if}

  <div class="bf-t-main">
    {#if activeTermId}
      <div bind:this={viewportEl} class="bf-t-view" role="region" aria-label="终端输出" data-testid="term-viewport" data-renderer={rendererMode}></div>
    {:else}
      <div class="bf-t-view bf-t-empty" data-testid={missingControlOnlyTarget ? 'term-control-only-empty' : 'term-empty'}>
        {missingControlOnlyTarget
          ? '当前无在线执行电脑，无法打开远端终端'
          : opening
            ? '正在启动工作区终端…'
            : '尚未打开终端会话，点击“+ 新建”启动工作区终端。'}
      </div>
    {/if}

    {#if showSessionList && sessions.length > 0}
      <TerminalSessionSidebar {sessions} {activeTermId} onSelect={selectSession} onClose={(id) => void handleCloseTerminal(id)} />
    {/if}
  </div>
</section>
