part of 'plush_compositor.dart';

class _LayerBox {
  const _LayerBox(this.x, this.y, this.w, this.h);
  final int x;
  final int y;
  final int w;
  final int h;
}

class _ShapeMeta {
  const _ShapeMeta({required this.eyes, required this.layers});
  final List<PlushEyeCoord> eyes;
  final Map<String, _LayerBox> layers;
}

class _PackMeta {
  const _PackMeta({
    required this.size,
    required this.shadow,
    required this.shapes,
  });
  final int size;
  final List<int> shadow;
  final Map<String, _ShapeMeta> shapes;
}

class _Strip {
  const _Strip({
    required this.x,
    required this.y,
    required this.w,
    required this.h,
    required this.panels,
  });
  final int x;
  final int y;
  final int w;
  final int h;
  final List<Uint8List> panels;
}

class _AccInput {
  const _AccInput({
    required this.id,
    required this.toneHex,
    required this.isHead,
    required this.strip,
  });
  final String id;
  final String toneHex;
  final bool isHead;
  final _Strip strip;
}

class _ComposeReq {
  const _ComposeReq({
    required this.srcSize,
    required this.bakeSize,
    required this.bodyColorHex,
    required this.applyBodyEyeShade,
    required this.shadowRgb,
    required this.bodyStrip,
    required this.accessories,
    this.glassesStrip,
    this.vestTrimStrip,
  });
  final int srcSize;
  final int bakeSize;
  final String bodyColorHex;
  final bool applyBodyEyeShade;
  final List<int> shadowRgb;
  final _Strip bodyStrip;
  final List<_AccInput> accessories;
  final _Strip? glassesStrip;
  final _Strip? vestTrimStrip;
}

class _ComposeRes {
  const _ComposeRes({
    required this.bodyRgba,
    this.neckRgba,
    this.headRgba,
    this.glassesRgba,
  });
  final Uint8List bodyRgba;
  final Uint8List? neckRgba;
  final Uint8List? headRgba;
  final Uint8List? glassesRgba;
}

const List<int> _kBodyBaseRgb = <int>[247, 117, 37];

List<int> _hexRgb(String hex) {
  if (hex.length < 7) {
    return _kBodyBaseRgb;
  }
  return <int>[
    int.tryParse(hex.substring(1, 3), radix: 16) ?? 0,
    int.tryParse(hex.substring(3, 5), radix: 16) ?? 0,
    int.tryParse(hex.substring(5, 7), radix: 16) ?? 0,
  ];
}

double _luma(List<int> c) => 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2];

Uint8List _bodyLut(String hex) {
  final List<int> c = _hexRgb(hex);
  final double lb = _luma(_kBodyBaseRgb);
  final Uint8List out = Uint8List(768);
  for (int v = 0; v < 256; v++) {
    final double g = v / lb;
    for (int ch = 0; ch < 3; ch++) {
      final double val = g <= 1.0
          ? c[ch] * g
          : c[ch] +
              (255 - c[ch]) * (((g - 1.0) * lb) / (255.0 - lb)).clamp(0.0, 1.0);
      out[v * 3 + ch] = val.round().clamp(0, 255);
    }
  }
  return out;
}

Uint8List _accLut(String hex) {
  final List<int> c = _hexRgb(hex);
  final double lc = _luma(c);
  final double gamma = (1.6 - lc / 200.0).clamp(0.5, 1.5);
  final double k = lc < 105 ? 0.45 : (lc < 205 ? 1.3 : 1.65);
  final Uint8List out = Uint8List(768);
  for (int v = 0; v < 256; v++) {
    final double g = v / 150.0;
    for (int ch = 0; ch < 3; ch++) {
      final double val = g <= 1.0
          ? c[ch] * math.pow(math.max(g, 1e-4), gamma).toDouble()
          : c[ch] + (255 - c[ch]) * ((g - 1.0) * k).clamp(0.0, 1.0);
      out[v * 3 + ch] = val.round().clamp(0, 255);
    }
  }
  return out;
}

double _cleanAlpha(int raw) => raw < 9 ? 0.0 : (raw > 247 ? 1.0 : raw / 255.0);

int _sample(
  Uint8List p,
  int w,
  int h,
  double fx,
  double fy, {
  required bool zeroPad,
}) {
  final int x0 = zeroPad ? fx.floor() : fx.floor().clamp(0, w - 1);
  final int y0 = zeroPad ? fy.floor() : fy.floor().clamp(0, h - 1);
  final int x1 = zeroPad ? x0 + 1 : (x0 + 1 < w ? x0 + 1 : x0);
  final int y1 = zeroPad ? y0 + 1 : (y0 + 1 < h ? y0 + 1 : y0);
  if (zeroPad && (x1 < 0 || x0 >= w || y1 < 0 || y0 >= h)) {
    return 0;
  }
  final double tx = (fx - x0).clamp(0.0, 1.0);
  final double ty = (fy - y0).clamp(0.0, 1.0);
  int at(int x, int y) =>
      (x >= 0 && x < w && y >= 0 && y < h) ? p[y * w + x] : 0;
  final double top = at(x0, y0) + (at(x1, y0) - at(x0, y0)) * tx;
  final double bot = at(x0, y1) + (at(x1, y1) - at(x0, y1)) * tx;
  return (top + (bot - top) * ty).round().clamp(0, 255);
}

