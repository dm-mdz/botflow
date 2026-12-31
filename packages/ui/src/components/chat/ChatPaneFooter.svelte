<script lang="ts">
  import { chatStore, type ChatMessage, type ConversationItem } from '../../bindings/chat.svelte';
  import type { BotItem } from '../../bindings/workspace.svelte';
  import * as bp from './bot_perspective';
  import * as ca from './chat_actions';
  import ChatAcpToast from './ChatAcpToast.svelte';
  import ChatOfflinePendingBar from './ChatOfflinePendingBar.svelte';
  import ChatSendErrorBanner from './ChatSendErrorBanner.svelte';
  import ComposerBar from './ComposerBar.svelte';
  import type { CodexServiceTier } from './composer_selection';
  import RetiredWorkerBanner from './RetiredWorkerBanner.svelte';
  import SelectionQuotePill from './SelectionQuotePill.svelte';

  interface Props {
    effectiveConvId: number;
    composerTargetConvId: number;
    composerTargetConv: ConversationItem | null;
    perspective: bp.ChatPerspective;
    primaryBot: BotItem | null;
    activePerspectiveBot: BotItem | null;
    activeBotSendTargets: readonly ConversationItem[];
    isDissolved: boolean;
    activeRetiredWorker: BotItem | null;
    execDeviceOffline: boolean;
    offlineQueuedMsgs: readonly ChatMessage[];
    sendError: string | null;
    sendPrimaryUnreachable: boolean;
    listWrapEl: HTMLDivElement | undefined;
    onClearSendError: () => void;
    onClearRetiredWorker: () => void;
    onSelectBotViewSendConv: (convId: number) => void;
    onVendorChange: (sel: {
      vendor: BotItem['vendor'];
      model: string;
      tier: string;
      permMode: string;
      serviceTier?: CodexServiceTier;
    }) => Promise<boolean>;
    onSend: (payload: bp.ChatPaneSendPayload) => Promise<boolean>;
    onOpenAccountSettings: () => void;
    onJumpToMessage: (id: number) => void;
  }

  let props: Props = $props();
</script>

<ChatOfflinePendingBar
  execDeviceOffline={props.execDeviceOffline}
  offlineQueuedMsgs={props.offlineQueuedMsgs}
  withdrawError={chatStore.withdrawError}
  promoteError={chatStore.promoteError}
  promotingMsgIds={chatStore.promotingMsgIds}
  onWithdraw={(qm) => void chatStore.withdrawQueuedMessage(props.effectiveConvId, qm)}
  onPromote={(qm) => void chatStore.promoteQueuedMessage(props.effectiveConvId, qm)}
/>
<ChatSendErrorBanner
  sendError={props.sendError}
  primaryUnreachable={props.sendPrimaryUnreachable}
  onRecovered={props.onClearSendError}
/>
{#if props.isDissolved}
  <div class="bf-dissolved-banner" role="status" data-testid="chat-dissolved-banner">
    该群聊已解散，仅可查看历史记录
  </div>
{:else if props.activeRetiredWorker}
  <RetiredWorkerBanner worker={props.activeRetiredWorker} onWoken={props.onClearRetiredWorker} />
{:else}
  <ComposerBar
    convId={props.composerTargetConvId}
    botId={props.primaryBot?.id}
    execDeviceId={props.primaryBot?.execDeviceId}
    placeholder={bp.formatSessionComposerPlaceholder(props.perspective, props.composerTargetConv, props.activePerspectiveBot)}
    initialVendor={props.primaryBot?.vendor ?? 'agy'}
    initialModel={props.primaryBot?.model}
    initialTier={props.primaryBot?.reasoningTier}
    initialPermMode={props.primaryBot?.permMode}
    initialServiceTier={(props.primaryBot?.serviceTier as CodexServiceTier) ?? ''}
    remoteExecution={ca.isRemoteExecutionBot(props.primaryBot)}
    onVendorChange={props.onVendorChange}
    onSend={props.onSend}
    onOpenAccountSettings={props.onOpenAccountSettings}
    onJumpToMessage={props.onJumpToMessage}
  />
{/if}
<SelectionQuotePill
  containerEl={props.listWrapEl}
  convId={props.composerTargetConvId}
  disabled={props.isDissolved || Boolean(props.activeRetiredWorker)}
  fallbackSender={props.primaryBot?.name ?? 'Bot'}
/>
<ChatAcpToast convId={props.effectiveConvId} />
