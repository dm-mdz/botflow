<script lang="ts">
  import type { StreamTimelineBlock } from '../../bindings/stream_blocks';
  import { SafeMarkdown } from '../common';
  import TurnProcessPanel from './TurnProcessPanel.svelte';
  import {
    normalizeRawToolSteps,
    type ProcessMsgStatus,
    type TurnTimelineEntry,
  } from './turn_process_model';

  interface Props {
    blocks: readonly StreamTimelineBlock[];
    msgKey?: string;
    status: ProcessMsgStatus;
    phase?: string;
    phaseLabel?: string;
    startedAt?: number;
    updatedAt?: number;
    elapsedMs?: number;
    streaming?: boolean;
    projId?: number;
    convId?: number;
    botId?: number;
    deviceId?: string;
    workspacePath?: string;
    onOpenExternal?: (url: string) => void;
    onOpenPreviewUrl?: (url: string, title?: string) => void;
  }

  let {
    blocks,
    msgKey,
    status,
    phase = '',
    phaseLabel = '',
    startedAt,
    updatedAt,
    elapsedMs,
    streaming = false,
    projId,
    convId,
    botId,
    deviceId,
    workspacePath,
    onOpenExternal,
    onOpenPreviewUrl,
  }: Props = $props();

  type RenderSegment =
    | {
        kind: 'process';
        id: string;
        timeline: TurnTimelineEntry[];
        hasRunning: boolean;
        thoughtMs: number;
      }
    | {
        kind: 'text';
        id: string;
        text: string;
      };

  const segments = $derived.by<RenderSegment[]>(() => {
    const out: RenderSegment[] = [];
    let pending: TurnTimelineEntry[] = [];
    let pendingRunning = false;
    let pendingMs = 0;
    let segIdx = 0;

    const flushProcess = (): void => {
      if (pending.length === 0) return;
      out.push({
        kind: 'process',
        id: `proc-${segIdx++}`,
        timeline: pending,
        hasRunning: pendingRunning,
        thoughtMs: pendingMs,
      });
      pending = [];
      pendingRunning = false;
      pendingMs = 0;
    };

    for (const b of blocks) {
      if (b.kind === 'thinking') {
        const clean = (b.text ?? '').trim();
        if (!clean) continue;
        pending.push({ kind: 'thought', text: clean });
        if (b.ms && b.ms > 0) pendingMs += b.ms;
      } else if (b.kind === 'tool') {
        const rawStatus = !streaming && b.status === 'running' ? 'done' : (b.status ?? 'done');
        const [step] = normalizeRawToolSteps([
          {
            id: b.tool_id || `tool_${b.seq}`,
            name: b.name,
            status: rawStatus === 'error' ? 'error' : rawStatus,
            summary: b.summary,
          },
        ]);
        if (step) {
          const effStatus = !streaming && step.status === 'running' ? 'completed' : step.status;
          if (effStatus === 'running') pendingRunning = true;
          pending.push({ kind: 'tool', id: step.id, title: step.title, status: effStatus });
        }
      } else if (b.kind === 'text') {
        const txt = b.text ?? '';
        if (txt.length === 0) continue;
        flushProcess();
        const prev = out[out.length - 1];
        if (prev && prev.kind === 'text') {
          prev.text += txt;
        } else {
          out.push({ kind: 'text', id: `txt-${b.seq}-${segIdx++}`, text: txt });
        }
      }
    }
    flushProcess();
    return out;
  });

  const lastTextIdx = $derived.by(() => {
    for (let i = segments.length - 1; i >= 0; i -= 1) {
      if (segments[i]?.kind === 'text') return i;
    }
    return -1;
  });

  const singleProcessOnly = $derived(
    segments.filter((s) => s.kind === 'process').length === 1,
  );
</script>

<div class="bf-tl-blocks" data-testid="msg-timeline-blocks">
  {#if streaming && segments.length === 0}
    <TurnProcessPanel
      msgKey={msgKey ? `${msgKey}:pre` : undefined}
      status="streaming"
      {phase}
      {phaseLabel}
      hasContent={false}
      keepExpandedWhileStreaming={false}
      {startedAt}
      {updatedAt}
      {elapsedMs}
      {projId}
      {convId}
      {botId}
      {workspacePath}
    />
  {/if}
  {#each segments as seg, idx (seg.id)}
    {#if seg.kind === 'process'}
      {@const isTailProc = idx === segments.length - 1}
      {@const segStatus: ProcessMsgStatus =
        streaming && (seg.hasRunning || isTailProc)
          ? 'streaming'
          : isTailProc && status !== 'streaming'
            ? status
            : 'done'}
      {@const segElapsed =
        singleProcessOnly && elapsedMs && elapsedMs > 0
          ? elapsedMs
          : seg.thoughtMs > 0
            ? seg.thoughtMs
            : undefined}
      <TurnProcessPanel
        msgKey={msgKey ? `${msgKey}:${seg.id}` : undefined}
        status={segStatus}
        timeline={seg.timeline}
        phase={isTailProc ? phase : ''}
        phaseLabel={isTailProc ? phaseLabel : ''}
        hasContent={lastTextIdx > idx}
        keepExpandedWhileStreaming={false}
        startedAt={isTailProc ? startedAt : undefined}
        updatedAt={updatedAt}
        elapsedMs={segElapsed}
        {projId}
        {convId}
        {botId}
        {workspacePath}
      />
    {:else}
      <SafeMarkdown
        source={seg.text}
        cacheKey={msgKey ? `${msgKey}:${seg.id}` : undefined}
        streaming={Boolean(streaming && idx === lastTextIdx)}
        {projId}
        {convId}
        {botId}
        {deviceId}
        {onOpenExternal}
        {onOpenPreviewUrl}
      />
    {/if}
  {/each}
</div>

<style>
  .bf-tl-blocks {
    display: flex;
    flex-direction: column;
    gap: 6px;
    width: 100%;
    min-width: 0;
    max-width: 100%;
    box-sizing: border-box;
  }
</style>