/// Exact area/box average filter for downsampling (`inv > 1.5`) so high-frequency
/// plush fur textures stay crisp without pixel-skipping blur or aliasing.
int _sampleArea(
  Uint8List p,
  int w,
  int h,
  double cx,
  double cy,
  double inv, {
  required bool zeroPad,
}) {
  final double half = inv * 0.5;
  final double xStart = cx - half;
  final double xEnd = cx + half;
  final double yStart = cy - half;
  final double yEnd = cy + half;

  if (zeroPad && (xEnd <= 0.0 || xStart >= w || yEnd <= 0.0 || yStart >= h)) {
    return 0;
  }

  final int ix0 = xStart.floor();
  final int ix1 = xEnd.ceil();
  final int iy0 = yStart.floor();
  final int iy1 = yEnd.ceil();

  double sum = 0.0;
  double totalWeight = 0.0;
  for (int y = iy0; y < iy1; y++) {
    final double wy =
        math.min(yEnd, y + 1.0) - math.max(yStart, y.toDouble());
    if (wy <= 0.0) {
      continue;
    }
    final int sy = zeroPad ? y : y.clamp(0, h - 1);
    final bool yInBounds = sy >= 0 && sy < h;
    final int rowOff = yInBounds ? sy * w : 0;
    for (int x = ix0; x < ix1; x++) {
      final double wx =
          math.min(xEnd, x + 1.0) - math.max(xStart, x.toDouble());
      if (wx <= 0.0) {
        continue;
      }
      final double weight = wx * wy;
      totalWeight += weight;
      if (!yInBounds) {
        continue;
      }
      final int sx = zeroPad ? x : x.clamp(0, w - 1);
      if (sx >= 0 && sx < w) {
        sum += p[rowOff + sx] * weight;
      }
    }
  }
  if (totalWeight <= 0.0) {
    return 0;
  }
  return (sum / totalWeight).round().clamp(0, 255);
}

int _sampleFiltered(
  Uint8List p,
  int w,
  int h,
  double fx,
  double fy,
  double inv, {
  required bool zeroPad,
}) {
  if (inv > 1.5) {
    return _sampleArea(p, w, h, fx + 0.5, fy + 0.5, inv, zeroPad: zeroPad);
  }
  if ((inv - 1.0).abs() < 1e-6) {
    final int x = fx.round();
    final int y = fy.round();
    if (zeroPad) {
      return (x >= 0 && x < w && y >= 0 && y < h) ? p[y * w + x] : 0;
    }
    final int cx = x.clamp(0, w - 1);
    final int cy = y.clamp(0, h - 1);
    return p[cy * w + cx];
  }
  return _sample(p, w, h, fx, fy, zeroPad: zeroPad);
}

void _overRgba(Uint8List dst, int bakeSize, int srcSize, _Strip s, String hex) {
  final Uint8List lut = _accLut(hex);
  final double scale = bakeSize / srcSize;
  final double inv = srcSize / bakeSize;
  final int rMin = math.max(0, (s.y * scale).floor());
  final int rMax = math.min(bakeSize, ((s.y + s.h) * scale).ceil());
  final int cMin = math.max(0, (s.x * scale).floor());
  final int cMax = math.min(bakeSize, ((s.x + s.w) * scale).ceil());
  for (int dr = rMin; dr < rMax; dr++) {
    final double fy = (dr + 0.5) * inv - 0.5 - s.y;
    for (int dc = cMin; dc < cMax; dc++) {
      final double fx = (dc + 0.5) * inv - 0.5 - s.x;
      final double sa = _cleanAlpha(
        _sampleFiltered(s.panels[1], s.w, s.h, fx, fy, inv, zeroPad: true),
      );
      if (sa == 0.0) {
        continue;
      }
      final int v =
          _sampleFiltered(s.panels[0], s.w, s.h, fx, fy, inv, zeroPad: false) *
              3;
      final int i = (dr * bakeSize + dc) * 4;
      final double invSa = (dst[i + 3] / 255.0) * (1.0 - sa);
      final double oa = sa + invSa;
      dst[i] = ((lut[v] * sa + dst[i] * invSa) / oa).round().clamp(0, 255);
      dst[i + 1] =
          ((lut[v + 1] * sa + dst[i + 1] * invSa) / oa).round().clamp(0, 255);
      dst[i + 2] =
          ((lut[v + 2] * sa + dst[i + 2] * invSa) / oa).round().clamp(0, 255);
      dst[i + 3] = (oa * 255.0).round().clamp(0, 255);
    }
  }
}

void _premul(Uint8List rgba) {
  for (int i = 0; i < rgba.length; i += 4) {
    final int a = rgba[i + 3];
    if (a == 0) {
      rgba[i] = rgba[i + 1] = rgba[i + 2] = 0;
    } else if (a < 255) {
      rgba[i] = (rgba[i] * a + 127) ~/ 255;
      rgba[i + 1] = (rgba[i + 1] * a + 127) ~/ 255;
      rgba[i + 2] = (rgba[i + 2] * a + 127) ~/ 255;
    }
  }
}

