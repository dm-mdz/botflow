import 'dart:math' as math;

// ignore: deprecated_member_use
import 'package:flutter/material.dart';

import '../theme/bf_ui_primitives.dart';

/// Breakpoint matching `AdaptiveShell` where tablet/fold/desktop layout activates.
const double kBfDesktopModalBreakpoint = 600.0;

/// Returns true when the current viewport is Tablet / Fold / Desktop width.
bool bfIsWideModalLayout(BuildContext context) =>
    MediaQuery.sizeOf(context).width >= kBfDesktopModalBreakpoint;

/// Compact Desktop-styled button matching `.bf-mf-sec` / `.bf-mf-pri` / `.bf-mf-danger-solid`.
class BfModalButton extends StatelessWidget {
  const BfModalButton._({
    super.key,
    required this.label,
    required this.onPressed,
    required this.variant,
    this.icon,
  });

  const BfModalButton.secondary({
    Key? key,
    required String label,
    required VoidCallback? onPressed,
    Widget? icon,
  }) : this._(
          key: key,
          label: label,
          onPressed: onPressed,
          variant: _BfModalBtnVariant.secondary,
          icon: icon,
        );

  const BfModalButton.primary({
    Key? key,
    required String label,
    required VoidCallback? onPressed,
    Widget? icon,
  }) : this._(
          key: key,
          label: label,
          onPressed: onPressed,
          variant: _BfModalBtnVariant.primary,
          icon: icon,
        );

  const BfModalButton.danger({
    Key? key,
    required String label,
    required VoidCallback? onPressed,
    Widget? icon,
  }) : this._(
          key: key,
          label: label,
          onPressed: onPressed,
          variant: _BfModalBtnVariant.danger,
          icon: icon,
        );

  final String label;
  final VoidCallback? onPressed;
  final _BfModalBtnVariant variant;
  final Widget? icon;

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final bool disabled = onPressed == null;
    final Color bg;
    final Color fg;
    final BorderSide side;

    switch (variant) {
      case _BfModalBtnVariant.secondary:
        bg = BfPalette.card(isDark);
        fg = BfPalette.textPrimary(isDark);
        side = BorderSide(color: BfPalette.border(isDark));
      case _BfModalBtnVariant.primary:
        bg = BfPalette.ctaBg(isDark);
        fg = BfPalette.ctaFg(isDark);
        side = BorderSide.none;
      case _BfModalBtnVariant.danger:
        bg = BfPalette.rose;
        fg = Colors.white;
        side = BorderSide.none;
    }

    return Opacity(
      opacity: disabled ? 0.5 : 1.0,
      child: Material(
        color: bg,
        shape: RoundedRectangleBorder(
          borderRadius: BorderRadius.circular(8),
          side: side,
        ),
        clipBehavior: Clip.antiAlias,
        child: InkWell(
          onTap: onPressed,
          child: Padding(
            padding: const EdgeInsets.symmetric(horizontal: 13, vertical: 7),
            child: Row(
              mainAxisSize: MainAxisSize.min,
              children: <Widget>[
                if (icon != null) ...<Widget>[
                  icon!,
                  const SizedBox(width: 5),
                ],
                Text(
                  label,
                  style: TextStyle(
                    fontSize: 12.5,
                    fontWeight: FontWeight.w600,
                    color: fg,
                    height: 1.2,
                  ),
                ),
              ],
            ),
          ),
        ),
      ),
    );
  }
}

enum _BfModalBtnVariant { secondary, primary, danger }

/// Unified Desktop-parity modal container (`BF-403`) aligning with
/// `ModalShell.svelte` + `modal-form.css`:
/// - Crisp `16px` border radius, hairline `1px` border, soft float shadow
/// - Compact Desktop header (`title` + subtle `×` close button + bottom hairline)
/// - Compact body padding and right-aligned subtle bottom action buttons
/// - Completely eliminates bulky default M3 `AlertDialog` chrome.
class BfDesktopModalFrame extends StatelessWidget {
  const BfDesktopModalFrame({
    super.key,
    required this.title,
    required this.child,
    this.actions,
    this.footerLeading,
    this.headerTrailing,
    this.onClose,
    this.maxWidth = 460,
    this.maxHeight,
    this.contentPadding,
    this.footerKey,
    this.scrollable = true,
    this.wrapInDialog = true,
    this.showCloseButton = true,
  });

