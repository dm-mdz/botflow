import 'dart:async';
import 'dart:convert';
import 'dart:isolate';
import 'dart:math' as math;
import 'dart:ui' as ui;

import 'package:flutter/services.dart';
import 'package:flutter/widgets.dart';

import 'plush_disk_cache.dart';
import 'plush_look.dart';

export 'plush_disk_cache.dart';
export 'plush_look.dart';

part 'plush_compositor_raster.dart';

/// Baked static image layers for a [PlushLook] with ref-counted VRAM disposal.
class PlushRigLayers {
  PlushRigLayers({
    required this.size,
    required this.eyes,
    required this.body,
    this.neck,
    this.head,
    this.glasses,
  });

  final int size;
  final List<PlushEyeCoord> eyes;
  final ui.Image body;
  final ui.Image? neck;
  final ui.Image? head;
  final ui.Image? glasses;

  bool _inCache = false;
  int _refCount = 0;
  bool _disposed = false;

  bool get isDisposed => _disposed;

  void retain() {
    if (!_disposed) {
      _refCount += 1;
    }
  }

  void release() {
    if (_refCount > 0) {
      _refCount -= 1;
    }
    if (!_disposed && !_inCache && _refCount == 0) {
      _disposeNow();
    }
  }

  void markCached() => _inCache = true;

  void markEvicted() {
    _inCache = false;
    if (!_disposed && _refCount == 0) {
      _disposeNow();
    }
  }

  void _disposeNow() {
    _disposed = true;
    body.dispose();
    neck?.dispose();
    head?.dispose();
    glasses?.dispose();
  }
}

/// Resolution-tiered layered `.webp` plush compositor with graceful null fallback.
class PlushCompositor {
  PlushCompositor._();

  static const int viewBoxSize = 448;
  static const int standardBakeSize = 192;
  static const int heroBakeSize = 320;
  static const int ultraBakeSize = 448;
  static const int _rigCacheLimit = 24;

  static const List<PlushEyeCoord> defaultEyes = <PlushEyeCoord>[
    PlushEyeCoord(196.45, 238.41, 8.85, 16.91),
    PlushEyeCoord(251.85, 238.41, 8.70, 16.91),
  ];

  static Future<_PackMeta?>? _metaFuture;
  static _PackMeta? _metaReady;
  static final Map<String, Future<_Strip?>> _stripCache =
      <String, Future<_Strip?>>{};
  static final Map<String, Future<PlushRigLayers?>> _rigPending =
      <String, Future<PlushRigLayers?>>{};
  static final Map<String, PlushRigLayers> _rigReady =
      <String, PlushRigLayers>{};

  static bool get _isTestBinding {
    try {
      return WidgetsBinding.instance.runtimeType
          .toString()
          .contains('TestWidgetsFlutterBinding');
    } on Object {
      return false;
    }
  }

  static int resolveBakeSize(int targetPx) {
    if (targetPx <= standardBakeSize) {
      return standardBakeSize;
    }
    if (targetPx <= heroBakeSize) {
      return heroBakeSize;
    }
    return ultraBakeSize;
  }

  static String _key(PlushLook look, int bakeSize) =>
      '${look.cacheKey}@$bakeSize';

  static PlushRigLayers? getCached(
    PlushLook look, {
    int targetPx = standardBakeSize,
  }) {
    final int bakeSize = resolveBakeSize(targetPx);
    final String k = _key(look, bakeSize);
    final PlushRigLayers? hit = _rigReady.remove(k);
    if (hit != null && !hit.isDisposed) {
      _rigReady[k] = hit;
      return hit;
    }
    return null;
  }

  static Future<PlushRigLayers?> bakeLayers(
    PlushLook look, {
    int targetPx = standardBakeSize,
  }) {
    final int bakeSize = resolveBakeSize(targetPx);
    final String k = _key(look, bakeSize);
    final PlushRigLayers? hit = getCached(look, targetPx: targetPx);
    if (hit != null) {
      return Future<PlushRigLayers?>.value(hit);
    }
    final Future<PlushRigLayers?>? existing = _rigPending[k];
    if (existing != null) {
      return existing;
    }
    final Future<PlushRigLayers?> job =
        _compose(look, bakeSize).then((PlushRigLayers? rig) {
      if (rig != null) {
        rig.markCached();
        _rigReady[k] = rig;
        while (_rigReady.length > _rigCacheLimit) {
          final String oldest = _rigReady.keys.first;
          _rigReady.remove(oldest)?.markEvicted();
        }
      }
      return rig;
    }).whenComplete(() {
      _rigPending.remove(k);
    });
    _rigPending[k] = job;
    return job;
  }

