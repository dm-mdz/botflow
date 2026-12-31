/**
 * Thin bindings adapter over `@botflow/core/state/chat` `stream_blocks_reducer.ts` (BF-829/BF-869).
 * Uses direct server-deduped delta append for thinking chunks (no client dedupe shim).
 */
import {
  appendBlockEvent as coreAppendBlockEvent,
  coalesceContiguousTextBlocks,
  deriveFieldsFromBlocks as coreDeriveFieldsFromBlocks,
  normalizeTimelineBlocks,
  type AppendBlockEventInput,
} from '@botflow/core/state/chat';
import { mergeToolStepUpdate } from '../lib/tool_step_title';
import type { StreamTimelineBlock, StreamToolStep } from './stream_types';

export { coalesceContiguousTextBlocks, normalizeTimelineBlocks };
export type { StreamTimelineBlock };
export type AppendBlockInput = AppendBlockEventInput;

const UI_BLOCK_MERGE_HOOKS = {
  mergeThinking: (current: string, chunk: string): string => `${current}${chunk}`,
  mergeTool: mergeToolStepUpdate,
};

export function appendBlockEvent(
  prevBlocks: readonly StreamTimelineBlock[] | undefined,
  ev: AppendBlockInput,
): { blocks: StreamTimelineBlock[]; lastBlockSeq: number } {
  return coreAppendBlockEvent(prevBlocks, ev, UI_BLOCK_MERGE_HOOKS);
}

export function deriveFieldsFromBlocks(blocks: readonly StreamTimelineBlock[]): {
  text: string;
  thinking: string;
  tools: StreamToolStep[];
  lastBlockSeq: number;
} {
  return coreDeriveFieldsFromBlocks(blocks, UI_BLOCK_MERGE_HOOKS);
}
