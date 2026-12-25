import 'dart:async';
import 'dart:convert';
import 'dart:io';

import 'package:flutter_riverpod/flutter_riverpod.dart';

/// Current portable client semantic version (aligned with `pubspec.yaml` & `rpc.gen.dart`).
const String botflowAppVersion = '3.0.0';

/// Shared update provider selector (`--dart-define=BOTFLOW_UPDATE_PROVIDER=gitea|github`).
/// Must be explicitly configured (`gitea` or `github`); omitted/empty fails closed.
const String botflowUpdateProvider = String.fromEnvironment(
  'BOTFLOW_UPDATE_PROVIDER',
  defaultValue: '',
);

/// Shared local provider origin (`--dart-define=BOTFLOW_UPDATE_BASE_URL=http://host:port`).
/// Required in `gitea` mode; never hardcoded in source.
const String botflowUpdateBaseUrl = String.fromEnvironment(
  'BOTFLOW_UPDATE_BASE_URL',
  defaultValue: '',
);

/// Shared update repository (`--dart-define=BOTFLOW_UPDATE_REPO=owner/repo`).
const String botflowUpdateRepo = String.fromEnvironment(
  'BOTFLOW_UPDATE_REPO',
  defaultValue: '',
);

/// Legacy open-source GitHub repository override (`--dart-define=BOTFLOW_GITHUB_REPO=owner/repo`).
/// Honored ONLY when `BOTFLOW_UPDATE_PROVIDER=github` is explicitly configured.
const String botflowGithubRepo = String.fromEnvironment(
  'BOTFLOW_GITHUB_REPO',
  defaultValue: 'botflow-ai/botflow',
);

enum AppUpdateStatus {
  idle,
  checking,
  upToDate,
  updateAvailable,
  error,
}

enum AppUpdateProvider {
  github,
  gitea,
}

enum AppUpdateErrorCode {
  none,
  notFound,
  rateLimited,
  loginRequired,
  invalidVersion,
  redirectBlocked,
  config,
  network,
}

class ResolvedUpdateConfig {
  const ResolvedUpdateConfig._({
    required this.valid,
    required this.provider,
    this.apiUri,
    this.trustedOrigin = '',
    this.repo = '',
    this.fallbackUrl = '',
    this.errorMessage = '',
  });

  const ResolvedUpdateConfig.valid({
    required AppUpdateProvider provider,
    required Uri apiUri,
    required String trustedOrigin,
    required String repo,
    required String fallbackUrl,
  }) : this._(
          valid: true,
          provider: provider,
          apiUri: apiUri,
          trustedOrigin: trustedOrigin,
          repo: repo,
          fallbackUrl: fallbackUrl,
        );

  const ResolvedUpdateConfig.invalid({
    required AppUpdateProvider provider,
    required String errorMessage,
  }) : this._(
          valid: false,
          provider: provider,
          errorMessage: errorMessage,
        );

  final bool valid;
  final AppUpdateProvider provider;
  final Uri? apiUri;
  final String trustedOrigin;
  final String repo;
  final String fallbackUrl;
  final String errorMessage;
}

class UpdaterHttpResponse {
  const UpdaterHttpResponse({
    required this.statusCode,
    required this.body,
    this.headers = const <String, String>{},
    this.isRedirect = false,
  });

  final int statusCode;
  final String body;
  final Map<String, String> headers;
  final bool isRedirect;
}

typedef UpdaterHttpGet = Future<UpdaterHttpResponse> Function(
  Uri uri, {
  Map<String, String> headers,
});

class AppUpdateCheckResult {
  const AppUpdateCheckResult({
    required this.status,
    required this.currentVersion,
    this.latestVersion = '',
    this.releaseUrl = '',
    this.notes = '',
    this.errorMessage = '',
    this.provider = AppUpdateProvider.github,
    this.errorCode = AppUpdateErrorCode.none,
  });

  final AppUpdateStatus status;
  final String currentVersion;
  final String latestVersion;
  final String releaseUrl;
  final String notes;
  final String errorMessage;
  final AppUpdateProvider provider;
  final AppUpdateErrorCode errorCode;
}

typedef AppUpdateChecker = Future<AppUpdateCheckResult> Function({
  required String currentVersion,
});

/// Injectable provider reporting the active configured update provider kind.
final Provider<AppUpdateProvider> appUpdateProviderKindProvider =
    Provider<AppUpdateProvider>(
  (Ref ref) => AppUpdater.resolveConfig().provider,
);

