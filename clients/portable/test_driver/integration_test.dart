import 'dart:io';

import 'package:integration_test/integration_test_driver_extended.dart';

/// Host-side driver for `flutter drive --driver=test_driver/integration_test.dart
/// --target=integration_test/real_device_e2e_test.dart` (Android & iOS).
/// Persists every `binding.takeScreenshot(name)` PNG into `BF_SCREENSHOT_DIR`.
Future<void> main() async {
  final String outDirPath = Platform.environment['BF_SCREENSHOT_DIR']?.trim().isNotEmpty == true
      ? Platform.environment['BF_SCREENSHOT_DIR']!.trim()
      : 'build/integration_screenshots';
  final Directory outDir = Directory(outDirPath);
  if (!outDir.existsSync()) {
    outDir.createSync(recursive: true);
  }

  await integrationDriver(
    onScreenshot: (
      String screenshotName,
      List<int> screenshotBytes, [
      Map<String, Object?>? args,
    ]) async {
      final File file = File('${outDir.path}/$screenshotName.png');
      file.writeAsBytesSync(screenshotBytes, flush: true);
      stdout.writeln('[E2E] saved screenshot: ${file.path} (${screenshotBytes.length} bytes)');
      return true;
    },
  );
}
