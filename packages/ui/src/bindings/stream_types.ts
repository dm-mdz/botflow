export type ContextSource = 'authoritative' | 'estimated' | 'compacted' | 'none';

export interface StreamTimelineBlock {
  seq: number;
  endSeq?: number;
  kind: 'thinking' | 'tool' | 'text';
  text?: string;
  tool_id?: string;
  name?: string;
  status?: 'running' | 'done' | 'error';
  summary?: string;
  ms?: number;
}

export type StreamPhase =
  | 'sending'
  | 'waking'
  | 'connecting'
  | 'session'
  | 'configuring'
  | 'ready'
  | 'thinking'
  | 'working_silent'
  | 'tool_calling'
  | 'streaming'
  | 'cancelling'
  | '';

export interface StreamToolStep {
  id: string;
  name: string;
  status: 'running' | 'done' | 'error';
  summary: string;
}

export interface StreamPlanItem {
  id: string;
  title: string;
  status: 'pending' | 'in_progress' | 'done';
}

/**
 * BF-623 (S-1/S-3): Lightweight per-conversation stream metrics & control state.
 * Holds ZERO message body copies (`text` / `thinking` / `blocks` / `tools` live exclusively
 * in `chatStore.messagesByConv` under the authoritative precreated `msg_id`).
 */
export interface TurnStreamState {
  turnId: number;
  turnUid?: string;
  convId: number;
  botId: number;
  activeMsgId?: number;
  activeMsgUid?: string;
  activeConvSeq?: number;
  active: boolean;
  optimistic?: boolean;
  /** True when active status was updated in background without accumulating text/thinking/blocks. */
  backgroundDeferred?: boolean;
  /** BF-630: True when this conv is tracked in lightweight background status-only mode (0 body/Markdown). */
  lightweightOnly?: boolean;
  /** BF-630: True when foreground switch must single-flight hydrate via 5929 and/or loadHistory. */
  needsHydrate?: boolean;
  authoritativeTerminal?: boolean;
  baselineMsgId?: number;
  baselineConvSeq?: number;
  phase?: StreamPhase;
  phaseLabel?: string;
  startedAtMs?: number;
  hasAuthoritativeStart?: boolean;
  finishedAtMs?: number;
  lastHeartbeatMs?: number;
  elapsedMs?: number;
  aborted?: boolean;
  cancelled?: boolean;
  abortReason?: string;
  errorCode?: string;
  errorMessage?: string;
  finalMsgId?: number;
  plan: StreamPlanItem[];
  contextUsed: number;
  contextSize: number;
  contextRatio: number;
  contextSource?: ContextSource;
  contextKnown?: boolean;
  contextModel?: string;
  ttftMs: number;
  tps: number;
  cacheHitRate: number;
  inputTokens?: number;
  uncachedInputTokens?: number;
  outputTokens?: number;
  cachedInputTokens?: number;
  costUsd?: number;
}

/**
 * BF-638 P0-2: Physically isolated cold telemetry cache per conversation.
 * Cold history / metric hydration writes ONLY here, never creating inactive ghosts in `byConv`.
 */
export interface ConvTelemetryCache {
  convId: number;
  turnId: number;
  turnUid: string;
  botId: number;
  contextUsed: number;
  contextSize: number;
  contextRatio: number;
  contextSource?: ContextSource;
  contextKnown?: boolean;
  contextModel?: string;
  ttftMs: number;
  tps: number;
  elapsedMs?: number;
  cacheHitRate: number;
  inputTokens?: number;
  uncachedInputTokens?: number;
  outputTokens?: number;
  cachedInputTokens?: number;
  costUsd?: number;
  updatedAtMs: number;
}
