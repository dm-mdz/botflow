import 'dart:ui' show Size;

import 'package:flutter/foundation.dart'
    show TargetPlatform, defaultTargetPlatform, kIsWeb;
import 'package:flutter/widgets.dart' show BuildContext, MediaQuery;

/// Pure geometry helper determining whether a phone viewport is a compact outer
/// foldable screen (`< 600dp` width and `<= 700dp` height or `<= 480dp` width).
bool isCompactOuterPhone(Size size) =>
    size.width < 600.0 && (size.height <= 700.0 || size.width <= 480.0);

/// Returns true strictly on Android portable runtime (never iOS/iPad/macOS/web).
bool isAndroidPortablePlatform() =>
    !kIsWeb && defaultTargetPlatform == TargetPlatform.android;

/// Computes Android-only inset-aware bottom scroll clearance above the floating
/// dock (`baseBottomPadding + MediaQuery.paddingOf(context).bottom`), leaving
/// iOS/iPad/macOS padding byte-for-byte identical to [baseBottomPadding].
double androidDockScrollClearance(
  BuildContext context,
  double baseBottomPadding,
) {
  if (!isAndroidPortablePlatform()) {
    return baseBottomPadding;
  }
  return baseBottomPadding + MediaQuery.paddingOf(context).bottom;
}