_ComposeRes _composePixels(_ComposeReq req) {
  final int bakeSize = req.bakeSize;
  final int srcSize = req.srcSize;
  final double scale = bakeSize / srcSize;
  final double inv = srcSize / bakeSize;
  final int byteCount = bakeSize * bakeSize * 4;
  final Uint8List bodyRgba = Uint8List(byteCount);
  final _Strip body = req.bodyStrip;
  final Uint8List bLut = _bodyLut(req.bodyColorHex);

  final int rMin = math.max(0, (body.y * scale).floor());
  final int rMax = math.min(bakeSize, ((body.y + body.h) * scale).ceil());
  final int cMin = math.max(0, (body.x * scale).floor());
  final int cMax = math.min(bakeSize, ((body.x + body.w) * scale).ceil());
  for (int dr = rMin; dr < rMax; dr++) {
    final double fy = (dr + 0.5) * inv - 0.5 - body.y;
    for (int dc = cMin; dc < cMax; dc++) {
      final double fx = (dc + 0.5) * inv - 0.5 - body.x;
      final double aClean = _cleanAlpha(
        _sampleFiltered(body.panels[1], body.w, body.h, fx, fy, inv, zeroPad: true),
      );
      if (aClean == 0.0) {
        continue;
      }
      final int v = _sampleFiltered(
            body.panels[0],
            body.w,
            body.h,
            fx,
            fy,
            inv,
            zeroPad: false,
          ) *
          3;
      final int i = (dr * bakeSize + dc) * 4;
      bodyRgba[i] = bLut[v];
      bodyRgba[i + 1] = bLut[v + 1];
      bodyRgba[i + 2] = bLut[v + 2];
      bodyRgba[i + 3] = (aClean * 255.0).round().clamp(0, 255);
    }
  }

  final double sr = 1.0 - req.shadowRgb[0] / 255.0;
  final double sg = 1.0 - req.shadowRgb[1] / 255.0;
  final double sb = 1.0 - req.shadowRgb[2] / 255.0;
  void shade(_Strip s, Uint8List panel) {
    final int sRMin = math.max(0, (s.y * scale).floor());
    final int sRMax = math.min(bakeSize, ((s.y + s.h) * scale).ceil());
    final int sCMin = math.max(0, (s.x * scale).floor());
    final int sCMax = math.min(bakeSize, ((s.x + s.w) * scale).ceil());
    for (int dr = sRMin; dr < sRMax; dr++) {
      final double fy = (dr + 0.5) * inv - 0.5 - s.y;
      for (int dc = sCMin; dc < sCMax; dc++) {
        final double fx = (dc + 0.5) * inv - 0.5 - s.x;
        final double a = _cleanAlpha(
          _sampleFiltered(panel, s.w, s.h, fx, fy, inv, zeroPad: true),
        );
        if (a > 0.0) {
          final int i = (dr * bakeSize + dc) * 4;
          if (bodyRgba[i + 3] == 0) {
            continue;
          }
          bodyRgba[i] = (bodyRgba[i] * (1.0 - a * sr)).round().clamp(0, 255);
          bodyRgba[i + 1] =
              (bodyRgba[i + 1] * (1.0 - a * sg)).round().clamp(0, 255);
          bodyRgba[i + 2] =
              (bodyRgba[i + 2] * (1.0 - a * sb)).round().clamp(0, 255);
        }
      }
    }
  }

  for (final _AccInput acc in req.accessories) {
    if (acc.strip.panels.length >= 3) {
      shade(acc.strip, acc.strip.panels[2]);
    }
  }
  if (req.applyBodyEyeShade && body.panels.length >= 3) {
    shade(body, body.panels[2]);
  }
  _premul(bodyRgba);

  Uint8List? neckRgba;
  Uint8List? headRgba;
  for (final _AccInput acc in req.accessories) {
    final Uint8List target = acc.isHead
        ? (headRgba ??= Uint8List(byteCount))
        : (neckRgba ??= Uint8List(byteCount));
    _overRgba(target, bakeSize, srcSize, acc.strip, acc.toneHex);
    if (acc.id == 'vest' && req.vestTrimStrip != null) {
      final String trimHex =
          _luma(_hexRgb(acc.toneHex)) > 150.0 ? '#3A3F4B' : '#E0B786';
      _overRgba(target, bakeSize, srcSize, req.vestTrimStrip!, trimHex);
    }
  }
  if (neckRgba != null) {
    _premul(neckRgba);
  }
  if (headRgba != null) {
    _premul(headRgba);
  }

  Uint8List? glassesRgba;
  if (req.glassesStrip != null) {
    glassesRgba = Uint8List(byteCount);
    _overRgba(glassesRgba, bakeSize, srcSize, req.glassesStrip!, '#23262B');
    _premul(glassesRgba);
  }
  return _ComposeRes(
    bodyRgba: bodyRgba,
    neckRgba: neckRgba,
    headRgba: headRgba,
    glassesRgba: glassesRgba,
  );
}
