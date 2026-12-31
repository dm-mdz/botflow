/**
 * Chat domain state barrel (BF-869 thinned: removed catchup_cursor, ordered_pipe_keys, post_send_probe).
 * Dependency boundary: L0 transport, protocol types, and state/shared only.
 */
export * from './stream_reducer';
export * from './send_message';
export * from './conv_normalizers';
export * from './reading_anchor';
export * from './attachment_upload_policy';
export * from './stream_blocks_reducer';

// Compat no-op surface retained exclusively for untouched stream.svelte.ts import boundary (0 timers).
export const POST_SEND_PROBE_MS = 5_000;
export interface PostSendProbeStreamLike { active: boolean; optimistic?: boolean; lastHeartbeatMs?: number }
export interface PostSendProbeOptions { turnId?: number; onFallbackReload?: () => Promise<unknown> | void; hasNewReply?: () => boolean }
export interface PostSendProbeJob { armedAtMs: number; shouldSkip: () => boolean; onProbe: () => Promise<void> | void }
export const isPostSendProbeSatisfied = (cur: PostSendProbeStreamLike | undefined, armedAtMs: number, hasNewReply?: () => boolean): boolean =>
  Boolean(hasNewReply?.() || (cur?.active && !cur.optimistic && (cur.lastHeartbeatMs ?? 0) >= armedAtMs));
export class PostSendProbeScheduler {
  arm(_convId: number, _job: PostSendProbeJob): void {}
  schedule(_convId: number, _opts: PostSendProbeOptions, _getHot: () => PostSendProbeStreamLike | undefined, _resume: () => Promise<number>): void {}
  cancel(_convId: number): void {}
  cancelAll(): void {}
}
