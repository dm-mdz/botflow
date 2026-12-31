import type { ChatActualDeliveryMode, ChatNoticeKind, ChatStepKind } from '@botflow/core/state/chat';
import type { StreamTimelineBlock } from './stream_types';

export type { ChatActualDeliveryMode, ChatNoticeKind, ChatStepKind };
export type ChatPerspective = 'conv' | 'bot' | 'session';
export type MessageDeliveryMode = 'auto' | 'steer' | 'queue' | 'interrupt';
export type MessageQueueState = 'SENT' | 'QUEUED' | 'DISPATCHED' | 'FAILED' | 'WITHDRAWN';
export type MessageLifecycleStatus = 'streaming' | 'done' | 'aborted' | 'interrupted' | 'error';

export type ChatTimelineBlock = StreamTimelineBlock & {
  stepKind?: ChatStepKind;
  step_kind?: ChatStepKind;
};

export interface ConvMemberInfo {
  botId: number;
  name: string;
  roleName?: string;
  projId: number;
  projName?: string;
  crossProject?: boolean;
}

export interface ConversationItem {
  id: number;
  convUid?: string;
  projId: number;
  title: string;
  kind?: string;
  isGroup: boolean;
  dissolved: boolean;
  pinned?: boolean;
  unreadCount?: number;
  crossProject?: boolean;
  lastSeq?: number;
  lastMsgMs?: number;
  memberBotIds: number[];
  members?: ConvMemberInfo[];
}

export interface ChatMessageCardMeta {
  kind:
    | 'takeover'
    | 'decision'
    | 'task_decision'
    | 'approval'
    | 'breaker'
    | 'error'
    | 'auth_required'
    | 'app_stream'
    | 'handoff'
    | 'system_notice' | 'subbot_reply';
  decisionId?: number;
  streamKind?: 'browser' | 'desktop';
  target?: 'browser' | 'computer';
  title?: string;
  detail?: string;
  previewUrl?: string;
  summary?: string;
  oldSess?: string;
  newSess?: string;
  reason?: string;
}

export interface ChatMessageAttachment {
  id: string;
  name: string;
  path?: string;
  sha256?: string;
  mime: string;
  size: number;
  kind: 'image' | 'video' | 'audio' | 'file';
  deliveryMode?: 'inline' | 'path_ref';
  previewUrl?: string;
  thumbUrl?: string;
}

export interface ChatFedMsgRange {
  firstId: number;
  lastId: number;
  count: number;
}

export interface ChatMessage {
  id: number;
  msgUid?: string;
  convId: number;
  convSeq: number;
  clientMsgId?: string;
  msgKind?: string;
  noticeKind?: ChatNoticeKind;
  isCritical?: boolean;
  collapsedSummary?: string;
  batchReview?: Record<string, unknown>;
  senderRole: 'user' | 'assistant' | 'system';
  senderBotId?: number;
  senderName: string;
  content: string;
  thinking?: string;
  thinkingMs?: number;
  toolSteps?: Array<{ id: string; name: string; status: string; summary?: string; stepKind?: ChatStepKind }>;
  blocks?: ChatTimelineBlock[];
  attachments?: ChatMessageAttachment[];
  cardMeta?: ChatMessageCardMeta;
  replyToMsgId?: number;
  turnId?: number;
  turnUid?: string;
  fedTurnId?: number;
  fedTurnUid?: string;
  fedMsgIds?: number[];
  fedMsgRange?: ChatFedMsgRange;
  steered?: boolean;
  isSegment?: boolean;
  isTurnTrace?: boolean;
  traceStepCount?: number;
  traceThinkingMs?: number;
  queueState?: MessageQueueState;
  canWithdraw?: boolean;
  canPromote?: boolean;
  canContinue?: boolean;
  execDeviceOffline?: boolean;
  actualDeliveryMode?: ChatActualDeliveryMode;
  msgStatus?: MessageLifecycleStatus;
  status: MessageQueueState;
  cancelled?: boolean;
  abortReason?: string;
  errorCode?: string;
  errorMessage?: string;
  createdAtMs: number;
  finishedAtMs?: number;
  compactionSummary?: string;
  vendorNotice?: string;
}

export interface SlashCommandItem {
  name: string;
  layer: 'system' | 'skill' | 'harness';
  description: string;
}

export const DEFAULT_SLASH_COMMANDS: SlashCommandItem[] = [
  { name: 'clear', layer: 'system', description: '清空当前上下文视图' },
  { name: 'compact', layer: 'system', description: '压缩当前对话上下文' },
  { name: 'handoff', layer: 'system', description: '生成交接摘要' },
];
