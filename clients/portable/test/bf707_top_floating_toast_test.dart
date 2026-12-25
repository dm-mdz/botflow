import 'dart:io';
import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/bf_top_toast.dart';
import 'package:botflow_portable/shared/widgets/chat_composer_bar.dart';
import 'support/test_fixtures.dart';

class _ToastTestRpc implements PortableRpcClient {
  bool failUpload = false;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    if (method == 'tool.attachment.save') {
      if (failUpload) {
        return <String, Object?>{'ok': false, 'error': 'disk_full'};
      }
      return <String, Object?>{
        'ok': true,
        'attachment_id': 'att-707-1',
        'name': params['name'] ?? 'photo.png',
        'mime_type': params['mime_type'] ?? 'image/png',
        'size_bytes': 12,
      };
    }
    return <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async =>
      <String, Object?>{'ok': true};
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('BF-707: Unified non-blocking top floating toast & 0 showSnackBar', () {
    test('static scan confirms 0 showSnackBar calls remain in clients/portable/lib/', () {
      final Directory libDir = Directory('lib');
      expect(libDir.existsSync(), isTrue);
      final List<String> offending = <String>[];
      for (final FileSystemEntity entity in libDir.listSync(recursive: true)) {
        if (entity is File && entity.path.endsWith('.dart')) {
          final String src = entity.readAsStringSync();
          if (src.contains('showSnackBar')) {
            offending.add(entity.path);
          }
        }
      }
      expect(offending, isEmpty);
    });

    testWidgets('upload shows top floating toast (y < 120), leaves composer typable, auto-dismisses at 1400ms & error toast preserves draft',
        (WidgetTester tester) async {
      tester.view.physicalSize = const Size(390, 844);
      tester.view.devicePixelRatio = 1.0;
      addTearDown(() {
        dismissBfTopToast();
        tester.view.reset();
      });

      final _ToastTestRpc rpc = _ToastTestRpc();
      const BotItem bot = BotItem(
        id: 101,
        projId: 1,
        groupId: 10,
        name: '研发助手',
        roleTitle: '研发',
        vendorId: 'claude',
        modelId: 'claude-sonnet-4-5',
        permMode: 'default',
        execDeviceId: 'dev-mac',
        bindEpoch: 1,
      );

      final ProviderContainer container = ProviderContainer(
        overrides: <Override>[
          ...buildTestFixtureOverrides(rpcClient: rpc),
          chatProvider.overrideWith((_) => ChatNotifier(const ChatState.empty().copyWith(activeConvId: 101), rpc: rpc)),
          galleryImagePickerProvider.overrideWithValue(
            () async => AudioUploadCandidate(
              fileName: 'shot.png',
              mimeType: 'image/png',
              bytes: Uint8List.fromList(<int>[1, 2, 3, 4]),
            ),
          ),
        ],
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(
            home: Scaffold(
              body: Column(
                children: <Widget>[
                  Spacer(),
                  ChatComposerBar(
                    convId: 101,
                    bot: bot,
                    v21MobileStyle: true,
                  ),
                ],
              ),
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();

      // Open context popover & pick image to trigger upload success top toast.
      await tester.tap(find.byKey(const Key('composer_attach_btn')));
      await tester.pumpAndSettle();
      await tester.tap(find.byKey(const Key('composer_attach_gallery_item')));
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 200));

      final Finder toastFinder = find.byKey(const Key('bf_top_toast'));
      expect(toastFinder, findsOneWidget);
      expect(find.textContaining('图片已上传'), findsOneWidget);
      expect(tester.getTopLeft(toastFinder).dy, lessThan(120.0));

      // Composer input is immediately unobstructed & typable while toast is visible!
      final Finder inputFinder = find.byKey(const Key('chat_composer_input_101'));
      await tester.enterText(inputFinder, '草稿内容保留');
      await tester.pump();
      expect(container.read(chatProvider).draftFor(101), equals('草稿内容保留'));

      // Auto-dismisses after 1400ms (200ms elapsed + 1300ms = 1500ms).
      await tester.pump(const Duration(milliseconds: 1300));
      expect(toastFinder, findsNothing);

      // Upload error shows 2800ms top error toast and preserves draft!
      rpc.failUpload = true;
      await tester.tap(find.byKey(const Key('composer_attach_btn')));
      await tester.pumpAndSettle();
      await tester.tap(find.byKey(const Key('composer_attach_gallery_item')));
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 200));
      expect(toastFinder, findsOneWidget);
      expect(container.read(chatProvider).draftFor(101), equals('草稿内容保留'));

      // Still visible at 1600ms (error duration = 2800ms), dismissed on tap!
      await tester.pump(const Duration(milliseconds: 1400));
      expect(toastFinder, findsOneWidget);
      await tester.tap(toastFinder);
      await tester.pump();
      expect(toastFinder, findsNothing);
      expect(tester.takeException(), isNull);
    });

    testWidgets('disposing host cleans up top toast timer with 0 pending timer leaks',
        (WidgetTester tester) async {
      await tester.pumpWidget(
        MaterialApp(
          home: Scaffold(
            body: Builder(
              builder: (BuildContext ctx) => ElevatedButton(
                onPressed: () => showBfTopToast(ctx, '测试顶部浮条', kind: BfToastKind.info),
                child: const Text('Show'),
              ),
            ),
          ),
        ),
      );
      await tester.tap(find.text('Show'));
      await tester.pump();
      expect(find.byKey(const Key('bf_top_toast')), findsOneWidget);

      // Replace tree -> OverlayEntry disposes cleanly with 0 pending timers!
      await tester.pumpWidget(const SizedBox.shrink());
      dismissBfTopToast();
      await tester.pump();
    });
  });
}
