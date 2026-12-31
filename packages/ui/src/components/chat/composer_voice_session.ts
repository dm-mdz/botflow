/**
 * Voice recording session queue helpers for ComposerVoiceButton.
 * Extracted to keep ComposerVoiceButton.svelte <= 400L (BF-ARCH-05).
 */

export interface ActiveVoiceSession {
  sessionId: number;
  epoch: number;
  discarded: boolean;
  targetConvId: number;
  language: string;
  formatBullets: boolean;
  nextCommitSeq: number;
  committedSeqs: Set<number>;
  bufferedResults: Map<number, string>;
  inFlight: number;
}

export function createActiveVoiceSession(opts: {
  epoch: number;
  targetConvId: number;
  language: string;
  formatBullets: boolean;
}): ActiveVoiceSession {
  return {
    sessionId: 0,
    epoch: opts.epoch,
    discarded: false,
    targetConvId: opts.targetConvId,
    language: opts.language,
    formatBullets: opts.formatBullets,
    nextCommitSeq: 1,
    committedSeqs: new Set<number>(),
    bufferedResults: new Map<number, string>(),
    inFlight: 0,
  };
}

export const MAX_RETAINED_COMMITTED_SEQS = 8;

export function isVoiceSegmentCommitted(session: ActiveVoiceSession, segSeq: number): boolean {
  return segSeq < session.nextCommitSeq || session.committedSeqs.has(segSeq);
}

export function flushOrderedVoiceSession(
  session: ActiveVoiceSession,
  onDeliver: (targetConvId: number, text: string) => void,
): void {
  while (session.bufferedResults.has(session.nextCommitSeq)) {
    const seq = session.nextCommitSeq;
    const text = session.bufferedResults.get(seq) ?? '';
    session.bufferedResults.delete(seq);
    session.nextCommitSeq += 1;
    if (session.committedSeqs.has(seq)) continue;
    session.committedSeqs.add(seq);
    if (text) onDeliver(session.targetConvId, text);
  }
  const floor = session.nextCommitSeq - MAX_RETAINED_COMMITTED_SEQS;
  if (floor > 1 && session.committedSeqs.size > MAX_RETAINED_COMMITTED_SEQS) {
    for (const oldSeq of session.committedSeqs) {
      if (oldSeq < floor) session.committedSeqs.delete(oldSeq);
    }
  }
}
