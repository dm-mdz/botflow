// @vitest-environment jsdom
import { cleanup, fireEvent, render } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it } from 'vitest';
import { purgeAccountStores } from '../bindings/account_switch_purge';
import { normalizeChatMessage } from '../bindings/chat_normalizers';
import { prefsStore } from '../bindings/prefs.svelte';
import { workspaceStore, type BotItem } from '../bindings/workspace.svelte';
import MessageBubble from '../components/chat/MessageBubble.svelte';
import { parseSubbotReplyMsg } from '../components/chat/subbot_reply_parser';
import type { ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import {
  clearMarkdownBlockCache,
  normalizeCjkBoldDelimiters,
  parseMarkdownBlocks,
} from '../components/common/markdown_blocks';
import { renderMarkdownPreviewHtml } from '../components/common/markdown_block_helpers';
import { resetTestHarness } from './test_harness';

function makeTimelineMsg(overrides: Partial<ChatTimelineMsg>): ChatTimelineMsg {
  const id = overrides.id ?? 901;
  return {
    key: `msg:${id}`,
    id,
    convId: 10,
    convSeq: 10,
    senderRole: 'assistant',
    senderBotId: 86884,
    senderName: '后端架构师',
    status: 'SENT',
    content: '已完成协议落盘并提交回归。',
    createdAtMs: Date.now() - 15_000,
    ...overrides,
  };
}

function makeBot(id: number, name: string): BotItem {
  return {
    id,
    botUid: `bot_${id}`,
    projId: 1,
    name,
    vendor: 'claude',
    model: 'claude-sonnet-4',
    reasoningTier: 'medium',
    approvalMode: 'default',
    roleTier: 'worker',
    dmConvId: 100 + id,
    sortOrder: id,
    hidden: false,
    retired: false,
    isDefault: false,
  } as unknown as BotItem;
}

describe('P1 BF-1164: Collapsible Sub-Bot Reply Pill + CJK Punctuation-Adjacent Bold Markdown Fix', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    purgeAccountStores({ nextAccountId: 'default' });
    clearMarkdownBlockCache();
    prefsStore.lang = 'zh-CN';
    workspaceStore.bots = [
      makeBot(86884, '后端架构师'),
      makeBot(88488, '前端架构师'),
    ];
  });

  afterEach(() => {
    cleanup();
    purgeAccountStores({ nextAccountId: 'default' });
    clearMarkdownBlockCache();
    resetTestHarness();
  });

  it('renders new BE msg_kind=subbot_reply + cardMeta as single-line collapsed pill with 0 刚刚完成 / 0 重试 and expands on click', async () => {
    const msg = makeTimelineMsg({
      id: 5001,
      msgKind: 'subbot_reply',
      cardMeta: {
        kind: 'subbot_reply',
        subbot_name: '后端架构师',
        source_bot_id: 86884,
        source_turn_id: 777,
      } as unknown as ChatTimelineMsg['cardMeta'],
      content: '已完成 **四期（proj/phase4）**接口冻结合入。',
    });

    const parsed = parseSubbotReplyMsg(msg);
    expect(parsed).toMatchObject({
      subbotName: '后端架构师',
      sourceBotId: 86884,
      sourceTurnId: 777,
      body: '已完成 **四期（proj/phase4）**接口冻结合入。',
    });

    const view = render(MessageBubble, { props: { msg } });
    const pill = view.getByTestId('subbot-reply-pill-5001');
    const toggle = view.getByTestId('subbot-reply-toggle-5001');

    expect(pill).toBeTruthy();
    expect(toggle.getAttribute('aria-expanded')).toBe('false');
    expect(toggle.textContent).toContain('后端架构师');
    expect(toggle.textContent).toContain('进展回执');
    expect(toggle.textContent).toMatch(/\d{2}:\d{2}/);
    // Suppressed regular bubble chrome: 0 刚刚完成, 0 重试, 0 footer actions
    expect(view.container.textContent).not.toContain('刚刚完成');
    expect(view.queryByTestId('msg-quick-regen-5001')).toBeNull();
    expect(view.queryByTestId('msg-quick-actions-5001')).toBeNull();
    expect(view.queryByTestId('subbot-reply-body-5001')).toBeNull();

    // Expanding shows clean formatted markdown body (with CJK bold rendered)
    await fireEvent.click(toggle);
    expect(toggle.getAttribute('aria-expanded')).toBe('true');
    const body = view.getByTestId('subbot-reply-body-5001');
    expect(body.innerHTML).toContain('<strong>四期（proj/phase4）</strong>');
    expect(body.textContent).not.toContain('**');

    // Manual expand persists across remount until account purge clears hook
    view.unmount();
    const view2 = render(MessageBubble, { props: { msg } });
    expect(view2.getByTestId('subbot-reply-toggle-5001').getAttribute('aria-expanded')).toBe('true');
    expect(view2.getByTestId('subbot-reply-body-5001')).toBeTruthy();
    view2.unmount();

    purgeAccountStores({ nextAccountId: 'acct_next' });
    const view3 = render(MessageBubble, { props: { msg } });
    expect(view3.getByTestId('subbot-reply-toggle-5001').getAttribute('aria-expanded')).toBe('false');
    view3.unmount();
  });

  it('renders legacy [子 Bot 回复 @前端架构师] messages as identical pill with raw prefix stripped', async () => {
    const msg = makeTimelineMsg({
      id: 5002,
      senderBotId: 88488,
      senderName: '主控总监',
      content: '[子 Bot 回复 @前端架构师]\n正文内容：**「测试」**效果已验证。',
    });

    const parsed = parseSubbotReplyMsg(msg);
    expect(parsed).toMatchObject({
      subbotName: '前端架构师',
      body: '正文内容：**「测试」**效果已验证。',
    });

    const view = render(MessageBubble, { props: { msg } });
    const toggle = view.getByTestId('subbot-reply-toggle-5002');
    expect(toggle.getAttribute('aria-expanded')).toBe('false');
    expect(toggle.textContent).toContain('前端架构师');
    expect(toggle.textContent).toContain('进展回执');
    expect(view.queryByTestId('msg-quick-regen-5002')).toBeNull();
    expect(view.container.textContent).not.toContain('刚刚完成');

    await fireEvent.click(toggle);
    const body = view.getByTestId('subbot-reply-body-5002');
    expect(body.textContent).not.toContain('[子 Bot 回复');
    expect(body.innerHTML).toContain('<strong>「测试」</strong>效果已验证');
    view.unmount();
  });

  it('returns null from parseSubbotReplyMsg for normal assistant & user messages', () => {
    expect(parseSubbotReplyMsg(makeTimelineMsg({ id: 5003, content: '普通回复内容' }))).toBeNull();
    expect(
      parseSubbotReplyMsg(makeTimelineMsg({ id: 5004, senderRole: 'user', content: '你好' })),
    ).toBeNull();
  });

  it('preserves structured subbot_reply card_json end-to-end through normalizeChatMessage -> parseSubbotReplyMsg -> MessageBubble', async () => {
    const rawBeRow = {
      id: 5005,
      conv_id: 10,
      conv_seq: 11,
      sender_type: 'bot',
      sender_bot_id: 86884,
      msg_kind: 'subbot_reply',
      card_json: JSON.stringify({
        kind: 'subbot_reply',
        subbot_name: '后端架构师',
        source_bot_id: 86884,
        source_turn_id: 99,
      }),
      body_text: '已完成 **四期（proj/phase4）**落盘。',
      status: 'done',
      created_ms: Date.now() - 5_000,
    };

    const normalized = normalizeChatMessage(rawBeRow, 10);
    expect(normalized.msgKind).toBe('subbot_reply');
    expect(normalized.cardMeta).toMatchObject({
      kind: 'subbot_reply',
      subbot_name: '后端架构师',
      source_bot_id: 86884,
      source_turn_id: 99,
    });

    const timelineMsg: ChatTimelineMsg = {
      ...normalized,
      key: `msg:${normalized.id}`,
    };
    const parsed = parseSubbotReplyMsg(timelineMsg);
    expect(parsed).toMatchObject({
      subbotName: '后端架构师',
      sourceBotId: 86884,
      sourceTurnId: 99,
      body: '已完成 **四期（proj/phase4）**落盘。',
    });

    const view = render(MessageBubble, { props: { msg: timelineMsg } });
    const toggle = view.getByTestId('subbot-reply-toggle-5005');
    expect(toggle.getAttribute('aria-expanded')).toBe('false');
    expect(toggle.textContent).toContain('后端架构师');
    expect(toggle.textContent).toContain('进展回执');
    expect(view.queryByTestId('msg-quick-regen-5005')).toBeNull();
    expect(view.container.textContent).not.toContain('刚刚完成');

    await fireEvent.click(toggle);
    const body = view.getByTestId('subbot-reply-body-5005');
    expect(body.innerHTML).toContain('<strong>四期（proj/phase4）</strong>落盘');
    view.unmount();
  });

  it('renders CJK punctuation-adjacent **bold** cleanly across renderMarkdownSlice & renderMarkdownPreviewHtml while keeping code, URLs & ASCII untouched', () => {
    const md = [
      '1. 正式归入**四期（proj/phase4）**',
      '2. 正式归入**四期（proj/phase4）**下周启动',
      '3. **「测试」**效果与这是**（重点）**说明及**「`code`测试」**效果',
      '4. 行内代码 `**四期（proj/phase4）**` 与 ``**「测试」**效果`` 必须原样保留',
      '5. 普通英文 **bold text** 和 a**b**c 和 https://example.com/a**b**c 保持不变',
      '',
      '```markdown',
      '正式归入**四期（proj/phase4）**下周启动',
      '**「测试」**效果',
      '```',
      '',
      '~~~text',
      '正式归入**四期（proj/phase4）**下周启动',
      '~~~',
    ].join('\n');

    const blocks = parseMarkdownBlocks(md, 'light', false);
    const nonCodeHtml = blocks.filter((b) => !b.isCode).map((b) => b.html).join('\n');
    expect(nonCodeHtml).toContain('正式归入<strong>四期（proj/phase4）</strong>');
    expect(nonCodeHtml).toContain('正式归入<strong>四期（proj/phase4）</strong>下周启动');
    expect(nonCodeHtml).toContain('<strong>「测试」</strong>效果');
    expect(nonCodeHtml).toContain('这是<strong>（重点）</strong>说明');
    expect(nonCodeHtml).toContain('<strong>「<code>code</code>测试」</strong>效果');
    expect(nonCodeHtml).toContain('<code>**四期（proj/phase4）**</code>');
    expect(nonCodeHtml).toContain('<code>**「测试」**效果</code>');
    expect(nonCodeHtml).toContain('<strong>bold text</strong>');
    expect(nonCodeHtml).toContain('a<strong>b</strong>c');

    // Fenced code blocks keep raw literal ** untouched
    const codeBlocks = blocks.filter((b) => b.isCode);
    expect(codeBlocks).toHaveLength(2);
    expect(codeBlocks[0]!.code).toContain('正式归入**四期（proj/phase4）**下周启动');
    expect(codeBlocks[0]!.code).toContain('**「测试」**效果');
    expect(codeBlocks[1]!.code).toContain('正式归入**四期（proj/phase4）**下周启动');
    // Markdown preview of fenced markdown block also renders CJK bold cleanly
    expect(codeBlocks[0]!.previewHtml).toContain('正式归入<strong>四期（proj/phase4）</strong>下周启动');
    expect(codeBlocks[0]!.previewHtml).toContain('<strong>「测试」</strong>效果');

    // Direct normalizer guarantees non-CJK / URL / inline code / fence preservation
    expect(normalizeCjkBoldDelimiters('a**b**c')).toBe('a**b**c');
    expect(normalizeCjkBoldDelimiters('Hello **world**!')).toBe('Hello **world**!');
    expect(normalizeCjkBoldDelimiters('见 https://example.com/a**b**c 说明')).toBe(
      '见 https://example.com/a**b**c 说明',
    );
    expect(normalizeCjkBoldDelimiters('`**四期（proj/phase4）**`')).toBe(
      '`**四期（proj/phase4）**`',
    );
    expect(renderMarkdownPreviewHtml('正式归入**四期（proj/phase4）**下周启动')).toContain(
      '正式归入<strong>四期（proj/phase4）</strong>下周启动',
    );
  });
});
