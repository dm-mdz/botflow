// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../shared/state/account_state.dart';
import '../shared/state/app_providers.dart';
import '../shared/state/cluster_state.dart';
import '../shared/theme/bf_ui_primitives.dart';
import '../shared/widgets/approval_library_widgets.dart';
import '../shared/widgets/enroll_screen.dart';
import '../shared/widgets/interaction_host.dart';
import 'phone/phone_shell.dart';

/// Mobile portable shell (`BF-619` Option A):
/// - Unpaired accounts show standalone [EnrollScreen].
/// - Paired accounts render [PhoneShell] wrapped in [InteractionHost] so
///   registered interaction plugins (`takeover`, `secure_input`, `acp_perm`,
///   `task_decision`, `elicitation`) work seamlessly.
class AdaptiveShell extends ConsumerWidget {
  const AdaptiveShell({super.key});

  @override
  Widget build(BuildContext context, WidgetRef ref) {
    final AccountState account = ref.watch(accountProvider);
    if (!account.enrolled) {
      final bool isDark = BfPalette.isDark(context);
      return Scaffold(
        key: const Key('unpaired_onboarding_scaffold'),
        backgroundColor: BfPalette.bg(isDark),
        body: const SafeArea(
          child: EnrollScreen(standalone: true),
        ),
      );
    }

    final ClusterState cluster = ref.watch(clusterProvider);

    return InteractionHost(
      child: Column(
        children: <Widget>[
          PrimaryUnreachableBanner(
            visible: cluster.primaryUnreachableBannerVisible,
            countdownSeconds: cluster.failoverCountdownSeconds,
            onInspectDevices: () {
              ref.read(phoneTabIndexProvider.notifier).state = 4;
            },
          ),
          const Expanded(
            child: PhoneShell(),
          ),
        ],
      ),
    );
  }
}
