import 'package:flutter/foundation.dart'
    show TargetPlatform, defaultTargetPlatform, kIsWeb;
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart' show SystemUiOverlayStyle;

/// Unified BotFlow neutral light/dark design tokens (1:1 aligned with Mobile v2.1
/// and Desktop neutral surface system — zero Material purple/blue seed tint).
class BfPalette {
  const BfPalette._();

  static const Color brandOrange = Color(0xFFF97316);
  static const Color emerald = Color(0xFF22C55E);
  static const Color emeraldBright = Color(0xFF3FB950);
  static const Color sky = Color(0xFF5B8AF5);
  static const Color skyLight = Color(0xFF60A5FA);
  static const Color rose = Color(0xFFEF4444);
  static const Color amber = Color(0xFFF59E0B);

  static bool isDark(BuildContext context) =>
      Theme.of(context).brightness == Brightness.dark;

  static Color bg(bool dark) =>
      dark ? const Color(0xFF0A0A0B) : const Color(0xFFF5F5F7);

  static Color card(bool dark) =>
      dark ? const Color(0xFF141416) : const Color(0xFFFFFFFF);

  static Color surfaceCard(bool dark) => card(dark);

  static Color cardSubtle(bool dark) =>
      dark ? const Color(0xFF1C1C1E) : const Color(0xFFECECEF);

  static Color cardElevated(bool dark) =>
      dark ? const Color(0xFF212124) : const Color(0xFFF4F4F4);

  /// Floating desktop-aligned user message bubble (`BF-394`):
  /// Light `#FFFFFF` / Dark `#232730` with hairline border and subtle lift shadow.
  static Color userBubble(bool dark) =>
      dark ? const Color(0xFF232730) : const Color(0xFFFFFFFF);

  static Color userBubbleBorder(bool dark) =>
      dark ? const Color(0x1EFFFFFF) : const Color(0x14000000);

  static List<BoxShadow> userBubbleShadow(bool dark) => <BoxShadow>[
        BoxShadow(
          color: dark ? const Color(0x33000000) : const Color(0x0D0F172A),
          blurRadius: 10,
          offset: const Offset(0, 2),
        ),
      ];

  static Color border(bool dark) =>
      dark ? const Color(0x15FFFFFF) : const Color(0x12000000);

  static Color borderSubtle(bool dark) =>
      dark ? const Color(0x14FFFFFF) : const Color(0x10000000);

  static Color borderStrong(bool dark) =>
      dark ? const Color(0x24FFFFFF) : const Color(0x1C000000);

  static Color textPrimary(bool dark) =>
      dark ? const Color(0xFFF3F3F5) : const Color(0xFF111113);

  static Color textSecondary(bool dark) =>
      dark ? const Color(0xFF8E8E93) : const Color(0xFF6C6C70);

  static Color textMuted(bool dark) =>
      dark ? const Color(0xFF6E6E73) : const Color(0xFF8E8E93);

  static Color ctaBg(bool dark) =>
      dark ? const Color(0xFFF3F3F5) : const Color(0xFF111113);

  static Color ctaFg(bool dark) =>
      dark ? const Color(0xFF0A0A0B) : const Color(0xFFFFFFFF);

  static Color accentPrimary(bool dark) =>
      dark ? sky : const Color(0xFF111113);

  static Color statusDot({
    required bool isBusy,
    bool isPaused = false,
    bool isOffline = false,
    required bool isDark,
  }) {
    if (isOffline || isPaused) {
      return textMuted(isDark);
    }
    return isBusy ? sky : emeraldBright;
  }
}

/// Pure theme-synced system bar overlay style for Android edge-to-edge.
/// Disables OS contrast scrims while aligning status/navigation icon polarity
/// with the resolved in-app [brightness].
SystemUiOverlayStyle botFlowSystemUiOverlayStyle(Brightness brightness) {
  final bool isDark = brightness == Brightness.dark;
  final Brightness iconBrightness = isDark ? Brightness.light : Brightness.dark;
  return SystemUiOverlayStyle(
    statusBarColor: Colors.transparent,
    statusBarIconBrightness: iconBrightness,
    statusBarBrightness: isDark ? Brightness.dark : Brightness.light,
    systemStatusBarContrastEnforced: false,
    systemNavigationBarColor: Colors.transparent,
    systemNavigationBarDividerColor: Colors.transparent,
    systemNavigationBarIconBrightness: iconBrightness,
    systemNavigationBarContrastEnforced: false,
  );
}