/// Injectable provider for UI widgets & unit tests.
final Provider<AppUpdateChecker> appUpdateCheckerProvider =
    Provider<AppUpdateChecker>(
  (Ref ref) => ({required String currentVersion}) =>
      AppUpdater.checkLatestRelease(currentVersion: currentVersion),
);

/// Pure SemVer comparison & configured release-feed (GitHub / local Gitea) checker.
abstract final class AppUpdater {
  static const String _fallbackRepo = 'botflow-ai/botflow';
  static final RegExp _repoPattern =
      RegExp(r'^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$');
  static final RegExp _strictSemverTagRe = RegExp(
    r'^v?(\d+)\.(\d+)\.(\d+)(?:-([0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*))?(?:\+([0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*))?$',
  );
  static final RegExp _controlOrWhitespaceRe = RegExp(r'[\x00-\x20\x7F]');

  static bool _isValidRepo(String raw) {
    final String trimmed = raw.trim();
    if (!_repoPattern.hasMatch(trimmed)) {
      return false;
    }
    final List<String> parts = trimmed.split('/');
    return parts.length == 2 &&
        parts[0] != '.' &&
        parts[0] != '..' &&
        parts[1] != '.' &&
        parts[1] != '..';
  }

  static String normalizeRepo(String raw) {
    final String trimmed = raw.trim();
    if (_isValidRepo(trimmed)) {
      return trimmed;
    }
    return _fallbackRepo;
  }

  static String? _parseStrictOrigin(String rawBaseUrl) {
    final String trimmed = rawBaseUrl.trim();
    if (trimmed.isEmpty || _controlOrWhitespaceRe.hasMatch(trimmed)) {
      return null;
    }
    if (trimmed.contains('?') || trimmed.contains('#')) {
      return null;
    }
    final Uri? uri = Uri.tryParse(trimmed);
    if (uri == null || !uri.hasAuthority || uri.host.isEmpty) {
      return null;
    }
    if (uri.scheme != 'http' && uri.scheme != 'https') {
      return null;
    }
    if (uri.userInfo.isNotEmpty) {
      return null;
    }
    if (uri.path.isNotEmpty && uri.path != '/') {
      return null;
    }
    if (uri.hasQuery || uri.hasFragment) {
      return null;
    }
    final String origin = uri.origin;
    if (origin.isEmpty || origin == 'null') {
      return null;
    }
    return origin;
  }

  /// Resolves & validates provider configuration BEFORE any network I/O.
  /// Fail-closed (`valid == false`) on missing/invalid local provider settings.
  static ResolvedUpdateConfig resolveConfig({
    String provider = botflowUpdateProvider,
    String baseUrl = botflowUpdateBaseUrl,
    String updateRepo = botflowUpdateRepo,
    String legacyGithubRepo = botflowGithubRepo,
    String? callerRepoOverride,
  }) {
    final String rawProv = provider.trim().toLowerCase();
    final String rawBase = baseUrl.trim();
    final String rawRepo = updateRepo.trim();

    if (rawProv.isEmpty) {
      return const ResolvedUpdateConfig.invalid(
        provider: AppUpdateProvider.gitea,
        errorMessage: '更新源配置无效，未指定有效的更新源类型',
      );
    }

    if (rawProv == 'gitea') {
      final String? origin = _parseStrictOrigin(rawBase);
      if (origin == null) {
        return const ResolvedUpdateConfig.invalid(
          provider: AppUpdateProvider.gitea,
          errorMessage: '本地更新源地址配置无效',
        );
      }
      if (!_isValidRepo(rawRepo)) {
        return const ResolvedUpdateConfig.invalid(
          provider: AppUpdateProvider.gitea,
          errorMessage: '本地更新源仓库配置无效',
        );
      }
      return ResolvedUpdateConfig.valid(
        provider: AppUpdateProvider.gitea,
        apiUri: Uri.parse('$origin/api/v1/repos/$rawRepo/releases/latest'),
        trustedOrigin: origin,
        repo: rawRepo,
        fallbackUrl: '$origin/$rawRepo/releases',
      );
    }

    if (rawProv == 'github') {
      return _resolveGithubConfig(
        updateRepo: rawRepo,
        legacyGithubRepo: legacyGithubRepo,
        callerRepoOverride: callerRepoOverride,
      );
    }

    return const ResolvedUpdateConfig.invalid(
      provider: AppUpdateProvider.gitea,
      errorMessage: '不支持的更新源配置',
    );
  }