  static Future<_PackMeta?> _loadMeta() {
    if (_metaReady != null) {
      return Future<_PackMeta?>.value(_metaReady);
    }
    return _metaFuture ??= () async {
      try {
        final String raw =
            await rootBundle.loadString('assets/plush/layers/meta.json');
        final Map<Object?, Object?> decoded =
            jsonDecode(raw) as Map<Object?, Object?>;
        final int size = (decoded['size'] as num?)?.toInt() ?? viewBoxSize;
        final List<int> shadow =
            (decoded['shadow'] as List<Object?>? ?? const <Object?>[70, 20, 5])
                .map((Object? e) => (e! as num).toInt())
                .toList();
        final Map<Object?, Object?> shapesRaw =
            decoded['shapes'] as Map<Object?, Object?>? ??
                const <Object?, Object?>{};
        final Map<String, _ShapeMeta> shapes = <String, _ShapeMeta>{};
        for (final MapEntry<Object?, Object?> entry in shapesRaw.entries) {
          final Map<Object?, Object?> sMap =
              entry.value! as Map<Object?, Object?>;
          final List<PlushEyeCoord> eyes = <PlushEyeCoord>[
            for (final Object? e
                in (sMap['eyes'] as List<Object?>? ?? const <Object?>[]))
              if (e is List<Object?> && e.length >= 4)
                PlushEyeCoord(
                  (e[0]! as num).toDouble(),
                  (e[1]! as num).toDouble(),
                  (e[2]! as num).toDouble(),
                  (e[3]! as num).toDouble(),
                ),
          ];
          final Map<String, _LayerBox> layers = <String, _LayerBox>{};
          final Map<Object?, Object?> layersRaw =
              sMap['layers'] as Map<Object?, Object?>? ??
                  const <Object?, Object?>{};
          for (final MapEntry<Object?, Object?> l in layersRaw.entries) {
            final List<Object?> vals = l.value! as List<Object?>;
            if (vals.length >= 4) {
              layers[l.key.toString()] = _LayerBox(
                (vals[0]! as num).toInt(),
                (vals[1]! as num).toInt(),
                (vals[2]! as num).toInt(),
                (vals[3]! as num).toInt(),
              );
            }
          }
          shapes[entry.key.toString()] = _ShapeMeta(eyes: eyes, layers: layers);
        }
        _metaReady = _PackMeta(size: size, shadow: shadow, shapes: shapes);
        return _metaReady;
      } on Object {
        _metaFuture = null;
        return null;
      }
    }();
  }

  static Future<_Strip?> _loadStrip(
    _PackMeta meta,
    String shape,
    String layer,
    int count,
  ) {
    final String key = '$shape/$layer';
    final Future<_Strip?>? hit = _stripCache[key];
    if (hit != null) {
      return hit;
    }
    final Future<_Strip?> job = () async {
      final _LayerBox? box = meta.shapes[shape]?.layers[layer];
      if (box == null) {
        return null;
      }
      try {
        final ByteData data =
            await rootBundle.load('assets/plush/layers/$shape/$layer.webp');
        final ui.Codec codec =
            await ui.instantiateImageCodec(data.buffer.asUint8List());
        final ui.FrameInfo frame = await codec.getNextFrame();
        final ui.Image img = frame.image;
        final ByteData? rgba =
            await img.toByteData(format: ui.ImageByteFormat.rawRgba);
        final int imgW = img.width;
        final int imgH = img.height;
        img.dispose();
        codec.dispose();
        if (rgba == null || imgW < box.w * count || imgH < box.h) {
          return null;
        }
        final Uint8List bytes = rgba.buffer.asUint8List();
        final List<Uint8List> panels = <Uint8List>[];
        for (int p = 0; p < count; p++) {
          final Uint8List out = Uint8List(box.w * box.h);
          final int pOff = p * box.w;
          for (int r = 0; r < box.h; r++) {
            final int rowOut = r * box.w;
            final int rowIn = r * imgW + pOff;
            for (int c = 0; c < box.w; c++) {
              out[rowOut + c] = bytes[(rowIn + c) * 4];
            }
          }
          panels.add(out);
        }
        return _Strip(x: box.x, y: box.y, w: box.w, h: box.h, panels: panels);
      } on Object {
        return null;
      }
    }();
    _stripCache[key] = job;
    return job;
  }

  static Future<ui.Image> _decodeRgba(Uint8List bytes, int size) {
    final Completer<ui.Image> c = Completer<ui.Image>();
    ui.decodeImageFromPixels(
      bytes,
      size,
      size,
      ui.PixelFormat.rgba8888,
      c.complete,
    );
    return c.future;
  }

  static Future<ui.Image?> _decodePngBytes(Uint8List pngBytes) async {
    try {
      final ui.Codec codec = await ui.instantiateImageCodec(pngBytes);
      final ui.FrameInfo frame = await codec.getNextFrame();
      final ui.Image img = frame.image;
      codec.dispose();
      return img;
    } on Object {
      return null;
    }
  }

