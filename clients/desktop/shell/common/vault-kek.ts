import { randomBytes } from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';

export const VAULT_KEK_FILE_NAME = 'vault-kek.enc';
export const VAULT_KEK_HEX_RE = /^[0-9a-f]{64}$/i;

export interface SafeStorageLike {
  isEncryptionAvailable(): boolean;
  encryptString(plainText: string): Buffer;
  decryptString(encrypted: Buffer): string;
}

export interface ResolveVaultKekOptions {
  readonly userDataDir: string;
  readonly safeStorage?: SafeStorageLike | null;
}

export function normalizeVaultKekHex(raw: string | null | undefined): string | null {
  if (typeof raw !== 'string') return null;
  const trimmed = raw.trim();
  return VAULT_KEK_HEX_RE.test(trimmed) ? trimmed.toLowerCase() : null;
}

export function resolveOrCreateVaultKekHex(opts: ResolveVaultKekOptions): string | null {
  const { userDataDir, safeStorage } = opts;
  if (!userDataDir || !safeStorage) return null;
  try {
    if (!safeStorage.isEncryptionAvailable()) return null;
  } catch {
    return null;
  }
  const filePath = path.join(userDataDir, VAULT_KEK_FILE_NAME);
  if (fs.existsSync(filePath)) {
    try {
      const buf = fs.readFileSync(filePath);
      return normalizeVaultKekHex(safeStorage.decryptString(buf));
    } catch {
      return null;
    }
  }
  let tmpPath = '';
  try {
    const hex = randomBytes(32).toString('hex');
    const encrypted = safeStorage.encryptString(hex);
    if (!Buffer.isBuffer(encrypted) || encrypted.byteLength === 0) return null;
    fs.mkdirSync(userDataDir, { recursive: true });
    tmpPath = `${filePath}.${process.pid}.${randomBytes(4).toString('hex')}.tmp`;
    fs.writeFileSync(tmpPath, encrypted, { mode: 0o600 });
    try { fs.chmodSync(tmpPath, 0o600); } catch { /* ignore on win32 */ }
    fs.renameSync(tmpPath, filePath);
    return hex;
  } catch {
    try { if (tmpPath && fs.existsSync(tmpPath)) fs.unlinkSync(tmpPath); } catch { /* ignore */ }
    return null;
  }
}