  static ResolvedUpdateConfig _resolveGithubConfig({
    required String updateRepo,
    required String legacyGithubRepo,
    required String? callerRepoOverride,
  }) {
    final String safeRepo;
    if (callerRepoOverride != null) {
      final String trimmedOverride = callerRepoOverride.trim();
      if (!_isValidRepo(trimmedOverride)) {
        return const ResolvedUpdateConfig.invalid(
          provider: AppUpdateProvider.github,
          errorMessage: '更新源仓库配置无效',
        );
      }
      safeRepo = trimmedOverride;
    } else if (updateRepo.isNotEmpty) {
      if (!_isValidRepo(updateRepo)) {
        return const ResolvedUpdateConfig.invalid(
          provider: AppUpdateProvider.github,
          errorMessage: '更新源仓库配置无效',
        );
      }
      safeRepo = updateRepo;
    } else {
      safeRepo = normalizeRepo(legacyGithubRepo);
    }
    return ResolvedUpdateConfig.valid(
      provider: AppUpdateProvider.github,
      apiUri: Uri.parse('https://api.github.com/repos/$safeRepo/releases/latest'),
      trustedOrigin: 'https://github.com',
      repo: safeRepo,
      fallbackUrl: 'https://github.com/$safeRepo/releases',
    );
  }

  static Uri latestReleaseApiUri({String repo = botflowGithubRepo}) {
    final String safeRepo = normalizeRepo(repo);
    return Uri.parse('https://api.github.com/repos/$safeRepo/releases/latest');
  }

  static String releasesPageUrl({String repo = botflowGithubRepo}) {
    final String safeRepo = normalizeRepo(repo);
    return 'https://github.com/$safeRepo/releases';
  }

  /// Validates a candidate `html_url` strictly against the configured provider
  /// origin and `/${configuredRepo}/` prefix; falls back ONLY to [fallbackUrl].
  static String resolveTrustedReleaseUrl(
    String rawUrl, {
    required String trustedOrigin,
    required String configuredRepo,
    required String fallbackUrl,
  }) {
    final String trimmed = rawUrl.trim();
    if (trimmed.isEmpty || _controlOrWhitespaceRe.hasMatch(trimmed)) {
      return fallbackUrl;
    }
    final Uri? parsed = Uri.tryParse(trimmed);
    if (parsed == null || !parsed.hasAuthority || parsed.host.isEmpty) {
      return fallbackUrl;
    }
    if (parsed.scheme != 'http' && parsed.scheme != 'https') {
      return fallbackUrl;
    }
    if (parsed.userInfo.isNotEmpty) {
      return fallbackUrl;
    }
    if (parsed.origin != trustedOrigin) {
      return fallbackUrl;
    }
    for (final String seg in parsed.path.split('/')) {
      try {
        final String decoded = Uri.decodeComponent(seg);
        if (seg == '..' ||
            decoded == '..' ||
            decoded.contains('/') ||
            decoded.contains('\\')) {
          return fallbackUrl;
        }
      } on ArgumentError {
        return fallbackUrl;
      }
    }
    if (!parsed.path.startsWith('/$configuredRepo/')) {
      return fallbackUrl;
    }
    return parsed.toString();
  }

  static String normalizeVersion(String raw) {
    String s = raw.trim();
    if (s.startsWith('v')) {
      s = s.substring(1);
    }
    final int plusIdx = s.indexOf('+');
    if (plusIdx >= 0) {
      s = s.substring(0, plusIdx);
    }
    return s;
  }

  /// Strict SemVer tag validator (`tag_name` only; rejects non-numeric segments).
  static bool isValidReleaseTag(String raw) {
    final String trimmed = raw.trim();
    final RegExpMatch? match = _strictSemverTagRe.firstMatch(trimmed);
    if (match == null) {
      return false;
    }
    final String? pre = match.group(4);
    if (pre != null) {
      final List<String> ids = pre.split('.');
      if (ids.any((String s) => s.isEmpty)) {
        return false;
      }
    }
    return _ParsedSemver.tryParse(trimmed, requireThreePartCore: true) != null;
  }

