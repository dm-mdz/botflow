import 'dart:convert';
import 'dart:ui';

/// Eye center & semi-axes in compositor coordinate space.
class PlushEyeCoord {
  const PlushEyeCoord(this.cx, this.cy, this.rx, this.ry);

  final double cx;
  final double cy;
  final double rx;
  final double ry;
}

/// Canonical customizable plush appearance descriptor persisted in `chat_bot.avatar_json`.
class PlushLook {
  const PlushLook({
    required this.shape,
    required this.color,
    this.eyes = 'sparkle',
    this.eyewear,
    this.accessories = const <String>[],
    this.accessoryColors = const <String, String>{},
  });

  final String shape;
  final String color;
  final String eyes;
  final String? eyewear;
  final List<String> accessories;
  final Map<String, String> accessoryColors;

  /// Canonical P2 backend/desktop default plush look used whenever `avatar_json`
  /// is empty, `{}`, or lacks a valid spec (NEVER purple / NEVER vendor-tinted).
  static const PlushLook canonicalDefault = PlushLook(
    shape: 'cloud',
    color: '#4D8DFF',
    eyes: 'sparkle',
  );

  static const int canonicalDefaultColorValue = 0xFF4D8DFF;

  static const List<String> allShapes = <String>[
    'cloud',
    'round',
    'drop',
    'squircle',
    'hexagon',
    'hexagon_pointy',
    'diamond',
    'soft_triangle',
    'flower6',
  ];

  static const Map<String, String> shapeLabels = <String, String>{
    'cloud': '云朵',
    'round': '圆团',
    'drop': '水滴',
    'squircle': '方圆',
    'hexagon': '六边',
    'hexagon_pointy': '尖六边',
    'diamond': '菱形',
    'soft_triangle': '软三角',
    'flower6': '花朵',
  };

  static const List<String> allEyes = <String>[
    'sparkle',
    'smile',
  ];

  static const Map<String, String> eyeLabels = <String, String>{
    'sparkle': '星星眼',
    'smile': '笑眼',
  };

  /// Normalizes persisted or legacy eye styles (`classic` / `round` / empty) to `'sparkle'`.
  static String normalizeEyes(String? raw) {
    final String trimmed = (raw ?? '').trim();
    if (trimmed == 'smile') {
      return 'smile';
    }
    return 'sparkle';
  }

  static const List<String> bodyPalette = <String>[
    '#4D8DFF',
    '#F97316',
    '#12B5A5',
    '#C462E8',
    '#8BC34A',
    '#E7B416',
    '#EC4899',
    '#6366F1',
  ];

  static const Map<String, String> accessorySlots = <String, String>{
    'cap': 'head',
    'beanie': 'head',
    'beret': 'head',
    'beret_small': 'head',
    'scarf': 'neck',
    'bowtie': 'neck',
    'hoodie': 'torso',
    'vest': 'torso',
  };

  static const Map<String, String> accessoryLabels = <String, String>{
    'cap': '鸭舌帽',
    'beanie': '针织帽',
    'beret': '贝雷帽',
    'beret_small': '小贝雷',
    'scarf': '围巾',
    'bowtie': '领结',
    'hoodie': '卫衣',
    'vest': '马甲',
  };

  static const Map<String, String> defaultAccessoryColors = <String, String>{
    'cap': '#2B3A67',
    'beanie': '#EFE3CB',
    'beret': '#2F7D6D',
    'beret_small': '#8E2D3C',
    'scarf': '#D5A779',
    'bowtie': '#8E2D3C',
    'hoodie': '#3F5E8C',
    'vest': '#272639',
  };

  static const Map<String, PlushLook> rolePresets = <String, PlushLook>{
    'director': PlushLook(
      shape: 'cloud',
      color: '#4D8DFF',
      eyes: 'sparkle',
      accessories: <String>['cap', 'vest'],
      accessoryColors: <String, String>{'cap': '#2B3A67', 'vest': '#272639'},
    ),
    'writer': PlushLook(
      shape: 'cloud',
      color: '#FF8A3D',
      eyes: 'sparkle',
      accessories: <String>['beanie', 'scarf'],
      accessoryColors: <String, String>{'beanie': '#2B3A67', 'scarf': '#D5A779'},
    ),
    'visual': PlushLook(
      shape: 'round',
      color: '#C462E8',
      eyes: 'sparkle',
      accessories: <String>['beret', 'bowtie'],
      accessoryColors: <String, String>{'beret': '#EFE3CB', 'bowtie': '#FF8FA3'},
    ),
    'qa': PlushLook(
      shape: 'soft_triangle',
      color: '#4D8DFF',
      eyes: 'sparkle',
      accessories: <String>['vest'],
      accessoryColors: <String, String>{'vest': '#F5C542'},
    ),
    'dev': PlushLook(
      shape: 'drop',
      color: '#12B5A5',
      eyes: 'sparkle',
      accessories: <String>['beanie'],
      accessoryColors: <String, String>{'beanie': '#2F7D6D'},
    ),
  };

