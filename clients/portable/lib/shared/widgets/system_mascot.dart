import 'dart:ui';

import '../services/app_updater.dart';
import 'plush_look.dart';

/// Official BotFlow system mascot constants (`BF-555`, synced with Desktop `system-mascot.ts`).
const String systemMascotShape = 'cloud';
const String systemMascotColorHex = '#FF8A3D';
const Color systemMascotColor = Color(0xFFFF8A3D);
const String systemMascotEyes = 'sparkle';

const List<String> systemMascotAccessories = <String>[
  'scarf',
  'bowtie',
  'beret',
  'cap',
  'beanie',
  'hoodie',
  'vest',
  'beret_small',
];

final RegExp _majorMinorRe = RegExp(r'^[vV]?\s*(\d+)\.(\d+)');

/// Extracts `(major, minor)` from [version], ignoring patch/prerelease; invalid -> `(3, 0)`.
({int major, int minor}) parseSystemMascotMajorMinor(String? version) {
  final RegExpMatch? match = _majorMinorRe.firstMatch((version ?? '').trim());
  if (match == null) return (major: 3, minor: 0);
  final int? major = int.tryParse(match.group(1) ?? '');
  final int? minor = int.tryParse(match.group(2) ?? '');
  if (major == null || minor == null || major < 0 || minor < 0) {
    return (major: 3, minor: 0);
  }
  return (major: major, minor: minor);
}

/// Deterministic `major.minor` accessory selector: `(major * 31 + minor) % 8`.
String resolveSystemMascotAccessory([String? version]) {
  final ({int major, int minor}) mm =
      parseSystemMascotMajorMinor(version ?? botflowAppVersion);
  return systemMascotAccessories[(mm.major * 31 + mm.minor) % systemMascotAccessories.length];
}

/// Returns the official orange cloud [PlushLook] with version-pinned accessory.
PlushLook getSystemMascotLook([String? version]) {
  final String acc = resolveSystemMascotAccessory(version);
  return PlushLook(
    shape: systemMascotShape,
    color: systemMascotColorHex,
    eyes: systemMascotEyes,
    eyewear: null,
    accessories: <String>[acc],
    accessoryColors: <String, String>{
      acc: PlushLook.defaultAccessoryColors[acc] ?? '#2B3A67',
    },
  );
}

/// Serializes the system mascot [PlushLook] into `avatar_json` for `PlushAvatar`.
String systemMascotAvatarJson([String? version]) =>
    getSystemMascotLook(version).toAvatarJson(kind: 'plush');