  static Future<void> _persistBodyPngToDisk(
    String cacheKey,
    ui.Image bodyImg,
  ) async {
    if (_isTestBinding) return;
    try {
      final ByteData? pngData =
          await bodyImg.toByteData(format: ui.ImageByteFormat.png);
      if (pngData == null || pngData.lengthInBytes == 0) return;
      await PlushDiskCache.shared.write(
        cacheKey,
        pngData.buffer.asUint8List(pngData.offsetInBytes, pngData.lengthInBytes),
      );
    } on Object {
      // Non-fatal disk cache write failure.
    }
  }

  static Future<PlushRigLayers?> _compose(PlushLook look, int bakeSize) async {
    final _PackMeta? meta = await _loadMeta();
    if (meta == null) {
      return null;
    }
    final String shapeKey =
        meta.shapes.containsKey(look.shape) ? look.shape : 'cloud';
    final _ShapeMeta? info = meta.shapes[shapeKey];
    if (info == null) {
      return null;
    }
    final double scale = bakeSize / meta.size;
    final List<PlushEyeCoord> rawEyes =
        info.eyes.length >= 2 ? info.eyes : defaultEyes;
    final List<PlushEyeCoord> scaledEyes = rawEyes
        .map(
          (PlushEyeCoord e) => PlushEyeCoord(
            e.cx * scale,
            e.cy * scale,
            e.rx * scale,
            e.ry * scale,
          ),
        )
        .toList();
    // BF-691: fast-path disk PNG hit for body-only looks (zero webp strip recomposition).
    final String diskKey = _key(look, bakeSize);
    final bool hasOverlayLayers =
        look.eyewear != null || look.accessories.isNotEmpty;
    if (!_isTestBinding && !hasOverlayLayers) {
      final Uint8List? cachedPng = await PlushDiskCache.shared.read(diskKey);
      if (cachedPng != null && cachedPng.isNotEmpty) {
        final ui.Image? decoded = await _decodePngBytes(cachedPng);
        if (decoded != null) {
          return PlushRigLayers(
            size: bakeSize,
            eyes: scaledEyes,
            body: decoded,
          );
        }
      }
    }
    final List<String> sortedAcc = <String>[
      ...look.accessories
          .where((String id) => PlushLook.accessorySlots[id] == 'torso'),
      ...look.accessories
          .where((String id) => PlushLook.accessorySlots[id] == 'neck'),
      ...look.accessories
          .where((String id) => PlushLook.accessorySlots[id] == 'head'),
    ];
    final _Strip? body = await _loadStrip(meta, shapeKey, 'body', 3);
    if (body == null) {
      return null;
    }
    final _Strip? glasses = look.eyewear != null
        ? await _loadStrip(meta, shapeKey, 'glasses_${look.eyewear}', 3)
        : null;
    final _Strip? trim = sortedAcc.contains('vest')
        ? await _loadStrip(meta, shapeKey, 'vest_trim', 2)
        : null;
    final List<_AccInput> accInputs = <_AccInput>[];
    for (final String id in sortedAcc) {
      final _Strip? s = await _loadStrip(meta, shapeKey, id, 4);
      if (s != null) {
        accInputs.add(
          _AccInput(
            id: id,
            toneHex: look.accessoryColors[id] ??
                PlushLook.defaultAccessoryColors[id] ??
                '#2B3A67',
            isHead: PlushLook.accessorySlots[id] == 'head',
            strip: s,
          ),
        );
      }
    }
    final _ComposeReq req = _ComposeReq(
      srcSize: meta.size,
      bakeSize: bakeSize,
      bodyColorHex: look.color,
      applyBodyEyeShade: look.eyes != 'smile',
      shadowRgb: meta.shadow,
      bodyStrip: body,
      accessories: accInputs,
      glassesStrip: glasses,
      vestTrimStrip: trim,
    );
    final _ComposeRes res = _isTestBinding
        ? _composePixels(req)
        : await Isolate.run(() => _composePixels(req));
    final ui.Image bodyImg = await _decodeRgba(res.bodyRgba, bakeSize);
    final ui.Image? neckImg =
        res.neckRgba != null ? await _decodeRgba(res.neckRgba!, bakeSize) : null;
    final ui.Image? headImg =
        res.headRgba != null ? await _decodeRgba(res.headRgba!, bakeSize) : null;
    final ui.Image? glassesImg = res.glassesRgba != null
        ? await _decodeRgba(res.glassesRgba!, bakeSize)
        : null;
    if (!hasOverlayLayers) {
      unawaited(_persistBodyPngToDisk(diskKey, bodyImg));
    }
    return PlushRigLayers(
      size: bakeSize,
      eyes: scaledEyes,
      body: bodyImg,
      neck: neckImg,
      head: headImg,
      glasses: glassesImg,
    );
  }
}
