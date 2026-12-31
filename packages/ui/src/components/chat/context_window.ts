import type { VendorId } from '@botflow/core/protocol';
import { catalogStore } from '../../bindings/catalog.svelte';
import type { TurnStreamState } from '../../bindings/stream.svelte';

export type ContextRingTone = 'idle' | 'ok' | 'warn' | 'danger';

export interface ContextWindowUsage {
  readonly usedTokens: number | null;
  readonly maxTokens: number;
  readonly ratio: number | null;
  readonly percent: number | null;
  readonly percentLabel: string;
  readonly tone: ContextRingTone;
}

const DEFAULT_CONTEXT_WINDOW = 200_000;

/**
 * Resolves the model's context window size (in tokens) from P3 `catalogStore.getLiveModels`
 * first, falling back to heuristics aligned with backend `catalog_resolve_context_window`
 * and finally 200K.
 */
export function resolveModelContextWindow(
  model?: string | null,
  vendor?: VendorId | string | null,
): number {
  const m = (model ?? '').trim().toLowerCase();
  const vNorm = (vendor ?? '').trim().toLowerCase();
  if (vNorm) {
    const liveList = catalogStore.getLiveModels(vNorm as VendorId);
    if (m) {
      const exact = liveList.find((item) => item.id.toLowerCase() === m);
      if (exact?.context_window && exact.context_window > 0) return exact.context_window;
    }
  }
  if (m) {
    for (const v of catalogStore.vendors) {
      const exact = catalogStore.getLiveModels(v.id).find((item) => item.id.toLowerCase() === m);
      if (exact?.context_window && exact.context_window > 0) return exact.context_window;
    }
    if (m.includes('claude')) {
      return m.includes('[1m]') || m.includes('1m') ? 1_000_000 : 200_000;
    }
    if (m.includes('gemini') || m.includes('neon') || m.includes('carbon')) return 1_048_576;
    if (m.includes('gpt-5.4')) {
      return m.includes('mini') || m.includes('nano') ? 400_000 : 1_000_000;
    }
    if (m.includes('gpt-5')) return 400_000;
    if (m.includes('o3') || m.includes('o4') || m.includes('codex')) return 200_000;
    if (m.includes('gpt-4.1')) return 1_000_000;
    if (m.includes('gpt-4o')) return 128_000;
    if (m.includes('deepseek')) return 131_072;
    if (m.includes('qwen3.8-max') || m.includes('qwen3.8')) return 983_616;
    if (m.includes('qwen3-coder') || m.includes('qwen')) return 262_144;
    if (m.includes('kimi-k3.1-pro') || m.includes('kimi')) return 262_144;
  }
  if (vNorm === 'gemini' || vNorm === 'agy') return 1_048_576;
  if (vNorm === 'qwen') return 983_616;
  if (vNorm === 'kimi') return 262_144;
  if (vNorm === 'codex') return 400_000;
  if (vNorm === 'deepseek') return 131_072;
  if (vNorm === 'claude' || vNorm === 'opencode') return 200_000;
  return DEFAULT_CONTEXT_WINDOW;
}

export function computeContextWindowUsage(
  stream: TurnStreamState | null | undefined,
  fallbackMaxTokens: number,
): ContextWindowUsage {
  const liveMax =
    stream && Number.isFinite(stream.contextSize) && stream.contextSize > 0
      ? stream.contextSize
      : 0;
  const safeMax =
    liveMax > 0
      ? liveMax
      : Number.isFinite(fallbackMaxTokens) && fallbackMaxTokens > 0
        ? fallbackMaxTokens
        : DEFAULT_CONTEXT_WINDOW;

  const used =
    stream && Number.isFinite(stream.contextUsed) && stream.contextUsed > 0
      ? stream.contextUsed
      : 0;
  if (used <= 0) {
    const knownZero = Boolean(
      stream && (stream.contextKnown === true || stream.contextSource === 'compacted'),
    );
    if (knownZero) {
      return {
        usedTokens: 0,
        maxTokens: safeMax,
        ratio: 0,
        percent: 0,
        percentLabel: '0%',
        tone: 'ok',
      };
    }
    return {
      usedTokens: null,
      maxTokens: safeMax,
      ratio: null,
      percent: null,
      percentLabel: '—',
      tone: 'idle',
    };
  }
  const ratio = Math.min(1, Math.max(0, used / safeMax));
  const rounded = Math.round(ratio * 100);
  const percent = ratio > 0 && rounded === 0 ? 1 : Math.min(100, rounded);
  const percentLabel = ratio > 0 && rounded === 0 ? '<1%' : `${percent}%`;
  const tone: ContextRingTone = percent >= 90 ? 'danger' : percent >= 70 ? 'warn' : 'ok';
  return {
    usedTokens: used,
    maxTokens: safeMax,
    ratio,
    percent,
    percentLabel,
    tone,
  };
}
