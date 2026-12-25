/**
 * Strips ANSI CSI/OSC escape sequences cleanly without regex control-char literals
 * (keeps ESLint no-control-regex clean and handles ConPTY/POSIX PTY stream chunks).
 */
export function stripAnsiEscapes(input: string): string {
  let out = '';
  let i = 0;
  const len = input.length;
  while (i < len) {
    const code = input.charCodeAt(i);
    if (code === 0x1b) {
      const next = i + 1 < len ? input.charCodeAt(i + 1) : 0;
      if (next === 0x5b) {
        // CSI: ESC [ ... final byte 0x40..0x7E
        i += 2;
        while (i < len) {
          const ch = input.charCodeAt(i);
          i += 1;
          if (ch >= 0x40 && ch <= 0x7e) break;
        }
        continue;
      }
      if (next === 0x5d) {
        // OSC: ESC ] ... BEL (0x07) or ST (ESC \)
        i += 2;
        while (i < len) {
          const ch = input.charCodeAt(i);
          if (ch === 0x07) {
            i += 1;
            break;
          }
          if (ch === 0x1b && i + 1 < len && input.charCodeAt(i + 1) === 0x5c) {
            i += 2;
            break;
          }
          i += 1;
        }
        continue;
      }
      i += 2;
      continue;
    }
    out += input[i]!;
    i += 1;
  }
  return out;
}