  /// Compares two semantic version strings (`a` vs `b`).
  /// Returns `-1` if `a < b`, `0` if equal, `1` if `a > b`.
  static int compareSemver(String a, String b) {
    final _ParsedSemver? pa = _ParsedSemver.tryParse(a);
    final _ParsedSemver? pb = _ParsedSemver.tryParse(b);
    if (pa == null || pb == null) {
      throw FormatException('Invalid SemVer comparison: "$a" vs "$b"');
    }

    final int maxLen =
        pa.core.length > pb.core.length ? pa.core.length : pb.core.length;
    for (int i = 0; i < maxLen; i++) {
      final int va = i < pa.core.length ? pa.core[i] : 0;
      final int vb = i < pb.core.length ? pb.core[i] : 0;
      if (va != vb) {
        return va < vb ? -1 : 1;
      }
    }

    if (pa.prerelease.isEmpty && pb.prerelease.isEmpty) {
      return 0;
    }
    if (pa.prerelease.isEmpty) {
      return 1;
    }
    if (pb.prerelease.isEmpty) {
      return -1;
    }

    final int preLen = pa.prerelease.length > pb.prerelease.length
        ? pa.prerelease.length
        : pb.prerelease.length;
    for (int i = 0; i < preLen; i++) {
      if (i >= pa.prerelease.length) {
        return -1;
      }
      if (i >= pb.prerelease.length) {
        return 1;
      }
      final String sa = pa.prerelease[i];
      final String sb = pb.prerelease[i];
      final int? na = int.tryParse(sa);
      final int? nb = int.tryParse(sb);
      if (na != null && nb != null) {
        if (na != nb) {
          return na < nb ? -1 : 1;
        }
      } else if (na != null) {
        return -1;
      } else if (nb != null) {
        return 1;
      } else {
        final int cmp = sa.compareTo(sb);
        if (cmp != 0) {
          return cmp < 0 ? -1 : 1;
        }
      }
    }
    return 0;
  }

  static String summarizeNotes(String rawBody, {int maxChars = 220}) {
    final List<String> lines = rawBody
        .replaceAll('\r\n', '\n')
        .split('\n')
        .map((String l) => l.trim())
        .where((String l) => l.isNotEmpty)
        .toList();
    if (lines.isEmpty) {
      return '';
    }
    final String joined = lines.take(4).join('\n');
    if (joined.length <= maxChars) {
      return joined;
    }
    return '${joined.substring(0, maxChars - 1).trimRight()}…';
  }

  static String _headerValue(Map<String, String> headers, String lowerName) {
    for (final MapEntry<String, String> entry in headers.entries) {
      if (entry.key.toLowerCase() == lowerName) {
        return entry.value.trim();
      }
    }
    return '';
  }

