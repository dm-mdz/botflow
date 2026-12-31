/**
 * Strips ANSI CSI/OSC escape sequences cleanly without regex control-char literals
 * (keeps ESLint no-control-regex clean and handles ConPTY/POSIX PTY stream chunks).
 */
function skipCsiSequence(input: string, start: number): number {
  let i = start;
  const len = input.length;
  while (i < len) {
    const ch = input.charCodeAt(i);
    i += 1;
    if (ch >= 0x40 && ch <= 0x7e) break;
  }
  return i;
}

function skipOscSequence(input: string, start: number): number {
  let i = start;
  const len = input.length;
  while (i < len) {
    const ch = input.charCodeAt(i);
    if (ch === 0x07) return i + 1;
    if (ch === 0x1b && i + 1 < len && input.charCodeAt(i + 1) === 0x5c) return i + 2;
    i += 1;
  }
  return i;
}

export function stripAnsiEscapes(input: string): string {
  let out = '';
  let i = 0;
  const len = input.length;
  while (i < len) {
    if (input.charCodeAt(i) !== 0x1b) {
      out += input[i]!;
      i += 1;
      continue;
    }
    const next = i + 1 < len ? input.charCodeAt(i + 1) : 0;
    if (next === 0x5b) i = skipCsiSequence(input, i + 2);
    else if (next === 0x5d) i = skipOscSequence(input, i + 2);
    else i += 2;
  }
  return out;
}
