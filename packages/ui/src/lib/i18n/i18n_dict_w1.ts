export const ZH_TO_EN_W1: Readonly<Record<string, string>> = {
  // Wave 1: Presence States (BF-520 / BF-532)
  已排队: 'Queued',
  启动中: 'Starting',
  取消中: 'Cancelling',
  调用工具中: 'Calling tools',
  等待用户: 'Waiting for you',
  等待用户响应: 'Waiting for user',
  待拍板: 'Decision Needed',
  待回答: 'Answer Needed',
  待录凭据: 'Credentials Needed',
  待接管: 'Takeover Needed',
  回复中: 'Responding',
  输出中: 'Streaming',
  忽略错误: 'Dismiss error',

  // Wave 1: Structured Question & Notification Drawer (BF-528)
  待处理通知: 'Pending Notifications',
  查看通知中心: 'Open Notifications',
  暂无待处理通知: 'No pending notifications',
  后台任务: 'Background Task',
  提交回答: 'Submit Answer',
  '补充说明（可选）': 'Additional notes (optional)',
  '请输入补充说明…': 'Enter additional notes…',
  '请输入回答…': 'Enter your answer…',
  去回答: 'Answer',
  去处理: 'Handle',
  查看详情: 'View details',
  暂不回答: 'Skip',
  推荐: 'Recommended',
  单选: 'Single-select',
  多选: 'Multi-select',
  请选择至少一项: 'Select at least one option',
  待确认问题: 'Question',
  结构化提问: 'Question',
  '其他 Bot 后台待办': 'Other Bot background tasks',

  // Wave 1: Stream, Telemetry & Errors (BF-518 / BF-529)
  '等待首字响应…': 'Waiting for first token…',
  生成过程中发生错误: 'An error occurred during generation',
  '（估算）': '(est.)',
  估算: 'Estimated',

  // Wave 1: Seamless Session Handoff (BF-533 / BF-532)
  无感换新会话: 'Seamless New Session',
  无感换班: 'Seamless Handoff',
  换新会话: 'New Session',
  换新会话失败: 'Failed to switch session',
  已预约本轮结束后无感换新会话: 'Scheduled seamless session handoff after this turn',
  '已切入全新 0 压缩会话': 'Switched to a fresh session with 0 compactions',
  本轮结束后自动换新会话: 'Auto handoff after current turn',
  '连续同卡点已触发熔断，请先介入排查':
    'Repeated same blocker tripped circuit breaker; please intervene',
  '1 小时内换班次数已达上限': 'Hourly handoff limit reached',

  // Wave 1: Code Block Copy (BF-534) & Markdown Preview (BF-647)
  已复制: 'Copied',
  复制代码: 'Copy code',
  复制失败: 'Copy failed',
  查看源码: 'View source',
  预览排版: 'Preview rendered',
  自动换行: 'Wrap lines',
  取消自动换行: 'Disable line wrap',
};
