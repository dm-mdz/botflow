import 'dart:async';
import 'dart:convert';
import 'dart:io';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_drawer.dart';
import 'package:botflow_portable/layouts/phone/phone_settings_page.dart';
import 'package:botflow_portable/plat/external_url_channel.dart';
import 'package:botflow_portable/shared/services/app_updater.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/widgets/app_version_update_card.dart';

import 'support/test_fixtures.dart';

class _SpyExternalUrlChannel extends ExternalUrlChannel {
  final List<String> opened = <String>[];
  bool result = true;

  @override
  Future<bool> openUrl(String url) async {
    opened.add(url);
    return result;
  }
}

class _PassThroughHttpOverrides extends HttpOverrides {}

void main() {
  group('BF-305: AppUpdater pure semver & GitHub Releases client', () {
    test('compareSemver handles v-prefix, missing patch, prerelease, build meta', () {
      expect(AppUpdater.compareSemver('3.0.0', 'v3.0.0'), equals(0));
      expect(AppUpdater.compareSemver('3.0.0+1', '3.0.0'), equals(0));
      expect(AppUpdater.compareSemver('3.1', '3.1.0'), equals(0));
      expect(AppUpdater.compareSemver('3.1.0', '3.0.0'), equals(1));
      expect(AppUpdater.compareSemver('3.0.1', '3.0.0'), equals(1));
      expect(AppUpdater.compareSemver('3.10.0', '3.2.0'), equals(1));
      expect(AppUpdater.compareSemver('2.9.9', '3.0.0'), equals(-1));
      expect(AppUpdater.compareSemver('3.0.0-beta.1', '3.0.0'), equals(-1));
      expect(AppUpdater.compareSemver('3.0.0', '3.0.0-rc.2'), equals(1));
      expect(
        AppUpdater.compareSemver('3.0.0-beta.2', '3.0.0-beta.10'),
        equals(-1),
      );
    });

    test('latestReleaseApiUri & releasesPageUrl only target public GitHub', () {
      expect(
        AppUpdater.latestReleaseApiUri(repo: 'botflow-ai/botflow').toString(),
        equals('https://api.github.com/repos/botflow-ai/botflow/releases/latest'),
      );
      expect(
        AppUpdater.releasesPageUrl(repo: 'botflow-ai/botflow'),
        equals('https://github.com/botflow-ai/botflow/releases'),
      );
      // Rejects invalid/private URL injection and falls back to public repo.
      expect(
        AppUpdater.latestReleaseApiUri(repo: 'http://198.51.100.2/priv').toString(),
        equals('https://api.github.com/repos/botflow-ai/botflow/releases/latest'),
      );
    });

    test('checkLatestRelease returns updateAvailable, upToDate, and error states', () async {
      // 1. updateAvailable (explicit provider: 'github')
      Uri? requestedUri;
      final AppUpdateCheckResult available = await AppUpdater.checkLatestRelease(
        currentVersion: '3.0.0',
        provider: 'github',
        repo: 'botflow-ai/botflow',
        httpGet: (Uri uri, {Map<String, String> headers = const <String, String>{}}) async {
          requestedUri = uri;
          return UpdaterHttpResponse(
            statusCode: 200,
            body: jsonEncode(<String, Object?>{
              'tag_name': 'v3.2.0',
              'html_url': 'https://github.com/botflow-ai/botflow/releases/tag/v3.2.0',
              'body': '- 修复流式稳定性\n- 优化平板布局',
            }),
          );
        },
      );
      expect(
        requestedUri.toString(),
        equals('https://api.github.com/repos/botflow-ai/botflow/releases/latest'),
      );
      expect(available.status, equals(AppUpdateStatus.updateAvailable));
      expect(available.latestVersion, equals('3.2.0'));
      expect(
        available.releaseUrl,
        equals('https://github.com/botflow-ai/botflow/releases/tag/v3.2.0'),
      );
      expect(available.notes, contains('修复流式稳定性'));

      // 2. upToDate
      final AppUpdateCheckResult upToDate = await AppUpdater.checkLatestRelease(
        currentVersion: '3.0.0',
        provider: 'github',
        httpGet: (Uri uri, {Map<String, String> headers = const <String, String>{}}) async {
          return UpdaterHttpResponse(
            statusCode: 200,
            body: jsonEncode(<String, Object?>{
              'tag_name': 'v3.0.0',
              'html_url': 'https://github.com/botflow-ai/botflow/releases/tag/v3.0.0',
            }),
          );
        },
      );
      expect(upToDate.status, equals(AppUpdateStatus.upToDate));
      expect(upToDate.latestVersion, equals('3.0.0'));

      // 3. HTTP 403 with x-ratelimit-remaining: 0 -> rate-limit error
      final AppUpdateCheckResult rateLimited = await AppUpdater.checkLatestRelease(
        currentVersion: '3.0.0',
        provider: 'github',
        httpGet: (Uri uri, {Map<String, String> headers = const <String, String>{}}) async {
          return const UpdaterHttpResponse(
            statusCode: 403,
            body: '{}',
            headers: <String, String>{'x-ratelimit-remaining': '0'},
          );
        },
      );
      expect(rateLimited.status, equals(AppUpdateStatus.error));
      expect(rateLimited.errorCode, equals(AppUpdateErrorCode.rateLimited));
      expect(rateLimited.errorMessage, contains('受限'));

      // 4. Network exception
      final AppUpdateCheckResult netErr = await AppUpdater.checkLatestRelease(
        currentVersion: '3.0.0',
        provider: 'github',
        httpGet: (Uri uri, {Map<String, String> headers = const <String, String>{}}) async {
          throw Exception('SocketException: Network unreachable');
        },
      );
      expect(netErr.status, equals(AppUpdateStatus.error));
      expect(netErr.errorMessage, contains('网络不可达'));
    });
  });

  group('BF-305 & BF-346: AppVersionUpdateCard widget interactions', () {
    testWidgets(
      'displays BotFlow v3.0.0 + refresh icon button with tooltip (spinning while checking) and renders upToDate / updateAvailable / error states',
      (WidgetTester tester) async {
        String? copiedClipboard;
        tester.binding.defaultBinaryMessenger.setMockMethodCallHandler(
          SystemChannels.platform,
          (MethodCall call) async {
            if (call.method == 'Clipboard.setData') {
              copiedClipboard =
                  (call.arguments as Map<Object?, Object?>)['text']?.toString();
            }
            return null;
          },
        );
        addTearDown(() {
          tester.binding.defaultBinaryMessenger.setMockMethodCallHandler(
            SystemChannels.platform,
            null,
          );
        });

        AppUpdateCheckResult nextResult = const AppUpdateCheckResult(
          status: AppUpdateStatus.upToDate,
          currentVersion: '3.0.0',
          latestVersion: '3.0.0',
          releaseUrl: 'https://github.com/botflow-ai/botflow/releases',
        );

        await tester.pumpWidget(
          ProviderScope(
            overrides: buildTestFixtureOverrides(
              extra: <Override>[
                appUpdateCheckerProvider.overrideWithValue(
                  ({required String currentVersion}) async => nextResult,
                ),
              ],
            ),
            child: const MaterialApp(
              home: Scaffold(body: AppVersionUpdateCard()),
            ),
          ),
        );

        expect(find.byKey(const Key('app_version_update_card')), findsOneWidget);
        expect(find.text('BotFlow v3.0.0'), findsOneWidget);
        expect(find.byKey(const Key('check_update_btn')), findsOneWidget);
        // BF-346: refresh icon button with Tooltip instead of text button label.
        expect(find.text('检查更新'), findsNothing);
        expect(find.byTooltip('检查更新'), findsOneWidget);

        // 1. Tap -> upToDate
        await tester.tap(find.byKey(const Key('check_update_btn')));
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('update_status_up_to_date')), findsOneWidget);
        expect(find.textContaining('已是最新版本'), findsOneWidget);

        // 2. Tap -> updateAvailable with notes + copy/open actions
        nextResult = const AppUpdateCheckResult(
          status: AppUpdateStatus.updateAvailable,
          currentVersion: '3.0.0',
          latestVersion: '3.2.0',
          releaseUrl: 'https://github.com/botflow-ai/botflow/releases/tag/v3.2.0',
          notes: '新增 GitHub Releases 检查更新与便携端性能提升',
        );
        await tester.tap(find.byKey(const Key('check_update_btn')));
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('update_status_available')), findsOneWidget);
        expect(find.text('发现新版本 v3.2.0'), findsOneWidget);
        expect(find.byKey(const Key('update_release_notes')), findsOneWidget);
        expect(find.byKey(const Key('update_open_release_btn')), findsOneWidget);
        expect(find.byKey(const Key('update_copy_release_btn')), findsOneWidget);

        await tester.tap(find.byKey(const Key('update_copy_release_btn')));
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('update_action_hint')), findsOneWidget);
        expect(
          copiedClipboard,
          equals('https://github.com/botflow-ai/botflow/releases/tag/v3.2.0'),
        );

        // 3. Tap -> error
        nextResult = const AppUpdateCheckResult(
          status: AppUpdateStatus.error,
          currentVersion: '3.0.0',
          errorMessage: '网络不可达，无法连接到 GitHub Releases',
        );
        await tester.tap(find.byKey(const Key('check_update_btn')));
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('update_status_error')), findsOneWidget);
        expect(find.textContaining('网络不可达'), findsOneWidget);
      },
    );

    testWidgets(
      'BF-346: refresh icon rotates smoothly while update check is in flight and stops when complete',
      (WidgetTester tester) async {
        final Completer<AppUpdateCheckResult> completer =
            Completer<AppUpdateCheckResult>();
        await tester.pumpWidget(
          ProviderScope(
            overrides: buildTestFixtureOverrides(
              extra: <Override>[
                appUpdateCheckerProvider.overrideWithValue(
                  ({required String currentVersion}) => completer.future,
                ),
              ],
            ),
            child: const MaterialApp(
              home: Scaffold(body: AppVersionUpdateCard()),
            ),
          ),
        );

        await tester.tap(find.byKey(const Key('check_update_btn')));
        await tester.pump();
        expect(find.byTooltip('正在检查更新…'), findsOneWidget);

        completer.complete(
          const AppUpdateCheckResult(
            status: AppUpdateStatus.upToDate,
            currentVersion: '3.0.0',
            latestVersion: '3.0.0',
          ),
        );
        await tester.pumpAndSettle();
        expect(find.byTooltip('检查更新'), findsOneWidget);
        expect(find.byKey(const Key('update_status_up_to_date')), findsOneWidget);
      },
    );
  });

  group('BF-720 Phone (Android + iPhone) Local Gitea Update Adapter (TC-UPD-M01..M06)', () {
    const String testGiteaOrigin = 'http://198.51.100.7:3000';
    const String testGiteaRepo = 'example-org/botflow';

    test('TC-UPD-M01: gitea config targets local API, ignores caller repo, validates trusted html_url & rejects cross-origin/GitHub html_url', () async {
      Uri? requestedUri;
      Map<String, String>? sentHeaders;
      final AppUpdateCheckResult okRes = await AppUpdater.checkLatestRelease(
        currentVersion: '3.0.0',
        provider: 'gitea',
        baseUrl: testGiteaOrigin,
        updateRepo: testGiteaRepo,
        repo: 'evil-org/other-repo',
        httpGet: (Uri uri, {Map<String, String> headers = const <String, String>{}}) async {
          requestedUri = uri;
          sentHeaders = headers;
          return UpdaterHttpResponse(
            statusCode: 200,
            body: jsonEncode(<String, Object?>{
              'tag_name': 'v3.0.1',
              'html_url': '$testGiteaOrigin/$testGiteaRepo/releases/tag/v3.0.1',
              'body': 'Local Gitea release',
            }),
          );
        },
      );
      expect(
        requestedUri.toString(),
        equals('$testGiteaOrigin/api/v1/repos/$testGiteaRepo/releases/latest'),
      );
      expect(sentHeaders?['Accept'], equals('application/json'));
      expect(sentHeaders?.containsKey('Authorization'), isFalse);
      expect(sentHeaders?.containsKey('Cookie'), isFalse);
      expect(okRes.provider, equals(AppUpdateProvider.gitea));
      expect(okRes.status, equals(AppUpdateStatus.updateAvailable));
      expect(okRes.latestVersion, equals('3.0.1'));
      expect(
        okRes.releaseUrl,
        equals('$testGiteaOrigin/$testGiteaRepo/releases/tag/v3.0.1'),
      );

      // Cross-origin / GitHub / traversal html_url must fall back ONLY to trusted local releases page.
      for (final String untrustedUrl in <String>[
        'https://github.com/botflow-ai/botflow/releases/tag/v3.0.1',
        'https://evil.example/$testGiteaRepo/releases/tag/v3.0.1',
        '$testGiteaOrigin/other_org/other_repo/releases/tag/v3.0.1',
        '$testGiteaOrigin/$testGiteaRepo/../other/releases',
        '$testGiteaOrigin/$testGiteaRepo/%2e%2e/other/releases',
        'http://user:pass@198.51.100.7:3000/$testGiteaRepo/releases/tag/v3.0.1',
      ]) {
        final AppUpdateCheckResult res = await AppUpdater.checkLatestRelease(
          currentVersion: '3.0.0',
          provider: 'gitea',
          baseUrl: testGiteaOrigin,
          updateRepo: testGiteaRepo,
          httpGet: (Uri uri, {Map<String, String> headers = const <String, String>{}}) async {
            return UpdaterHttpResponse(
              statusCode: 200,
              body: jsonEncode(<String, Object?>{
                'tag_name': 'v3.0.1',
                'html_url': untrustedUrl,
              }),
            );
          },
        );
        expect(
          res.releaseUrl,
          equals('$testGiteaOrigin/$testGiteaRepo/releases'),
          reason: 'Untrusted html_url "$untrustedUrl" must fall back to trusted local URL',
        );
      }
    });

    test('TC-UPD-M02: fail-closed pre-I/O config validation (0 HTTP calls) & real loopback 3xx pre-follow redirect rejection', () async {
      int httpCalls = 0;
      Future<UpdaterHttpResponse> failIfCalled(
        Uri uri, {
        Map<String, String> headers = const <String, String>{},
      }) async {
        httpCalls += 1;
        return const UpdaterHttpResponse(statusCode: 200, body: '{}');
      }

      final List<({String provider, String baseUrl, String repo})> invalidConfigs =
          <({String provider, String baseUrl, String repo})>[
        (provider: '', baseUrl: '', repo: ''),
        (provider: '', baseUrl: '', repo: testGiteaRepo),
        (provider: '', baseUrl: '', repo: 'botflow-ai/botflow'),
        (provider: '', baseUrl: testGiteaOrigin, repo: ''),
        (provider: '', baseUrl: testGiteaOrigin, repo: testGiteaRepo),
        (provider: 'gitlab', baseUrl: testGiteaOrigin, repo: testGiteaRepo),
        (provider: 'gitea', baseUrl: '', repo: testGiteaRepo),
        (provider: 'gitea', baseUrl: 'ftp://198.51.100.7:3000', repo: testGiteaRepo),
        (provider: 'gitea', baseUrl: '$testGiteaOrigin/subpath', repo: testGiteaRepo),
        (provider: 'gitea', baseUrl: '$testGiteaOrigin?foo=1', repo: testGiteaRepo),
        (provider: 'gitea', baseUrl: '$testGiteaOrigin#frag', repo: testGiteaRepo),
        (provider: 'gitea', baseUrl: 'http://u:p@198.51.100.7:3000', repo: testGiteaRepo),
        (provider: 'gitea', baseUrl: testGiteaOrigin, repo: ''),
        (provider: 'gitea', baseUrl: testGiteaOrigin, repo: '../evil'),
        (provider: 'gitea', baseUrl: testGiteaOrigin, repo: 'only-one-segment'),
        (provider: 'github', baseUrl: '', repo: '../evil'),
      ];

      for (final ({String provider, String baseUrl, String repo}) cfg in invalidConfigs) {
        final AppUpdateCheckResult res = await AppUpdater.checkLatestRelease(
          currentVersion: '3.0.0',
          provider: cfg.provider,
          baseUrl: cfg.baseUrl,
          updateRepo: cfg.repo,
          httpGet: failIfCalled,
        );
        expect(res.status, equals(AppUpdateStatus.error));
        expect(res.errorCode, equals(AppUpdateErrorCode.config));
        expect(res.releaseUrl, isEmpty);
      }
      // Unconfigured compile-time defaults (with or without caller repo) must fail closed.
      final AppUpdateCheckResult unconfiguredRes = await AppUpdater.checkLatestRelease(
        currentVersion: '3.0.0',
        repo: 'botflow-ai/botflow',
        httpGet: failIfCalled,
      );
      expect(unconfiguredRes.status, equals(AppUpdateStatus.error));
      expect(unconfiguredRes.errorCode, equals(AppUpdateErrorCode.config));
      expect(unconfiguredRes.releaseUrl, isEmpty);
      expect(httpCalls, equals(0));

      // Real loopback HttpServer: verify _defaultHttpGet sets followRedirects=false/maxRedirects=0
      // and rejects HTTP 302 BEFORE following (exact 1 hit, 0 second requests, 0 auth/cookies).
      final HttpServer server =
          await HttpServer.bind(InternetAddress.loopbackIPv4, 0);
      addTearDown(() => server.close(force: true));
      final List<String> seenPaths = <String>[];
      String? seenAuth;
      String? seenCookie;
      server.listen((HttpRequest req) {
        seenPaths.add(req.uri.path);
        seenAuth = req.headers.value(HttpHeaders.authorizationHeader);
        seenCookie = req.headers.value(HttpHeaders.cookieHeader);
        req.response.statusCode = HttpStatus.found;
        req.response.headers.set(
          HttpHeaders.locationHeader,
          'http://127.0.0.1:${server.port}/should-never-be-followed',
        );
        unawaited(req.response.close());
      });

      final AppUpdateCheckResult redirectRes =
          await HttpOverrides.runWithHttpOverrides<Future<AppUpdateCheckResult>>(
        () => AppUpdater.checkLatestRelease(
          currentVersion: '3.0.0',
          provider: 'gitea',
          baseUrl: 'http://127.0.0.1:${server.port}',
          updateRepo: testGiteaRepo,
        ),
        _PassThroughHttpOverrides(),
      );
      expect(redirectRes.status, equals(AppUpdateStatus.error));
      expect(redirectRes.errorCode, equals(AppUpdateErrorCode.redirectBlocked));
      expect(redirectRes.releaseUrl, isEmpty);
      expect(
        seenPaths,
        equals(<String>['/api/v1/repos/$testGiteaRepo/releases/latest']),
      );
      expect(seenAuth, isNull);
      expect(seenCookie, isNull);
    });

    test('TC-UPD-M03: strict tag_name-only SemVer parsing (rejects name-only & malformed tags, +build equality)', () async {
      // Name-only payload without tag_name -> invalidVersion (never fall back to decoded['name']).
      final AppUpdateCheckResult nameOnly = await AppUpdater.checkLatestRelease(
        currentVersion: '3.0.0',
        provider: 'gitea',
        baseUrl: testGiteaOrigin,
        updateRepo: testGiteaRepo,
        httpGet: (Uri uri, {Map<String, String> headers = const <String, String>{}}) async {
          return UpdaterHttpResponse(
            statusCode: 200,
            body: jsonEncode(<String, Object?>{'name': 'v3.0.1'}),
          );
        },
      );
      expect(nameOnly.status, equals(AppUpdateStatus.error));
      expect(nameOnly.errorCode, equals(AppUpdateErrorCode.invalidVersion));

      // Non-numeric / uppercase-V / empty-prerelease malformed tag_name -> invalidVersion.
      for (final String badTag in <String>[
        'abc',
        '3.0.x',
        'v3.a.0',
        '3.0',
        'V3.0.1',
        'V1.0.0',
        'v 3.0.1',
        '1.0.0-',
        '1.0.0-a..b',
        '1.0.0-alpha..1',
        '1.0.0-.alpha',
        '1.0.0-alpha.',
        '1.0.0+',
        'v9223372036854775808.0.0',
        'v2147483648.0.0',
        'v0.2147483648.0',
        'v0.0.2147483648',
      ]) {
        expect(AppUpdater.isValidReleaseTag(badTag), isFalse, reason: badTag);
        final AppUpdateCheckResult badRes = await AppUpdater.checkLatestRelease(
          currentVersion: '3.0.0',
          provider: 'gitea',
          baseUrl: testGiteaOrigin,
          updateRepo: testGiteaRepo,
          httpGet: (Uri uri, {Map<String, String> headers = const <String, String>{}}) async {
            return UpdaterHttpResponse(
              statusCode: 200,
              body: jsonEncode(<String, Object?>{'tag_name': badTag}),
            );
          },
        );
        expect(badRes.status, equals(AppUpdateStatus.error), reason: badTag);
        expect(badRes.errorCode, equals(AppUpdateErrorCode.invalidVersion), reason: badTag);
      }
      for (final String badCmp in <String>[
        'abc', 'V3.0.1', '1.0.0-', '1.0.0-a..b', '1.0.0-.alpha', 'v2147483648.0.0',
      ]) {
        expect(() => AppUpdater.compareSemver(badCmp, '3.0.0'), throwsFormatException);
      }
      expect(AppUpdater.isValidReleaseTag('v3.0.1-rc.1+build.42'), isTrue);
      expect(AppUpdater.isValidReleaseTag('v2147483647.0.0'), isTrue);

      // +build metadata equality: v3.0.0+51163d05 vs 3.0.0 -> upToDate.
      final AppUpdateCheckResult buildMetaEq = await AppUpdater.checkLatestRelease(
        currentVersion: '3.0.0',
        provider: 'gitea',
        baseUrl: testGiteaOrigin,
        updateRepo: testGiteaRepo,
        httpGet: (Uri uri, {Map<String, String> headers = const <String, String>{}}) async {
          return UpdaterHttpResponse(
            statusCode: 200,
            body: jsonEncode(<String, Object?>{
              'tag_name': 'v3.0.0+51163d05',
              'html_url': '$testGiteaOrigin/$testGiteaRepo/releases/tag/v3.0.0+51163d05',
            }),
          );
        },
      );
      expect(buildMetaEq.status, equals(AppUpdateStatus.upToDate));
      expect(buildMetaEq.latestVersion, equals('3.0.0'));
    });

    testWidgets('TC-UPD-M04: 403 -> loginRequired (0 GitHub strings, 0 auto-open), 429/403+rl0 -> rateLimited, empty releaseUrl never falls back to github.com', (WidgetTester tester) async {
      final AppUpdateCheckResult loginReq = await AppUpdater.checkLatestRelease(
        currentVersion: '3.0.0',
        provider: 'gitea',
        baseUrl: testGiteaOrigin,
        updateRepo: testGiteaRepo,
        httpGet: (Uri uri, {Map<String, String> headers = const <String, String>{}}) async {
          return const UpdaterHttpResponse(
            statusCode: 403,
            body: '{"message":"Only signed in user is allowed to call APIs."}',
          );
        },
      );
      expect(loginReq.status, equals(AppUpdateStatus.error));
      expect(loginReq.errorCode, equals(AppUpdateErrorCode.loginRequired));
      expect(loginReq.provider, equals(AppUpdateProvider.gitea));
      expect(
        loginReq.releaseUrl,
        equals('$testGiteaOrigin/$testGiteaRepo/releases'),
      );
      expect(loginReq.errorMessage, isNot(contains('GitHub')));
      expect(loginReq.errorMessage, contains('登录本地版本源'));

      // Network failure in local mode also contains 0 'GitHub' text.
      final AppUpdateCheckResult localNetErr = await AppUpdater.checkLatestRelease(
        currentVersion: '3.0.0',
        provider: 'gitea',
        baseUrl: testGiteaOrigin,
        updateRepo: testGiteaRepo,
        httpGet: (Uri uri, {Map<String, String> headers = const <String, String>{}}) async {
          throw const SocketException('unreachable');
        },
      );
      expect(localNetErr.errorCode, equals(AppUpdateErrorCode.network));
      expect(localNetErr.errorMessage, isNot(contains('GitHub')));

      // HTTP 429 -> rateLimited
      final AppUpdateCheckResult rl429 = await AppUpdater.checkLatestRelease(
        currentVersion: '3.0.0',
        provider: 'gitea',
        baseUrl: testGiteaOrigin,
        updateRepo: testGiteaRepo,
        httpGet: (Uri uri, {Map<String, String> headers = const <String, String>{}}) async {
          return const UpdaterHttpResponse(statusCode: 429, body: '{}');
        },
      );
      expect(rl429.errorCode, equals(AppUpdateErrorCode.rateLimited));
      expect(rl429.errorMessage, isNot(contains('GitHub')));

      // Config error with empty releaseUrl: 0 open/copy buttons, 0 auto-open, 0 github.com fallback.
      final _SpyExternalUrlChannel ext = _SpyExternalUrlChannel();
      await tester.pumpWidget(
        ProviderScope(
          overrides: buildTestFixtureOverrides(
            extra: <Override>[
              externalUrlChannelProvider.overrideWithValue(ext),
              appUpdateProviderKindProvider.overrideWithValue(AppUpdateProvider.gitea),
              appUpdateCheckerProvider.overrideWithValue(
                ({required String currentVersion}) async => const AppUpdateCheckResult(
                  status: AppUpdateStatus.error,
                  currentVersion: '3.0.0',
                  releaseUrl: '',
                  errorMessage: '本地更新源地址配置无效',
                  provider: AppUpdateProvider.gitea,
                  errorCode: AppUpdateErrorCode.config,
                ),
              ),
            ],
          ),
          child: const MaterialApp(
            home: Scaffold(body: AppVersionUpdateCard()),
          ),
        ),
      );

      await tester.tap(find.byKey(const Key('check_update_btn')));
      await tester.pumpAndSettle();
      expect(ext.opened, isEmpty);
      expect(find.byKey(const Key('update_open_local_releases_btn')), findsNothing);
      expect(find.byKey(const Key('update_copy_local_releases_btn')), findsNothing);
      expect(find.byKey(const Key('update_retry_btn')), findsOneWidget);
      expect(find.textContaining('GitHub'), findsNothing);
    });

    testWidgets('TC-UPD-M05: PhoneLeftDrawer (L261) & PhoneSettingsPage (L377) preserve BF-346 34x34 icon, local subtitle, 403 loginRequired click-only open/copy, retry recovery in Dark & Light themes', (WidgetTester tester) async {
      final String localReleasesUrl = '$testGiteaOrigin/$testGiteaRepo/releases';
      String? copiedClipboard;
      tester.binding.defaultBinaryMessenger.setMockMethodCallHandler(
        SystemChannels.platform,
        (MethodCall call) async {
          if (call.method == 'Clipboard.setData') {
            copiedClipboard =
                (call.arguments as Map<Object?, Object?>)['text']?.toString();
          }
          return null;
        },
      );
      addTearDown(() {
        tester.binding.defaultBinaryMessenger.setMockMethodCallHandler(
          SystemChannels.platform,
          null,
        );
      });

      Future<void> verifySurface({
        required Widget surface,
        required ThemeMode themeMode,
        required Key scrollableKey,
      }) async {
        final _SpyExternalUrlChannel ext = _SpyExternalUrlChannel();
        copiedClipboard = null;
        int checkCalls = 0;

        await tester.pumpWidget(
          ProviderScope(
            overrides: buildTestFixtureOverrides(
              extra: <Override>[
                externalUrlChannelProvider.overrideWithValue(ext),
                appUpdateProviderKindProvider.overrideWithValue(AppUpdateProvider.gitea),
                appUpdateCheckerProvider.overrideWithValue(
                  ({required String currentVersion}) async {
                    checkCalls += 1;
                    if (checkCalls == 1) {
                      return AppUpdateCheckResult(
                        status: AppUpdateStatus.error,
                        currentVersion: currentVersion,
                        releaseUrl: localReleasesUrl,
                        errorMessage: '需要登录本地版本源，请前往浏览器查看',
                        provider: AppUpdateProvider.gitea,
                        errorCode: AppUpdateErrorCode.loginRequired,
                      );
                    }
                    return AppUpdateCheckResult(
                      status: AppUpdateStatus.upToDate,
                      currentVersion: currentVersion,
                      latestVersion: currentVersion,
                      releaseUrl: localReleasesUrl,
                      provider: AppUpdateProvider.gitea,
                    );
                  },
                ),
              ],
            ),
            child: MaterialApp(
              theme: ThemeData.light(),
              darkTheme: ThemeData.dark(),
              themeMode: themeMode,
              home: surface,
            ),
          ),
        );
        await tester.pumpAndSettle();

        final Finder cardFinder = find.byKey(const Key('app_version_update_card'));
        await tester.scrollUntilVisible(
          cardFinder,
          240,
          scrollable: find.descendant(
            of: find.byKey(scrollableKey),
            matching: find.byType(Scrollable),
          ).first,
        );
        await tester.pumpAndSettle();

        // BF-346 compact 34x34 refresh icon preserved + local subtitle (0 'GitHub' text).
        final IconButton checkBtn = tester.widget<IconButton>(
          find.byKey(const Key('check_update_btn')),
        );
        expect(
          checkBtn.constraints,
          equals(const BoxConstraints.tightFor(width: 34, height: 34)),
        );
        expect(find.text('本地版本更新通道'), findsOneWidget);
        expect(find.textContaining('GitHub'), findsNothing);

        // Tap refresh -> 403 loginRequired rendered with 0 auto-open.
        await tester.tap(find.byKey(const Key('check_update_btn')));
        await tester.pumpAndSettle();
        expect(find.byKey(const Key('update_status_error')), findsOneWidget);
        expect(find.textContaining('需要登录本地版本源'), findsOneWidget);
        expect(ext.opened, isEmpty);

        // Ensure error action buttons are scrolled into viewport before tapping.
        await tester.ensureVisible(
          find.byKey(const Key('update_open_local_releases_btn')),
        );
        await tester.pumpAndSettle();

        // Explicit click on '打开版本页' dispatches trusted local URL once.
        await tester.tap(find.byKey(const Key('update_open_local_releases_btn')));
        await tester.pumpAndSettle();
        expect(ext.opened, equals(<String>[localReleasesUrl]));

        // Explicit click on '复制链接' copies exact trusted local URL.
        await tester.tap(find.byKey(const Key('update_copy_local_releases_btn')));
        await tester.pumpAndSettle();
        expect(copiedClipboard, equals(localReleasesUrl));

        // Inline retry recovers cleanly to upToDate.
        await tester.ensureVisible(find.byKey(const Key('update_retry_btn')));
        await tester.tap(find.byKey(const Key('update_retry_btn')));
        await tester.pumpAndSettle();
        expect(checkCalls, equals(2));
        expect(find.byKey(const Key('update_status_up_to_date')), findsOneWidget);
        expect(ext.opened.length, equals(1));
      }

      // 1) PhoneLeftDrawer (Dark theme)
      await verifySurface(
        surface: Scaffold(
          body: PhoneLeftDrawer(onOpenSubpage: (_, __) {}),
        ),
        themeMode: ThemeMode.dark,
        scrollableKey: const Key('left_drawer_panel'),
      );

      // 2) PhoneSettingsPage (Light theme)
      await verifySurface(
        surface: const PhoneSettingsPage(),
        themeMode: ThemeMode.light,
        scrollableKey: const Key('phone_settings_list'),
      );
    });

    test('TC-UPD-M06: unconfigured env fails closed, explicit github config succeeds, & Android/iOS security policies untouched with 0 LAN URLs', () {
      final ResolvedUpdateConfig unconfigured = AppUpdater.resolveConfig(
        provider: '',
        baseUrl: '',
        updateRepo: '',
        legacyGithubRepo: 'botflow-ai/botflow',
      );
      expect(unconfigured.valid, isFalse);
      expect(unconfigured.apiUri, isNull);
      expect(unconfigured.fallbackUrl, isEmpty);

      final ResolvedUpdateConfig explicitGithub = AppUpdater.resolveConfig(
        provider: 'github',
        baseUrl: '',
        updateRepo: '',
        legacyGithubRepo: 'botflow-ai/botflow',
      );
      expect(explicitGithub.valid, isTrue);
      expect(explicitGithub.provider, equals(AppUpdateProvider.github));
      expect(
        explicitGithub.apiUri.toString(),
        equals('https://api.github.com/repos/botflow-ai/botflow/releases/latest'),
      );
      expect(
        explicitGithub.fallbackUrl,
        equals('https://github.com/botflow-ai/botflow/releases'),
      );

      final String manifest = File(
        'android/app/src/main/AndroidManifest.xml',
      ).readAsStringSync();
      expect(manifest, isNot(contains('usesCleartextTraffic="true"')));

      final String plist = File('ios/Runner/Info.plist').readAsStringSync();
      expect(plist, isNot(contains('NSAllowsArbitraryLoads')));
      expect(plist, contains('NSAllowsLocalNetworking'));

      final String updaterSrc = File(
        'lib/shared/services/app_updater.dart',
      ).readAsStringSync();
      final String cardSrc = File(
        'lib/shared/widgets/app_version_update_card.dart',
      ).readAsStringSync();
      final RegExp lanPrefixRe = RegExp(r'\b192' r'\.168\.\d+\.\d+\b');
      expect(lanPrefixRe.hasMatch(updaterSrc), isFalse);
      expect(lanPrefixRe.hasMatch(cardSrc), isFalse);
      expect(cardSrc, isNot(contains('AppUpdater.releasesPageUrl')));
    });
  });
}