/// Builds the neutral BotFlow light or dark [ThemeData] without `ColorScheme.fromSeed`.
ThemeData buildBotFlowTheme(
  Brightness brightness, {
  String? fontFamily,
  TargetPlatform? platform,
}) {
  final bool dark = brightness == Brightness.dark;
  final bool isAndroid =
      !kIsWeb && (platform ?? defaultTargetPlatform) == TargetPlatform.android;
  final Color bg = BfPalette.bg(dark);
  final Color card = BfPalette.card(dark);
  final Color subtle = BfPalette.cardSubtle(dark);
  final Color elevated = BfPalette.cardElevated(dark);
  final Color border = BfPalette.border(dark);
  final Color fg = BfPalette.textPrimary(dark);
  final Color fgSecondary = BfPalette.textSecondary(dark);
  final Color primary = BfPalette.accentPrimary(dark);
  final Color onPrimary = dark ? const Color(0xFFFFFFFF) : const Color(0xFFFFFFFF);

  final ColorScheme scheme = ColorScheme(
    brightness: brightness,
    primary: primary,
    onPrimary: onPrimary,
    primaryContainer: dark ? const Color(0xFF202A3D) : const Color(0xFFECECEF),
    onPrimaryContainer: fg,
    secondary: BfPalette.sky,
    onSecondary: const Color(0xFFFFFFFF),
    secondaryContainer: subtle,
    onSecondaryContainer: fg,
    tertiary: BfPalette.brandOrange,
    onTertiary: const Color(0xFFFFFFFF),
    tertiaryContainer: dark
        ? BfPalette.brandOrange.withValues(alpha: 0.18)
        : const Color(0xFFFFF7ED),
    onTertiaryContainer: BfPalette.brandOrange,
    error: BfPalette.rose,
    onError: const Color(0xFFFFFFFF),
    errorContainer: dark ? const Color(0xFF3A181B) : const Color(0xFFFEE2E2),
    onErrorContainer: dark ? const Color(0xFFFCA5A5) : const Color(0xFF991B1B),
    surface: card,
    onSurface: fg,
    surfaceDim: bg,
    surfaceBright: card,
    surfaceContainerLowest: card,
    surfaceContainerLow: elevated,
    surfaceContainer: subtle,
    surfaceContainerHigh: subtle,
    surfaceContainerHighest: dark ? const Color(0xFF26262A) : const Color(0xFFE5E5EA),
    onSurfaceVariant: fgSecondary,
    outline: border,
    outlineVariant: border,
    shadow: const Color(0xFF000000),
    scrim: const Color(0xFF000000),
    inverseSurface: dark ? const Color(0xFFF3F3F5) : const Color(0xFF141416),
    onInverseSurface: dark ? const Color(0xFF111113) : const Color(0xFFF3F3F5),
    inversePrimary: dark ? const Color(0xFF111113) : BfPalette.sky,
  );

  return ThemeData(
    useMaterial3: true,
    brightness: brightness,
    fontFamily: fontFamily,
    colorScheme: scheme,
    scaffoldBackgroundColor: bg,
    canvasColor: bg,
    dividerColor: border,
    splashFactory: InkSparkle.splashFactory,
    appBarTheme: AppBarTheme(
      backgroundColor: bg,
      foregroundColor: fg,
      surfaceTintColor: Colors.transparent,
      systemOverlayStyle:
          isAndroid ? botFlowSystemUiOverlayStyle(brightness) : null,
      elevation: 0,
      scrolledUnderElevation: 0,
      titleTextStyle: TextStyle(
        color: fg,
        fontFamily: fontFamily,
        fontSize: 16,
        fontWeight: FontWeight.w700,
      ),
    ),
    cardTheme: CardThemeData(
      color: card,
      surfaceTintColor: Colors.transparent,
      elevation: 0,
      margin: EdgeInsets.zero,
      shape: RoundedRectangleBorder(
        borderRadius: BorderRadius.circular(18),
        side: BorderSide(color: border, width: 1),
      ),
    ),
    dialogTheme: DialogThemeData(
      backgroundColor: card,
      surfaceTintColor: Colors.transparent,
      shape: RoundedRectangleBorder(
        borderRadius: BorderRadius.circular(20),
        side: BorderSide(color: border, width: 1),
      ),
    ),
    bottomSheetTheme: BottomSheetThemeData(
      backgroundColor: card,
      surfaceTintColor: Colors.transparent,
      shape: const RoundedRectangleBorder(
        borderRadius: BorderRadius.vertical(top: Radius.circular(24)),
      ),
    ),
    dividerTheme: DividerThemeData(
      color: border,
      thickness: 1,
      space: 1,
    ),
    chipTheme: ChipThemeData(
      backgroundColor: subtle,
      selectedColor: dark ? const Color(0xFF2B2B30) : const Color(0xFF111113),
      disabledColor: subtle,
      side: BorderSide(color: border),
      shape: const StadiumBorder(),
      labelStyle: TextStyle(fontFamily: fontFamily, fontSize: 12, color: fg),
      secondaryLabelStyle: TextStyle(
        fontFamily: fontFamily,
        fontSize: 12,
        fontWeight: FontWeight.w600,
        color: dark ? fg : Colors.white,
      ),
      checkmarkColor: dark ? BfPalette.skyLight : Colors.white,
    ),
    filledButtonTheme: FilledButtonThemeData(
      style: FilledButton.styleFrom(
        backgroundColor: BfPalette.ctaBg(dark),
        foregroundColor: BfPalette.ctaFg(dark),
        elevation: 0,
        shape: const StadiumBorder(),
        textStyle: TextStyle(
          fontFamily: fontFamily,
          fontSize: 13,
          fontWeight: FontWeight.w600,
        ),
      ),
    ),
    outlinedButtonTheme: OutlinedButtonThemeData(
      style: OutlinedButton.styleFrom(
        foregroundColor: fg,
        side: BorderSide(color: border),
        shape: const StadiumBorder(),
        textStyle: TextStyle(
          fontFamily: fontFamily,
          fontSize: 13,
          fontWeight: FontWeight.w600,
        ),
      ),
    ),
    textButtonTheme: TextButtonThemeData(
      style: TextButton.styleFrom(
        foregroundColor: dark ? BfPalette.skyLight : fg,
        textStyle: TextStyle(
          fontFamily: fontFamily,
          fontSize: 13,
          fontWeight: FontWeight.w600,
        ),
      ),
    ),
    inputDecorationTheme: InputDecorationTheme(
      filled: true,
      fillColor: elevated,
      hintStyle: TextStyle(
        fontFamily: fontFamily,
        color: fgSecondary,
        fontSize: 13,
      ),
      labelStyle: TextStyle(
        fontFamily: fontFamily,
        color: fgSecondary,
        fontSize: 13,
      ),
      border: OutlineInputBorder(
        borderRadius: BorderRadius.circular(12),
        borderSide: BorderSide(color: border),
      ),
      enabledBorder: OutlineInputBorder(
        borderRadius: BorderRadius.circular(12),
        borderSide: BorderSide(color: border),
      ),
      focusedBorder: OutlineInputBorder(
        borderRadius: BorderRadius.circular(12),
        borderSide: const BorderSide(color: BfPalette.sky, width: 1.4),
      ),
    ),
    snackBarTheme: SnackBarThemeData(
      backgroundColor: dark ? const Color(0xFF26262A) : const Color(0xFF18181B),
      contentTextStyle: TextStyle(
        fontFamily: fontFamily,
        color: Colors.white,
        fontSize: 13,
      ),
      behavior: SnackBarBehavior.floating,
      shape: RoundedRectangleBorder(borderRadius: BorderRadius.circular(12)),
    ),
    progressIndicatorTheme: ProgressIndicatorThemeData(
      color: BfPalette.sky,
      linearTrackColor: subtle,
    ),
    switchTheme: SwitchThemeData(
      thumbColor: WidgetStateProperty.resolveWith<Color?>((Set<WidgetState> s) {
        if (s.contains(WidgetState.selected)) {
          return Colors.white;
        }
        return fgSecondary;
      }),
      trackColor: WidgetStateProperty.resolveWith<Color?>((Set<WidgetState> s) {
        if (s.contains(WidgetState.selected)) {
          return BfPalette.emerald;
        }
        return subtle;
      }),
    ),
  );
}
