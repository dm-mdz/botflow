import { registerRpcLocaleProvider } from '../../rpc/rpc_diag_hooks';
import { prefsStore, type PrefLanguage } from '../../bindings/prefs.svelte';
import { ZH_TO_EN } from './i18n_dict';

export type { PrefLanguage };

export function isEn(): boolean {
  return prefsStore.lang === 'en-US';
}

export function t(zh: string, enOrParams?: string | Record<string, string | number>): string {
  const template =
    prefsStore.lang !== 'en-US'
      ? zh
      : typeof enOrParams === 'string'
        ? enOrParams
        : (ZH_TO_EN[zh] ?? zh);
  if (enOrParams && typeof enOrParams === 'object') {
    return template.replace(/\{(\w+)\}/g, (_, k: string) =>
      k in enOrParams ? String(enOrParams[k]) : `{${k}}`,
    );
  }
  return template;
}

export function toggleLanguage(): void {
  const next: PrefLanguage = prefsStore.lang === 'zh-CN' ? 'en-US' : 'zh-CN';
  prefsStore.setLang(next);
}

registerRpcLocaleProvider(isEn);
