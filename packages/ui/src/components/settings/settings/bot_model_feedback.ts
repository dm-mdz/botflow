/**
 * Feedback message formatters for single and batch Bot exec-device switches in BotModelSubTab.svelte.
 */
import { t } from '../../../lib/i18n/index.svelte';

export function formatSingleExecSwitchFeedback(res: {
  state?: string;
  crossOs?: boolean;
  targetName?: string;
}): string {
  const device = res.targetName ?? '';
  if (res.state === 'pending') {
    return res.crossOs
      ? t('待当前轮次结束后切换至 {device}，跨平台切机请核对项目工作目录', { device })
      : t('待当前轮次结束后切换至 {device}', { device });
  }
  return res.crossOs
    ? t('已切换至 {device}，跨平台切机请核对项目工作目录', { device })
    : t('已切换至 {device}', { device });
}

export function formatBatchExecSwitchFeedback(
  devRes: { switched: number; skipped: number; pending: number; failed: number; crossOs: boolean; firstError?: string | null },
  targetName: string,
): { feedback: string; errorMsg: string | null } {
  if (devRes.pending > 0 || devRes.failed > 0) {
    const baseMsg = t('批量切机完成：已切换 {ok}、待空闲切换 {pending}、失败 {fail}', {
      ok: devRes.switched,
      pending: devRes.pending,
      fail: devRes.failed,
    });
    const feedback =
      devRes.pending > 0 && devRes.crossOs
        ? `${baseMsg}（${t('待当前轮次结束后切换至 {device}，跨平台切机请核对项目工作目录', { device: targetName })}）`
        : baseMsg;
    return { feedback, errorMsg: devRes.firstError ?? null };
  }
  const feedback = devRes.crossOs
    ? t('已切换至 {device}，跨平台切机请核对项目工作目录', { device: targetName })
    : t('已为 {count} 个 Bot 切换至 {device}', { count: devRes.switched + devRes.skipped, device: targetName });
  return { feedback, errorMsg: null };
}
