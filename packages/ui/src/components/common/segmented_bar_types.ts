export type SegmentTone = 'accent' | 'ok' | 'warn' | 'danger' | 'muted';

export interface StageSegmentItem {
  id: string;
  label: string;
  detail?: string;
  fillPct: number;
  tone: SegmentTone;
  active?: boolean;
}
