// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../services/app_updater.dart';
import '../state/app_providers.dart';
import '../theme/bf_ui_primitives.dart';

/// Compact About / Version + "检查更新" card shared by Phone drawer & Phone settings.
class AppVersionUpdateCard extends ConsumerStatefulWidget {
  const AppVersionUpdateCard({
    super.key,
    this.currentVersion = botflowAppVersion,
  });

  final String currentVersion;

  @override
  ConsumerState<AppVersionUpdateCard> createState() =>
      _AppVersionUpdateCardState();
}

class _AppVersionUpdateCardState extends ConsumerState<AppVersionUpdateCard>
    with SingleTickerProviderStateMixin {
  late final AnimationController _spinCtrl;
  bool _checking = false;
  AppUpdateCheckResult? _result;
  String? _actionHint;

  @override
  void initState() {
    super.initState();
    _spinCtrl = AnimationController(
      vsync: this,
      duration: const Duration(milliseconds: 900),
    );
  }

  @override
  void dispose() {
    _spinCtrl.dispose();
    super.dispose();
  }

  Future<void> _checkUpdates() async {
    if (_checking) {
      return;
    }
    _spinCtrl.repeat();
    setState(() {
      _checking = true;
      _actionHint = null;
    });
    final AppUpdateCheckResult res;
    try {
      res = await ref.read(appUpdateCheckerProvider)(
        currentVersion: widget.currentVersion,
      );
    } finally {
      _spinCtrl
        ..stop()
        ..reset();
    }
    if (!mounted) {
      return;
    }
    setState(() {
      _checking = false;
      _result = res;
    });
  }

  Future<void> _openOrCopyReleaseUrl(String url) async {
    final String target = url.trim();
    if (target.isEmpty) {
      return;
    }
    bool opened = false;
    try {
      opened = await ref.read(externalUrlChannelProvider).openUrl(target);
    } on Object {
      opened = false;
    }
    if (!opened) {
      try {
        await Clipboard.setData(ClipboardData(text: target));
      } on Object {
        // Ignore platform clipboard unavailability in headless environments.
      }
    }
    if (!mounted) {
      return;
    }
    setState(() {
      _actionHint = opened ? '已在浏览器打开下载页' : '下载链接已复制，请在浏览器打开';
    });
  }

  Future<void> _copyReleaseUrl(String url) async {
    final String target = url.trim();
    if (target.isEmpty) {
      return;
    }
    try {
      await Clipboard.setData(ClipboardData(text: target));
    } on Object {
      // Ignore platform clipboard unavailability in headless environments.
    }
    if (!mounted) {
      return;
    }
    setState(() {
      _actionHint = '下载链接已复制';
    });
  }

  @override
  Widget build(BuildContext context) {
    final bool isDark = BfPalette.isDark(context);
    final Color primaryFg = BfPalette.textPrimary(isDark);
    final Color secondaryFg = BfPalette.textSecondary(isDark);
    final Color borderColor = BfPalette.border(isDark);
    final AppUpdateCheckResult? res = _result;
    final AppUpdateProvider activeProvider =
        res?.provider ?? ref.watch(appUpdateProviderKindProvider);
    final String channelSubtitle = activeProvider == AppUpdateProvider.gitea
        ? '本地版本更新通道'
        : 'GitHub Releases 开源更新通道';

    return BfSurfaceCard(
      key: const Key('app_version_update_card'),
      darkMode: isDark,
      borderRadius: 16,
      padding: const EdgeInsets.symmetric(horizontal: 13, vertical: 11),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          Row(
            children: <Widget>[
              Expanded(
                child: Column(
                  crossAxisAlignment: CrossAxisAlignment.start,
                  children: <Widget>[
                    Text(
                      'BotFlow v${widget.currentVersion}',
                      key: const Key('app_version_label'),
                      style: TextStyle(
                        fontSize: 13,
                        fontWeight: FontWeight.w700,
                        color: primaryFg,
                      ),
                    ),
                    const SizedBox(height: 2),
                    Text(
                      channelSubtitle,
                      key: const Key('app_update_channel_subtitle'),
                      style: TextStyle(fontSize: 11, color: secondaryFg),
                    ),
                  ],
                ),
              ),
              Tooltip(
                message: _checking ? '正在检查更新…' : '检查更新',
                child: IconButton(
                  key: const Key('check_update_btn'),
                  visualDensity: VisualDensity.compact,
                  constraints: const BoxConstraints.tightFor(
                    width: 34,
                    height: 34,
                  ),
                  padding: EdgeInsets.zero,
                  style: IconButton.styleFrom(
                    side: BorderSide(color: borderColor),
                    shape: RoundedRectangleBorder(
                      borderRadius: BorderRadius.circular(10),
                    ),
                  ),
                  onPressed: _checking ? null : _checkUpdates,
                  icon: RotationTransition(
                    turns: _spinCtrl,
                    child: BfLinearIcon(
                      BfIconKind.refresh,
                      size: 15,
                      color: _checking ? BfPalette.brandOrange : primaryFg,
                    ),
                  ),
                ),
              ),
            ],
          ),
          if (res != null) ...<Widget>[
            const SizedBox(height: 8),
            Divider(color: borderColor, height: 1),
            const SizedBox(height: 8),
            if (res.status == AppUpdateStatus.upToDate)
              Row(
                key: const Key('update_status_up_to_date'),
                children: <Widget>[
                  const BfLinearIcon(
                    BfIconKind.check,
                    size: 14,
                    color: BfPalette.emeraldBright,
                  ),
                  const SizedBox(width: 6),
                  Expanded(
                    child: Text(
                      '已是最新版本（v${res.currentVersion}）',
                      style: TextStyle(
                        fontSize: 12,
                        fontWeight: FontWeight.w600,
                        color: primaryFg,
                      ),
                    ),
                  ),
                ],
              )
            else if (res.status == AppUpdateStatus.updateAvailable)
              Column(
                key: const Key('update_status_available'),
                crossAxisAlignment: CrossAxisAlignment.start,
                children: <Widget>[
                  Text(
                    '发现新版本 v${res.latestVersion}',
                    style: const TextStyle(
                      fontSize: 12.5,
                      fontWeight: FontWeight.w700,
                      color: BfPalette.sky,
                    ),
                  ),
                  if (res.notes.isNotEmpty) ...<Widget>[
                    const SizedBox(height: 4),
                    Text(
                      res.notes,
                      key: const Key('update_release_notes'),
                      maxLines: 4,
                      overflow: TextOverflow.ellipsis,
                      style: TextStyle(
                        fontSize: 11.5,
                        height: 1.4,
                        color: secondaryFg,
                      ),
                    ),
                  ],
                  if (res.releaseUrl.trim().isNotEmpty) ...<Widget>[
                    const SizedBox(height: 8),
                    Wrap(
                      spacing: 8,
                      runSpacing: 6,
                      children: <Widget>[
                        FilledButton.tonalIcon(
                          key: const Key('update_open_release_btn'),
                          style: FilledButton.styleFrom(
                            visualDensity: VisualDensity.compact,
                          ),
                          onPressed: () =>
                              _openOrCopyReleaseUrl(res.releaseUrl),
                          icon: const Icon(Icons.open_in_new, size: 14),
                          label: const Text('前往下载'),
                        ),
                        OutlinedButton.icon(
                          key: const Key('update_copy_release_btn'),
                          style: OutlinedButton.styleFrom(
                            visualDensity: VisualDensity.compact,
                          ),
                          onPressed: () => _copyReleaseUrl(res.releaseUrl),
                          icon: const Icon(Icons.copy_outlined, size: 13.5),
                          label: const Text('复制链接'),
                        ),
                      ],
                    ),
                  ],
                ],
              )
            else if (res.status == AppUpdateStatus.error)
              Column(
                key: const Key('update_status_error'),
                crossAxisAlignment: CrossAxisAlignment.start,
                children: <Widget>[
                  Row(
                    crossAxisAlignment: CrossAxisAlignment.start,
                    children: <Widget>[
                      const Padding(
                        padding: EdgeInsets.only(top: 1),
                        child: BfLinearIcon(
                          BfIconKind.alertCircle,
                          size: 14,
                          color: BfPalette.amber,
                        ),
                      ),
                      const SizedBox(width: 6),
                      Expanded(
                        child: Text(
                          res.errorMessage.isNotEmpty
                              ? res.errorMessage
                              : '检查更新失败，请稍后重试',
                          style: TextStyle(fontSize: 12, color: secondaryFg),
                        ),
                      ),
                    ],
                  ),
                  const SizedBox(height: 8),
                  Wrap(
                    spacing: 8,
                    runSpacing: 6,
                    children: <Widget>[
                      if (res.errorCode == AppUpdateErrorCode.loginRequired &&
                          res.releaseUrl.trim().isNotEmpty) ...<Widget>[
                        FilledButton.tonalIcon(
                          key: const Key('update_open_local_releases_btn'),
                          style: FilledButton.styleFrom(
                            visualDensity: VisualDensity.compact,
                          ),
                          onPressed: () =>
                              _openOrCopyReleaseUrl(res.releaseUrl),
                          icon: const Icon(Icons.open_in_new, size: 14),
                          label: const Text('打开版本页'),
                        ),
                        OutlinedButton.icon(
                          key: const Key('update_copy_local_releases_btn'),
                          style: OutlinedButton.styleFrom(
                            visualDensity: VisualDensity.compact,
                          ),
                          onPressed: () => _copyReleaseUrl(res.releaseUrl),
                          icon: const Icon(Icons.copy_outlined, size: 13.5),
                          label: const Text('复制链接'),
                        ),
                      ],
                      OutlinedButton.icon(
                        key: const Key('update_retry_btn'),
                        style: OutlinedButton.styleFrom(
                          visualDensity: VisualDensity.compact,
                        ),
                        onPressed: _checking ? null : _checkUpdates,
                        icon: BfLinearIcon(
                          BfIconKind.refresh,
                          size: 13,
                          color: primaryFg,
                        ),
                        label: const Text('重试'),
                      ),
                    ],
                  ),
                ],
              ),
          ],
          if (_actionHint != null) ...<Widget>[
            const SizedBox(height: 6),
            Text(
              _actionHint!,
              key: const Key('update_action_hint'),
              style: TextStyle(fontSize: 11, color: secondaryFg),
            ),
          ],
        ],
      ),
    );
  }
}