  final String title;
  final Widget child;
  final List<Widget>? actions;
  final Widget? footerLeading;
  final Widget? headerTrailing;
  final VoidCallback? onClose;
  final double maxWidth;
  final double? maxHeight;
  final EdgeInsetsGeometry? contentPadding;
  final Key? footerKey;
  final bool scrollable;
  final bool wrapInDialog;
  final bool showCloseButton;

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color mutedFg = BfPalette.textMuted(isDark);
    final Color borderColor = BfPalette.border(isDark);
    final Size screen = MediaQuery.sizeOf(context);
    final double resolvedMaxW = math.min(maxWidth, math.max(280.0, screen.width - 32.0));
    final double resolvedMaxH = maxHeight ?? math.max(260.0, screen.height - 64.0);
    final bool hasFooter =
        footerLeading != null || (actions != null && actions!.isNotEmpty);

    final Widget bodyContent = scrollable
        ? Flexible(
            child: SingleChildScrollView(
              padding: contentPadding ?? const EdgeInsets.fromLTRB(18, 14, 18, 14),
              child: child,
            ),
          )
        : Expanded(
            child: Padding(
              padding: contentPadding ?? EdgeInsets.zero,
              child: child,
            ),
          );

    final Widget inner = DecoratedBox(
      decoration: BoxDecoration(
        color: BfPalette.card(isDark),
        borderRadius: BorderRadius.circular(wrapInDialog ? 16 : 0),
        border: wrapInDialog ? Border.all(color: borderColor, width: 1) : null,
        boxShadow: wrapInDialog
            ? <BoxShadow>[
                BoxShadow(
                  color: Colors.black.withValues(alpha: isDark ? 0.48 : 0.14),
                  blurRadius: 26,
                  offset: const Offset(0, 12),
                ),
              ]
            : null,
      ),
      child: ClipRRect(
        borderRadius: BorderRadius.circular(wrapInDialog ? 16 : 0),
        child: Material(
          color: BfPalette.card(isDark),
          child: Column(
            mainAxisSize: scrollable ? MainAxisSize.min : MainAxisSize.max,
            crossAxisAlignment: CrossAxisAlignment.stretch,
            children: <Widget>[
              Container(
                padding: const EdgeInsets.fromLTRB(18, 12, 12, 12),
                decoration: BoxDecoration(
                  border: Border(bottom: BorderSide(color: borderColor)),
                ),
                child: Row(
                  children: <Widget>[
                    Expanded(
                      child: Text(
                        title,
                        maxLines: 1,
                        overflow: TextOverflow.ellipsis,
                        style: TextStyle(
                          fontSize: 15,
                          fontWeight: FontWeight.w600,
                          color: primaryFg,
                        ),
                      ),
                    ),
                    if (headerTrailing != null) ...<Widget>[
                      const SizedBox(width: 8),
                      headerTrailing!,
                    ],
                    if (showCloseButton) ...<Widget>[
                      const SizedBox(width: 4),
                      InkWell(
                        key: const Key('bf_modal_close_btn'),
                        borderRadius: BorderRadius.circular(7),
                        onTap: onClose ?? () => Navigator.of(context).maybePop(),
                        child: SizedBox(
                          width: 28,
                          height: 28,
                          child: Center(
                            child: BfLinearIcon(
                              BfIconKind.close,
                              size: 15,
                              color: mutedFg,
                            ),
                          ),
                        ),
                      ),
                    ],
                  ],
                ),
              ),
              bodyContent,
              if (hasFooter)
                Container(
                  key: footerKey,
                  padding: const EdgeInsets.fromLTRB(18, 10, 18, 12),
                  decoration: BoxDecoration(
                    border: Border(top: BorderSide(color: borderColor)),
                  ),
                  child: Row(
                    children: <Widget>[
                      if (footerLeading != null) footerLeading!,
                      const Spacer(),
                      if (actions != null)
                        for (int i = 0; i < actions!.length; i++) ...<Widget>[
                          if (i > 0) const SizedBox(width: 8),
                          actions![i],
                        ],
                    ],
                  ),
                ),
            ],
          ),
        ),
      ),
    );