  static Future<AppUpdateCheckResult> checkLatestRelease({
    required String currentVersion,
    String? repo,
    String provider = botflowUpdateProvider,
    String baseUrl = botflowUpdateBaseUrl,
    String updateRepo = botflowUpdateRepo,
    String legacyGithubRepo = botflowGithubRepo,
    UpdaterHttpGet? httpGet,
    Duration timeout = const Duration(seconds: 8),
  }) async {
    final String cleanCurrent = normalizeVersion(currentVersion);
    final ResolvedUpdateConfig cfg = resolveConfig(
      provider: provider,
      baseUrl: baseUrl,
      updateRepo: updateRepo,
      legacyGithubRepo: legacyGithubRepo,
      callerRepoOverride: repo,
    );
    if (!cfg.valid || cfg.apiUri == null) {
      return AppUpdateCheckResult(
        status: AppUpdateStatus.error,
        currentVersion: cleanCurrent,
        releaseUrl: '',
        errorMessage: cfg.errorMessage,
        provider: cfg.provider,
        errorCode: AppUpdateErrorCode.config,
      );
    }

    final bool isGitea = cfg.provider == AppUpdateProvider.gitea;
    final Uri apiUri = cfg.apiUri!;
    final String fallbackUrl = cfg.fallbackUrl;
    final UpdaterHttpGet fetcher = httpGet ?? _defaultHttpGet(timeout);

    try {
      final UpdaterHttpResponse resp = await fetcher(
        apiUri,
        headers: <String, String>{
          'Accept': isGitea
              ? 'application/json'
              : 'application/vnd.github+json',
          'User-Agent': 'BotFlow-Portable/$cleanCurrent',
        },
      );
      if (resp.isRedirect ||
          (resp.statusCode >= 300 && resp.statusCode < 400)) {
        return AppUpdateCheckResult(
          status: AppUpdateStatus.error,
          currentVersion: cleanCurrent,
          releaseUrl: '',
          errorMessage: '更新源跳转已拦截',
          provider: cfg.provider,
          errorCode: AppUpdateErrorCode.redirectBlocked,
        );
      }
      if (resp.statusCode == 404) {
        return AppUpdateCheckResult(
          status: AppUpdateStatus.error,
          currentVersion: cleanCurrent,
          releaseUrl: fallbackUrl,
          errorMessage: '尚未发布正式版本，请稍后再试',
          provider: cfg.provider,
          errorCode: AppUpdateErrorCode.notFound,
        );
      }
      final String rateRemaining =
          _headerValue(resp.headers, 'x-ratelimit-remaining');
      if (resp.statusCode == 429 ||
          (resp.statusCode == 403 && rateRemaining == '0')) {
        return AppUpdateCheckResult(
          status: AppUpdateStatus.error,
          currentVersion: cleanCurrent,
          releaseUrl: fallbackUrl,
          errorMessage: isGitea
              ? '本地版本源请求频率受限，请稍后再试'
              : 'GitHub 接口请求频率受限，请稍后再试',
          provider: cfg.provider,
          errorCode: AppUpdateErrorCode.rateLimited,
        );
      }
      if (resp.statusCode == 401 || resp.statusCode == 403) {
        return AppUpdateCheckResult(
          status: AppUpdateStatus.error,
          currentVersion: cleanCurrent,
          releaseUrl: fallbackUrl,
          errorMessage: isGitea
              ? '需要登录本地版本源，请前往浏览器查看'
              : '需要登录版本源，请前往浏览器查看',
          provider: cfg.provider,
          errorCode: AppUpdateErrorCode.loginRequired,
        );
      }
      if (resp.statusCode < 200 || resp.statusCode >= 300) {
        return AppUpdateCheckResult(
          status: AppUpdateStatus.error,
          currentVersion: cleanCurrent,
          releaseUrl: fallbackUrl,
          errorMessage: '检查更新失败（HTTP ${resp.statusCode}）',
          provider: cfg.provider,
          errorCode: AppUpdateErrorCode.network,
        );
      }

      final Object? decoded = jsonDecode(resp.body);
      if (decoded is! Map<Object?, Object?>) {
        return AppUpdateCheckResult(
          status: AppUpdateStatus.error,
          currentVersion: cleanCurrent,
          releaseUrl: fallbackUrl,
          errorMessage: '解析版本信息失败',
          provider: cfg.provider,
          errorCode: AppUpdateErrorCode.invalidVersion,
        );
      }

      final Object? rawTagObj = decoded['tag_name'];
      final String rawTag = rawTagObj is String ? rawTagObj.trim() : '';
      if (!isValidReleaseTag(rawTag) ||
          _ParsedSemver.tryParse(cleanCurrent) == null) {
        return AppUpdateCheckResult(
          status: AppUpdateStatus.error,
          currentVersion: cleanCurrent,
          releaseUrl: fallbackUrl,
          errorMessage: '未获取到有效版本号',
          provider: cfg.provider,
          errorCode: AppUpdateErrorCode.invalidVersion,
        );
      }
      final String latest = normalizeVersion(rawTag);

      final String rawUrl = (decoded['html_url'] ?? '').toString().trim();
      final String releaseUrl = resolveTrustedReleaseUrl(
        rawUrl,
        trustedOrigin: cfg.trustedOrigin,
        configuredRepo: cfg.repo,
        fallbackUrl: fallbackUrl,
      );
      final String notes = summarizeNotes((decoded['body'] ?? '').toString());
      final int cmp = compareSemver(latest, cleanCurrent);

      if (cmp > 0) {
        return AppUpdateCheckResult(
          status: AppUpdateStatus.updateAvailable,
          currentVersion: cleanCurrent,
          latestVersion: latest,
          releaseUrl: releaseUrl,
          notes: notes,
          provider: cfg.provider,
        );
      }
      return AppUpdateCheckResult(
        status: AppUpdateStatus.upToDate,
        currentVersion: cleanCurrent,
        latestVersion: latest,
        releaseUrl: releaseUrl,
        notes: notes,
        provider: cfg.provider,
      );
    } on FormatException {
      return AppUpdateCheckResult(
        status: AppUpdateStatus.error,
        currentVersion: cleanCurrent,
        releaseUrl: fallbackUrl,
        errorMessage: '解析版本信息失败',
        provider: cfg.provider,
        errorCode: AppUpdateErrorCode.invalidVersion,
      );
    } on TimeoutException {
      return AppUpdateCheckResult(
        status: AppUpdateStatus.error,
        currentVersion: cleanCurrent,
        releaseUrl: fallbackUrl,
        errorMessage: '检查更新超时，网络不可达，请稍后重试',
        provider: cfg.provider,
        errorCode: AppUpdateErrorCode.network,
      );
    } on Object {
      return AppUpdateCheckResult(
        status: AppUpdateStatus.error,
        currentVersion: cleanCurrent,
        releaseUrl: fallbackUrl,
        errorMessage: isGitea
            ? '无法连接本地版本源，请稍后重试'
            : '网络不可达，无法连接到 GitHub Releases',
        provider: cfg.provider,
        errorCode: AppUpdateErrorCode.network,
      );
    }
  }

