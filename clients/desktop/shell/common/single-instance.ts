import fs from 'node:fs';
import path from 'node:path';
import { readJsonFile, type AppLike } from './index.js';

export interface ShellLaunchArgs { readonly dataDir?: string; readonly isolated: boolean; readonly port: number; readonly httpPort: number; readonly ipcPath?: string; readonly deviceId?: string; }
export interface InstanceLockHandle { readonly acquired: boolean; readonly mode: 'app' | 'isolated'; readonly lockPath?: string; release(): void; }

export function parseShellArgs(argv: readonly string[]): ShellLaunchArgs {
  let dataDir: string | undefined, isolated = false, port = 41688, httpPort = 0, ipcPath: string | undefined, deviceId: string | undefined;
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i], next = argv[i + 1];
    if (a === '--isolated') isolated = true;
    else if (a === '--data-dir' && next) { dataDir = path.resolve(next); i++; }
    else if (a.startsWith('--data-dir=')) dataDir = path.resolve(a.slice(11));
    else if (a === '--port' && next) { port = Number(next) || port; i++; }
    else if (a === '--http-port' && next) { httpPort = Number(next) || 0; i++; }
    else if (a === '--ipc' && next) { ipcPath = next; i++; }
    else if (a === '--device-id' && next) { deviceId = next; i++; }
  }
  return { dataDir, isolated: isolated || Boolean(dataDir), port, httpPort, ipcPath, deviceId };
}
function isPidAlive(pid: number): boolean {
  if (!Number.isInteger(pid) || pid <= 0) return false;
  try { process.kill(pid, 0); return true; } catch (err) { return (err as NodeJS.ErrnoException).code === 'EPERM'; }
}
export function acquireSingleInstanceLock(app: AppLike, args: ShellLaunchArgs, onSecondInstance: (argv: string[]) => void): InstanceLockHandle {
  if (args.isolated && args.dataDir) {
    fs.mkdirSync(args.dataDir, { recursive: true, mode: 0o700 });
    const lockPath = path.join(args.dataDir, '.shell.lock');
    const tryCreate = (): number | null => {
      try { const fd = fs.openSync(lockPath, 'wx', 0o600); fs.writeFileSync(fd, JSON.stringify({ pid: process.pid, ts: Date.now() })); return fd; }
      catch (err) { if ((err as NodeJS.ErrnoException).code !== 'EEXIST') throw err; return null; }
    };
    let fd = tryCreate();
    if (fd === null) {
      const raw = readJsonFile<{ pid?: number }>(lockPath);
      if (typeof raw?.pid === 'number' && !isPidAlive(raw.pid)) { try { fs.unlinkSync(lockPath); fd = tryCreate(); } catch { /* active lock */ } }
    }
    if (fd === null) return { acquired: false, mode: 'isolated', lockPath, release() {} };
    let released = false;
    return {
      acquired: true, mode: 'isolated', lockPath,
      release() {
        if (released) return;
        released = true;
        try { fs.closeSync(fd); } catch { /* ignore */ }
        try { fs.unlinkSync(lockPath); } catch { /* ignore */ }
      },
    };
  }
  const ok = app.requestSingleInstanceLock();
  if (ok) app.on('second-instance', (_e: unknown, cmd: unknown) => onSecondInstance(Array.isArray(cmd) ? cmd.map(String) : []));
  return { acquired: ok, mode: 'app', release() {} };
}
