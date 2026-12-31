export type BrandId =
  | 'agy' | 'codex' | 'claude' | 'gemini' | 'opencode' | 'deepseek' | 'qwen' | 'kimi'
  | 'glm' | 'minimax' | 'doubao' | 'grok' | 'llama' | 'mistral' | 'generic';

const HARNESS_ALIASES: Readonly<Record<string, BrandId>> = {
  agy: 'agy', antigravity: 'agy', codex: 'codex', openai: 'codex', claude: 'claude', anthropic: 'claude',
  gemini: 'gemini', google: 'gemini', opencode: 'opencode', deepseek: 'deepseek',
  qwen: 'qwen', dashscope: 'qwen', tongyi: 'qwen', kimi: 'kimi', moonshot: 'kimi',
  glm: 'glm', zhipu: 'glm', zhipuai: 'glm', chatglm: 'glm', minimax: 'minimax', abab: 'minimax',
  doubao: 'doubao', seed: 'doubao', bytedance: 'doubao', volcengine: 'doubao',
  grok: 'grok', xai: 'grok', llama: 'llama', meta: 'llama',
  mistral: 'mistral', mixtral: 'mistral', codestral: 'mistral', generic: 'generic',
};

const FAMILY_MATCHERS: readonly (readonly [RegExp, BrandId])[] = [
  [/(?:^|[^a-z])(?:gemini|gemma|imagen|veo|neon|helium|carbon|hydrogen|argon)(?:[^a-z]|$)/i, 'gemini'],
  [/(?:^|[^a-z])(?:claude|opus|sonnet|haiku)/i, 'claude'],
  [/(?:^|[^a-z])(?:gpt|codex|openai)|\bo[134](?:-|\b)/i, 'codex'],
  [/(?:^|[^a-z])deepseek/i, 'deepseek'],
  [/(?:^|[^a-z])(?:qwen|qwq|tongyi)/i, 'qwen'],
  [/(?:^|[^a-z])(?:kimi|moonshot)/i, 'kimi'],
  [/(?:^|[^a-z])(?:glm|chatglm|zhipu)/i, 'glm'],
  [/(?:^|[^a-z])(?:minimax|abab)/i, 'minimax'],
  [/(?:^|[^a-z])(?:doubao|bytedance|volcengine|seed(?:-[0-9]|[^a-z]|$))/i, 'doubao'],
  [/(?:^|[^a-z])(?:grok|xai)/i, 'grok'],
  [/(?:^|[^a-z])(?:llama|meta-llama|codellama)/i, 'llama'],
  [/(?:^|[^a-z])(?:mistral|mixtral|codestral|pixtral|ministral)/i, 'mistral'],
  [/(?:^|[^a-z])opencode/i, 'opencode'],
  [/(?:^|[^a-z])(?:agy|antigravity)(?:[^a-z]|$)/i, 'agy'],
];

export const normalizeHarnessBrand = (vendor?: string | null): BrandId =>
  HARNESS_ALIASES[(vendor ?? '').trim().toLowerCase()] ?? 'generic';

export function resolveModelFamilyBrand(modelId?: string | null, label?: string | null, fallbackVendor?: string | null): BrandId {
  const haystack = `${(modelId ?? '').trim()} ${(label ?? '').trim()}`.trim();
  for (const [re, brand] of FAMILY_MATCHERS) {
    if (haystack && re.test(haystack)) return brand;
  }
  return fallbackVendor?.trim() ? normalizeHarnessBrand(fallbackVendor) : 'generic';
}