    if (!wrapInDialog) {
      return inner;
    }

    final Widget card = ConstrainedBox(
      constraints: BoxConstraints(
        maxWidth: resolvedMaxW,
        maxHeight: resolvedMaxH,
      ),
      child: inner,
    );

    return Dialog(
      backgroundColor: Colors.transparent,
      surfaceTintColor: Colors.transparent,
      shadowColor: Colors.transparent,
      elevation: 0,
      insetPadding: const EdgeInsets.symmetric(horizontal: 18, vertical: 20),
      child: card,
    );
  }
}

/// Shows a centered Desktop-styled modal dialog with subtle dimmed backdrop.
Future<T?> showBfDesktopDialog<T>({
  required BuildContext context,
  required WidgetBuilder builder,
  bool barrierDismissible = true,
}) {
  final bool isDark = BfPalette.isDark(context);
  return showDialog<T>(
    context: context,
    barrierDismissible: barrierDismissible,
    barrierColor: Colors.black.withValues(alpha: isDark ? 0.52 : 0.32),
    builder: builder,
  );
}

/// Adaptive modal presenter (`BF-403`):
/// - On Tablet / Fold / Desktop (`width >= 600dp`): presents centered [BfDesktopModalFrame]
///   dialog (1:1 Desktop `ModalShell` aesthetic).
/// - On Phone (`width < 600dp`): presents sleek top-rounded bottom sheet.
Future<T?> showBfAdaptiveModal<T>({
  required BuildContext context,
  required WidgetBuilder builder,
  double maxWidth = 540,
  double maxHeightFactor = 0.86,
  bool barrierDismissible = true,
}) {
  if (bfIsWideModalLayout(context)) {
    final Size screen = MediaQuery.sizeOf(context);
    final double resolvedW = math.min(maxWidth, math.max(340.0, screen.width - 36.0));
    final double resolvedH = math.max(300.0, screen.height * maxHeightFactor);
    final bool isDark = BfPalette.isDark(context);
    return showBfDesktopDialog<T>(
      context: context,
      barrierDismissible: barrierDismissible,
      builder: (BuildContext dlgCtx) => Dialog(
        backgroundColor: Colors.transparent,
        surfaceTintColor: Colors.transparent,
        shadowColor: Colors.transparent,
        elevation: 0,
        insetPadding: const EdgeInsets.symmetric(horizontal: 18, vertical: 20),
        child: ConstrainedBox(
          constraints: BoxConstraints(maxWidth: resolvedW, maxHeight: resolvedH),
          child: DecoratedBox(
            decoration: BoxDecoration(
              color: BfPalette.card(isDark),
              borderRadius: BorderRadius.circular(16),
              border: Border.all(color: BfPalette.border(isDark), width: 1),
              boxShadow: <BoxShadow>[
                BoxShadow(
                  color: Colors.black.withValues(alpha: isDark ? 0.48 : 0.14),
                  blurRadius: 26,
                  offset: const Offset(0, 12),
                ),
              ],
            ),
            child: ClipRRect(
              borderRadius: BorderRadius.circular(16),
              child: builder(dlgCtx),
            ),
          ),
        ),
      ),
    );
  }

  final bool isDark = BfPalette.isDark(context);
  return showModalBottomSheet<T>(
    context: context,
    isScrollControlled: true,
    useSafeArea: true,
    isDismissible: barrierDismissible,
    backgroundColor: BfPalette.card(isDark),
    shape: RoundedRectangleBorder(
      borderRadius: const BorderRadius.vertical(top: Radius.circular(20)),
      side: BorderSide(color: BfPalette.border(isDark)),
    ),
    clipBehavior: Clip.antiAlias,
    builder: (BuildContext sheetCtx) => ConstrainedBox(
      constraints: BoxConstraints(
        maxHeight: MediaQuery.sizeOf(sheetCtx).height * maxHeightFactor,
      ),
      child: builder(sheetCtx),
    ),
  );
}
