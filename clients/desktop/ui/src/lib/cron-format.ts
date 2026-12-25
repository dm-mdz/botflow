const WEEKDAY_MAP: Readonly<Record<string, string>> = {
  '0': '周日',
  '1': '周一',
  '2': '周二',
  '3': '周三',
  '4': '周四',
  '5': '周五',
  '6': '周六',
  '7': '周日',
};

function pad2(n: string): string {
  return n.padStart(2, '0');
}

export function formatCronSummary(rawExpr: string): string {
  const expr = (rawExpr ?? '').trim();
  if (!expr) return '未设置周期';

  const everyMatch = /^every:(\d+)(s|m|h)?$/i.exec(expr);
  if (everyMatch) {
    const val = Number(everyMatch[1]);
    const unit = (everyMatch[2] ?? 's').toLowerCase();
    if (unit === 'h') return `每 ${val} 小时`;
    if (unit === 'm') return `每 ${val} 分钟`;
    if (val >= 3600 && val % 3600 === 0) return `每 ${val / 3600} 小时`;
    if (val >= 60 && val % 60 === 0) return `每 ${val / 60} 分钟`;
    return `每 ${val} 秒`;
  }

  const parts = expr.split(/\s+/);
  if (parts.length !== 5) return expr;
  const [min, hour, dom, mon, dow] = parts as [string, string, string, string, string];

  if (min.startsWith('*/') && hour === '*' && dom === '*' && mon === '*' && dow === '*') {
    return `每 ${min.slice(2)} 分钟`;
  }
  if (min === '0' && hour.startsWith('*/') && dom === '*' && mon === '*' && dow === '*') {
    return `每 ${hour.slice(2)} 小时`;
  }
  if (/^\d+$/.test(min) && hour === '*' && dom === '*' && mon === '*' && dow === '*') {
    return `每小时第 ${min} 分`;
  }
  if (/^\d+$/.test(min) && /^\d+$/.test(hour) && dom === '*' && mon === '*') {
    const hm = `${pad2(hour)}:${pad2(min)}`;
    if (dow === '*') return `每天 ${hm}`;
    if (dow === '1-5') return `工作日 ${hm}`;
    if (dow === '0,6' || dow === '6,0') return `周末 ${hm}`;
    if (WEEKDAY_MAP[dow]) return `每${WEEKDAY_MAP[dow]} ${hm}`;
  }
  if (/^\d+$/.test(min) && /^\d+$/.test(hour) && /^\d+$/.test(dom) && mon === '*' && dow === '*') {
    return `每月 ${dom} 日 ${pad2(hour)}:${pad2(min)}`;
  }
  return expr;
}