  static UpdaterHttpGet _defaultHttpGet(Duration timeout) {
    return (
      Uri uri, {
      Map<String, String> headers = const <String, String>{},
    }) async {
      final HttpClient client = HttpClient()
        ..connectionTimeout = timeout
        ..authenticate = null;
      try {
        final HttpClientRequest req =
            await client.getUrl(uri).timeout(timeout);
        req
          ..followRedirects = false
          ..maxRedirects = 0;
        req.cookies.clear();
        headers.forEach(req.headers.set);
        req.headers.removeAll(HttpHeaders.authorizationHeader);
        req.headers.removeAll(HttpHeaders.cookieHeader);
        final HttpClientResponse res = await req.close().timeout(timeout);
        final Map<String, String> respHeaders = <String, String>{};
        res.headers.forEach((String name, List<String> values) {
          if (values.isNotEmpty) {
            respHeaders[name.toLowerCase()] = values.join(', ').trim();
          }
        });
        if (res.isRedirect ||
            (res.statusCode >= 300 && res.statusCode < 400)) {
          await res.drain<void>().timeout(timeout);
          return UpdaterHttpResponse(
            statusCode: res.statusCode,
            body: '',
            headers: respHeaders,
            isRedirect: true,
          );
        }
        final String body =
            await res.transform(utf8.decoder).join().timeout(timeout);
        return UpdaterHttpResponse(
          statusCode: res.statusCode,
          body: body,
          headers: respHeaders,
          isRedirect: false,
        );
      } finally {
        client.close(force: true);
      }
    };
  }
}

class _ParsedSemver {
  const _ParsedSemver(this.core, this.prerelease);

  final List<int> core;
  final List<String> prerelease;

  static const int _maxSegment = 2147483647;
  static final RegExp _digitsOnlyRe = RegExp(r'^\d+$');

  static _ParsedSemver? tryParse(
    String raw, {
    bool requireThreePartCore = false,
  }) {
    final String clean = AppUpdater.normalizeVersion(raw);
    if (clean.isEmpty) {
      return null;
    }
    final int dashIdx = clean.indexOf('-');
    final String corePart = dashIdx >= 0 ? clean.substring(0, dashIdx) : clean;
    final String prePart = dashIdx >= 0 ? clean.substring(dashIdx + 1) : '';
    final List<String> segments = corePart.split('.');
    if (requireThreePartCore && segments.length != 3) {
      return null;
    }
    if (segments.isEmpty || segments.length > 3) {
      return null;
    }
    final List<int> nums = <int>[];
    for (final String seg in segments) {
      if (!_digitsOnlyRe.hasMatch(seg)) {
        return null;
      }
      final int? parsed = int.tryParse(seg);
      if (parsed == null || parsed < 0 || parsed > _maxSegment) {
        return null;
      }
      nums.add(parsed);
    }
    while (nums.length < 3) {
      nums.add(0);
    }
    if (dashIdx >= 0 && prePart.isEmpty) {
      return null;
    }
    final List<String> pre = prePart.isEmpty ? const <String>[] : prePart.split('.');
    if (pre.any((String s) => s.isEmpty)) {
      return null;
    }
    return _ParsedSemver(nums, pre);
  }
}