  String get cacheKey {
    final String acc = accessories
        .map(
          (String id) =>
              '$id=${(accessoryColors[id] ?? defaultAccessoryColors[id] ?? '').toUpperCase()}',
        )
        .join(',');
    return '$shape|${color.toUpperCase()}|${normalizeEyes(eyes)}|${eyewear ?? ''}|$acc';
  }

  Color get bodyColor => parseHexColor(color);

  PlushLook copyWith({
    String? shape,
    String? color,
    String? eyes,
    String? eyewear,
    bool clearEyewear = false,
    List<String>? accessories,
    Map<String, String>? accessoryColors,
  }) {
    return PlushLook(
      shape: shape ?? this.shape,
      color: color ?? this.color,
      eyes: normalizeEyes(eyes ?? this.eyes),
      eyewear: clearEyewear ? null : (eyewear ?? this.eyewear),
      accessories: accessories ?? this.accessories,
      accessoryColors: accessoryColors ?? this.accessoryColors,
    );
  }

  String toAvatarJson({String? kind}) {
    final Map<String, Object?> payload = <String, Object?>{
      if (kind != null) 'kind': kind,
      'shape': shape,
      'color': color,
      'eyes': normalizeEyes(eyes),
      if (eyewear != null && eyewear!.isNotEmpty) 'eyewear': eyewear,
      if (accessories.isNotEmpty) 'accessories': accessories,
      if (accessoryColors.isNotEmpty) 'accessoryColors': accessoryColors,
    };
    return jsonEncode(payload);
  }

  static Color parseHexColor(
    String hex, {
    Color fallback = const Color(0xFF4D8DFF),
  }) {
    final String clean = hex.trim();
    if (clean.length != 7 || !clean.startsWith('#')) {
      return fallback;
    }
    final int? rgb = int.tryParse(clean.substring(1), radix: 16);
    if (rgb == null) {
      return fallback;
    }
    return Color(0xFF000000 | rgb);
  }

  static String colorToHex(Color c) {
    final int argb = c.toARGB32();
    return '#${argb.toRadixString(16).padLeft(8, '0').substring(2).toUpperCase()}';
  }

  static PlushLook? tryParseAvatarJson(String? raw) {
    if (raw == null) {
      return null;
    }
    final String trimmed = raw.trim();
    if (!trimmed.startsWith('{')) {
      return null;
    }
    try {
      final Object? decoded = jsonDecode(trimmed);
      if (decoded is! Map<Object?, Object?>) {
        return null;
      }
      Map<Object?, Object?> spec = decoded;
      for (final String key
          in const <String>['plush', 'plush_look', 'plushLook', 'look']) {
        final Object? nested = decoded[key];
        if (nested is Map<Object?, Object?>) {
          spec = nested;
          break;
        }
      }
      final String rawShape = (spec['shape'] ?? '').toString().trim();
      final String rawColor = (spec['color'] ?? '').toString().trim();
      if (!allShapes.contains(rawShape) || !_isValidHex(rawColor)) {
        return null;
      }
      final String eyes = normalizeEyes(spec['eyes']?.toString());
      final String rawEyewear = (spec['eyewear'] ?? '').toString().trim();
      final String? eyewear =
          (rawEyewear == 'round' || rawEyewear == 'square') ? rawEyewear : null;
      final List<String> acc = <String>[];
      final Object? rawAcc = spec['accessories'];
      if (rawAcc is List<Object?>) {
        for (final Object? item in rawAcc) {
          final String id = item.toString().trim();
          if (accessorySlots.containsKey(id) && !acc.contains(id)) {
            acc.add(id);
          }
        }
      }
      final Map<String, String> accColors = <String, String>{};
      final Object? rawAccColors =
          spec['accessoryColors'] ?? spec['accessory_colors'];
      if (rawAccColors is Map<Object?, Object?>) {
        for (final MapEntry<Object?, Object?> e in rawAccColors.entries) {
          final String id = e.key.toString().trim();
          final String hex = e.value.toString().trim();
          if (accessorySlots.containsKey(id) && _isValidHex(hex)) {
            accColors[id] = hex;
          }
        }
      }
      return PlushLook(
        shape: rawShape,
        color: rawColor,
        eyes: eyes,
        eyewear: eyewear,
        accessories: acc,
        accessoryColors: accColors,
      );
    } on Object {
      return null;
    }
  }

  static PlushLook resolve({
    required String seed,
    String? avatarJson,
    Color? accentColor,
    bool isManager = false,
  }) {
    final PlushLook? parsed = tryParseAvatarJson(avatarJson);
    if (parsed != null) {
      return parsed;
    }
    return canonicalDefault;
  }

  static bool _isValidHex(String s) {
    if (s.length != 7 || !s.startsWith('#')) {
      return false;
    }
    return int.tryParse(s.substring(1), radix: 16) != null;
  }
}
