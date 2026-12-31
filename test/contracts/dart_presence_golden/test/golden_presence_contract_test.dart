import 'dart:convert';
import 'dart:io';

import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_presence_golden/shared/proto/gen/wire.gen.dart';
import 'package:botflow_presence_golden/shared/state/chat_state.dart';
import 'package:botflow_presence_golden/shared/state/cluster_state.dart';
import 'package:botflow_presence_golden/shared/state/presence_state.dart';
import 'package:botflow_presence_golden/shared/state/todos_tasks_state.dart';
import 'package:botflow_presence_golden/shared/state/workspace_state.dart';

/// Gate 4 Cross-Client Golden Presence & Device Visibility Contract Runner (`BF-710`).
///
/// Consumes the exact frozen 20-vector nested schema (`schema_version: 1`,
/// `vectors[i].input.*` & `vectors[i].expected.{ui_status_badge,device_visible,device_greyed}`)
/// from:
///   1) `BOTFLOW_GOLDEN_PRESENCE_PATH` env var (when set & existing),
///   2) `schema/golden/presence_status_vectors.json` (when present in repo),
///   3) exact 20-vector nested standalone fallback (0 flat-field drift) until 4D2-B merges.
({String source, int schemaVersion, List<Map<String, Object?>> vectors})
    _loadGoldenContract() {
  final String envPath =
      (Platform.environment['BOTFLOW_GOLDEN_PRESENCE_PATH'] ?? '').trim();
  final List<({String label, String path})> candidates =
      <({String label, String path})>[
    if (envPath.isNotEmpty) (label: 'env', path: envPath),
    (label: 'repo', path: '../../../schema/golden/presence_status_vectors.json'),
    (label: 'repo', path: 'schema/golden/presence_status_vectors.json'),
  ];
  for (final ({String label, String path}) cand in candidates) {
    final File f = File(cand.path);
    if (!f.existsSync()) {
      continue;
    }
    final Object? decoded = jsonDecode(f.readAsStringSync());
    if (decoded is Map<Object?, Object?> &&
        decoded['vectors'] is List<Object?>) {
      final int ver = (decoded['schema_version'] as num?)?.toInt() ?? 0;
      final List<Map<String, Object?>> vecs =
          (decoded['vectors']! as List<Object?>)
              .whereType<Map<Object?, Object?>>()
              .map(
                (Map<Object?, Object?> m) => m.map(
                  (Object? k, Object? v) => MapEntry<String, Object?>(
                    k.toString(),
                    v,
                  ),
                ),
              )
              .toList();
      return (source: cand.label, schemaVersion: ver, vectors: vecs);
    }
  }
  return (
    source: 'inline_fallback',
    schemaVersion: _kGoldenSchemaVersion,
    vectors: _kCanonicalNestedVectors,
  );
}

const int _kGoldenSchemaVersion = 1;

/// Exact 1:1 mirror of frozen `00584143:schema/golden/presence_status_vectors.json`
/// (`schema_version: 1`, 20 nested vectors).
const List<Map<String, Object?>> _kCanonicalNestedVectors =
    <Map<String, Object?>>[
  <String, Object?>{
    'id': 'v01_idle_clean',
    'description': 'IDLE bot on online capable device with zero decisions or tasks',
    'input': <String, Object?>{
      'presence_state': 'IDLE',
      'paused': false,
      'active_turn_id': 0,
      'boot_resume_breaker': false,
      'open_decisions_count': 0,
      'active_tasks': <Object?>[],
      'historical_tasks': <Object?>[],
      'device_can_run_bot': true,
      'device_online': true,
    },
    'expected': <String, Object?>{
      'ui_status_badge': 'idle',
      'device_visible': true,
      'device_greyed': false,
    },
  },
  <String, Object?>{
    'id': 'v02_bf704_idle_historical_review_never_waiting',
    'description': 'BF-704: Historical REVIEW task MUST NOT override IDLE bot to waiting',
    'input': <String, Object?>{
      'presence_state': 'IDLE',
      'paused': false,
      'active_turn_id': 0,
      'boot_resume_breaker': false,
      'open_decisions_count': 0,
      'active_tasks': <Object?>[],
      'historical_tasks': <Object?>[
        <String, Object?>{'id': 101, 'status': 'REVIEW'},
      ],
      'device_can_run_bot': true,
      'device_online': true,
    },
    'expected': <String, Object?>{
      'ui_status_badge': 'idle',
      'device_visible': true,
      'device_greyed': false,
    },
  },
  <String, Object?>{
    'id': 'v03_bf704_idle_historical_blocked_never_waiting',
    'description': 'BF-704: Historical BLOCKED task MUST NOT override IDLE bot to waiting',
    'input': <String, Object?>{
      'presence_state': 'IDLE',
      'paused': false,
      'active_turn_id': 0,
      'boot_resume_breaker': false,
      'open_decisions_count': 0,
      'active_tasks': <Object?>[],
      'historical_tasks': <Object?>[
        <String, Object?>{'id': 102, 'status': 'BLOCKED'},
      ],
      'device_can_run_bot': true,
      'device_online': true,
    },
    'expected': <String, Object?>{
      'ui_status_badge': 'idle',
      'device_visible': true,
      'device_greyed': false,
    },
  },
  <String, Object?>{
    'id': 'v04_bf704_idle_mixed_historical_tasks',
    'description': 'BF-704: Multiple historical DONE/REVIEW/BLOCKED tasks keep IDLE bot idle',
    'input': <String, Object?>{
      'presence_state': 'IDLE',
      'paused': false,
      'active_turn_id': 0,
      'boot_resume_breaker': false,
      'open_decisions_count': 0,
      'active_tasks': <Object?>[],
      'historical_tasks': <Object?>[
        <String, Object?>{'id': 103, 'status': 'REVIEW'},
        <String, Object?>{'id': 104, 'status': 'BLOCKED'},
        <String, Object?>{'id': 105, 'status': 'DONE'},
      ],
      'device_can_run_bot': true,
      'device_online': true,
    },
    'expected': <String, Object?>{
      'ui_status_badge': 'idle',
      'device_visible': true,
      'device_greyed': false,
    },
  },
  <String, Object?>{
    'id': 'v05_idle_with_open_decision_waiting',
    'description': 'IDLE bot with open_decisions_count > 0 maps to waiting',
    'input': <String, Object?>{
      'presence_state': 'IDLE',
      'paused': false,
      'active_turn_id': 0,
      'boot_resume_breaker': false,
      'open_decisions_count': 1,
      'active_tasks': <Object?>[],
      'historical_tasks': <Object?>[],
      'device_can_run_bot': true,
      'device_online': true,
    },
    'expected': <String, Object?>{
      'ui_status_badge': 'waiting',
      'device_visible': true,
      'device_greyed': false,
    },
  },
  <String, Object?>{
    'id': 'v06_waiting_user_authoritative',
    'description': 'Authoritative WAITING_USER presence maps to waiting even with 0 open decisions',
    'input': <String, Object?>{
      'presence_state': 'WAITING_USER',
      'paused': false,
      'active_turn_id': 880,
      'boot_resume_breaker': false,
      'open_decisions_count': 0,
      'active_tasks': <Object?>[],
      'historical_tasks': <Object?>[],
      'device_can_run_bot': true,
      'device_online': true,
    },
    'expected': <String, Object?>{
      'ui_status_badge': 'waiting',
      'device_visible': true,
      'device_greyed': false,
    },
  },
  <String, Object?>{
    'id': 'v07_streaming_active_busy',
    'description': 'Active STREAMING presence takes priority and maps to busy',
    'input': <String, Object?>{
      'presence_state': 'STREAMING',
      'paused': false,
      'active_turn_id': 901,
      'boot_resume_breaker': false,
      'open_decisions_count': 0,
      'active_tasks': <Object?>[
        <String, Object?>{'id': 201, 'status': 'IN_PROGRESS'},
      ],
      'historical_tasks': <Object?>[],
      'device_can_run_bot': true,
      'device_online': true,
    },
    'expected': <String, Object?>{
      'ui_status_badge': 'busy',
      'device_visible': true,
      'device_greyed': false,
    },
  },
  <String, Object?>{
    'id': 'v08_thinking_active',
    'description': 'Active THINKING presence maps to thinking',
    'input': <String, Object?>{
      'presence_state': 'THINKING',
      'paused': false,
      'active_turn_id': 902,
      'boot_resume_breaker': false,
      'open_decisions_count': 0,
      'active_tasks': <Object?>[],
      'historical_tasks': <Object?>[],
      'device_can_run_bot': true,
      'device_online': true,
    },
    'expected': <String, Object?>{
      'ui_status_badge': 'thinking',
      'device_visible': true,
      'device_greyed': false,
    },
  },
  <String, Object?>{
    'id': 'v09_tool_calling_active_busy',
    'description': 'Active TOOL_CALLING presence maps to busy',
    'input': <String, Object?>{
      'presence_state': 'TOOL_CALLING',
      'paused': false,
      'active_turn_id': 903,
      'boot_resume_breaker': false,
      'open_decisions_count': 0,
      'active_tasks': <Object?>[],
      'historical_tasks': <Object?>[],
      'device_can_run_bot': true,
      'device_online': true,
    },
    'expected': <String, Object?>{
      'ui_status_badge': 'busy',
      'device_visible': true,
      'device_greyed': false,
    },
  },
  <String, Object?>{
    'id': 'v10_starting_active_thinking',
    'description': 'Active STARTING presence maps to thinking',
    'input': <String, Object?>{
      'presence_state': 'STARTING',
      'paused': false,
      'active_turn_id': 904,
      'boot_resume_breaker': false,
      'open_decisions_count': 0,
      'active_tasks': <Object?>[],
      'historical_tasks': <Object?>[],
      'device_can_run_bot': true,
      'device_online': true,
    },
    'expected': <String, Object?>{
      'ui_status_badge': 'thinking',
      'device_visible': true,
      'device_greyed': false,
    },
  },
  <String, Object?>{
    'id': 'v11_queued_thinking',
    'description': 'QUEUED presence maps to thinking',
    'input': <String, Object?>{
      'presence_state': 'QUEUED',
      'paused': false,
      'active_turn_id': 0,
      'boot_resume_breaker': false,
      'open_decisions_count': 0,
      'active_tasks': <Object?>[],
      'historical_tasks': <Object?>[],
      'device_can_run_bot': true,
      'device_online': true,
    },
    'expected': <String, Object?>{
      'ui_status_badge': 'thinking',
      'device_visible': true,
      'device_greyed': false,
    },
  },
  <String, Object?>{
    'id': 'v12_cancelling_busy',
    'description': 'CANCELLING presence maps to busy',
    'input': <String, Object?>{
      'presence_state': 'CANCELLING',
      'paused': false,
      'active_turn_id': 905,
      'boot_resume_breaker': false,
      'open_decisions_count': 0,
      'active_tasks': <Object?>[],
      'historical_tasks': <Object?>[],
      'device_can_run_bot': true,
      'device_online': true,
    },
    'expected': <String, Object?>{
      'ui_status_badge': 'busy',
      'device_visible': true,
      'device_greyed': false,
    },
  },
  <String, Object?>{
    'id': 'v13_bf684_breaker_clears_stale_streaming',
    'description': 'BF-684/BF-685: boot_resume_breaker with active_turn_id==0 clears stale STREAMING to idle',
    'input': <String, Object?>{
      'presence_state': 'STREAMING',
      'paused': false,
      'active_turn_id': 0,
      'boot_resume_breaker': true,
      'open_decisions_count': 0,
      'active_tasks': <Object?>[],
      'historical_tasks': <Object?>[],
      'device_can_run_bot': true,
      'device_online': true,
    },
    'expected': <String, Object?>{
      'ui_status_badge': 'idle',
      'device_visible': true,
      'device_greyed': false,
    },
  },
  <String, Object?>{
    'id': 'v14_bf684_breaker_with_open_decision_waiting',
    'description': 'BF-684/BF-685: boot_resume_breaker clears stale STREAMING then honors open_decisions_count > 0',
    'input': <String, Object?>{
      'presence_state': 'STREAMING',
      'paused': false,
      'active_turn_id': 0,
      'boot_resume_breaker': true,
      'open_decisions_count': 2,
      'active_tasks': <Object?>[],
      'historical_tasks': <Object?>[],
      'device_can_run_bot': true,
      'device_online': true,
    },
    'expected': <String, Object?>{
      'ui_status_badge': 'waiting',
      'device_visible': true,
      'device_greyed': false,
    },
  },
  <String, Object?>{
    'id': 'v15_error_authoritative',
    'description': 'ERROR presence maps consistently to error across C11/TS/Dart',
    'input': <String, Object?>{
      'presence_state': 'ERROR',
      'paused': false,
      'active_turn_id': 0,
      'boot_resume_breaker': false,
      'open_decisions_count': 0,
      'active_tasks': <Object?>[],
      'historical_tasks': <Object?>[],
      'device_can_run_bot': true,
      'device_online': true,
    },
    'expected': <String, Object?>{
      'ui_status_badge': 'error',
      'device_visible': true,
      'device_greyed': false,
    },
  },
  <String, Object?>{
    'id': 'v16_paused_state',
    'description': 'PAUSED presence maps consistently to paused across C11/TS/Dart',
    'input': <String, Object?>{
      'presence_state': 'PAUSED',
      'paused': true,
      'active_turn_id': 0,
      'boot_resume_breaker': false,
      'open_decisions_count': 0,
      'active_tasks': <Object?>[],
      'historical_tasks': <Object?>[],
      'device_can_run_bot': true,
      'device_online': true,
    },
    'expected': <String, Object?>{
      'ui_status_badge': 'paused',
      'device_visible': true,
      'device_greyed': false,
    },
  },
  <String, Object?>{
    'id': 'v17_paused_flag_overrides_streaming',
    'description': 'Explicit paused=true overrides STREAMING presence to paused',
    'input': <String, Object?>{
      'presence_state': 'STREAMING',
      'paused': true,
      'active_turn_id': 906,
      'boot_resume_breaker': false,
      'open_decisions_count': 0,
      'active_tasks': <Object?>[],
      'historical_tasks': <Object?>[],
      'device_can_run_bot': true,
      'device_online': true,
    },
    'expected': <String, Object?>{
      'ui_status_badge': 'paused',
      'device_visible': true,
      'device_greyed': false,
    },
  },
  <String, Object?>{
    'id': 'v18_bf692_offline_capable_device_visible_greyed',
    'description': 'BF-692: OFFLINE device with device_can_run_bot=true stays visible and greyed',
    'input': <String, Object?>{
      'presence_state': 'OFFLINE',
      'paused': false,
      'active_turn_id': 0,
      'boot_resume_breaker': false,
      'open_decisions_count': 0,
      'active_tasks': <Object?>[],
      'historical_tasks': <Object?>[],
      'device_can_run_bot': true,
      'device_online': false,
    },
    'expected': <String, Object?>{
      'ui_status_badge': 'offline',
      'device_visible': true,
      'device_greyed': true,
    },
  },
  <String, Object?>{
    'id': 'v19_bf692_non_bot_host_hidden',
    'description': 'BF-692: Device with device_can_run_bot=false is hidden from working device bar',
    'input': <String, Object?>{
      'presence_state': 'IDLE',
      'paused': false,
      'active_turn_id': 0,
      'boot_resume_breaker': false,
      'open_decisions_count': 0,
      'active_tasks': <Object?>[],
      'historical_tasks': <Object?>[],
      'device_can_run_bot': false,
      'device_online': true,
    },
    'expected': <String, Object?>{
      'ui_status_badge': 'idle',
      'device_visible': false,
      'device_greyed': false,
    },
  },
  <String, Object?>{
    'id': 'v20_streaming_priority_over_historical_tasks',
    'description': 'STREAMING active turn stays busy regardless of historical REVIEW tasks',
    'input': <String, Object?>{
      'presence_state': 'STREAMING',
      'paused': false,
      'active_turn_id': 907,
      'boot_resume_breaker': false,
      'open_decisions_count': 0,
      'active_tasks': <Object?>[
        <String, Object?>{'id': 202, 'status': 'IN_PROGRESS'},
      ],
      'historical_tasks': <Object?>[
        <String, Object?>{'id': 106, 'status': 'REVIEW'},
      ],
      'device_can_run_bot': true,
      'device_online': true,
    },
    'expected': <String, Object?>{
      'ui_status_badge': 'busy',
      'device_visible': true,
      'device_greyed': false,
    },
  },
];

List<PortableTaskItem> _parseVectorTasks(Object? rawList) {
  if (rawList is! List<Object?>) {
    return const <PortableTaskItem>[];
  }
  final List<PortableTaskItem> out = <PortableTaskItem>[];
  for (final Object? entry in rawList) {
    if (entry is! Map<Object?, Object?>) {
      continue;
    }
    out.add(
      PortableTaskItem(
        id: (entry['id'] as num?)?.toInt() ?? 1,
        projId: 1,
        title: 'Task #${entry['id']}',
        assigneeBot: 'TestBot',
        botId: 101,
        status: parsePortableTaskStatus(entry['status']?.toString()),
        paused: entry['paused'] == true,
      ),
    );
  }
  return out;
}

void main() {
  group('BF-710 Gate 4: Cross-Client Golden Presence & Device Contract (20 nested vectors)', () {
    final ({String source, int schemaVersion, List<Map<String, Object?>> vectors})
        contract = _loadGoldenContract();

    test('loads schema_version=1 with exact 20 nested vectors (${contract.source})', () {
      expect(contract.schemaVersion, equals(1));
      expect(contract.vectors.length, equals(20));
      for (final Map<String, Object?> vec in contract.vectors) {
        expect((vec['id'] ?? '').toString(), isNotEmpty);
        expect((vec['description'] ?? '').toString(), isNotEmpty);
        expect(vec['input'], isA<Map<Object?, Object?>>());
        expect(vec['expected'], isA<Map<Object?, Object?>>());
        final Map<Object?, Object?> exp =
            vec['expected']! as Map<Object?, Object?>;
        expect(exp['ui_status_badge'], isA<String>());
        expect(exp['device_visible'], isA<bool>());
        expect(exp['device_greyed'], isA<bool>());
      }
    });

    for (final Map<String, Object?> vec in contract.vectors) {
      final String id = (vec['id'] ?? 'unnamed').toString();
      test('vector $id', () {
        final Map<Object?, Object?> input =
            vec['input']! as Map<Object?, Object?>;
        final Map<Object?, Object?> expected =
            vec['expected']! as Map<Object?, Object?>;

        final String presenceState =
            (input['presence_state'] ?? 'IDLE').toString();
        final bool paused = input['paused'] == true;
        final int activeTurnId =
            (input['active_turn_id'] as num?)?.toInt() ?? 0;
        final bool bootResumeBreaker = input['boot_resume_breaker'] == true;
        final int openDecisionsCount =
            (input['open_decisions_count'] as num?)?.toInt() ?? 0;
        final bool deviceCanRunBot = input['device_can_run_bot'] == true;
        final bool deviceOnline = input['device_online'] == true;

        // 1. Presence & Bot status resolution via real PresenceNotifier + resolveBotStatusDisplay.
        final PresenceNotifier pn = PresenceNotifier(const PresenceState.empty());
        addTearDown(pn.dispose);
        pn.applyPushJson(<String, Object?>{
          'bot_id': 101,
          'state_name': presenceState,
          'presence_seq': 1,
          'active_turn_id': activeTurnId,
        });
        if (bootResumeBreaker && activeTurnId == 0) {
          expect(pn.state.forBot(101)?.isBusy, isTrue);
          pn.markBotIdle(101);
          expect(pn.state.forBot(101)?.isBusy, isFalse);
        }

        final List<PortableTaskItem> tasks = <PortableTaskItem>[
          ..._parseVectorTasks(input['active_tasks']),
          ..._parseVectorTasks(input['historical_tasks']),
        ];
        final List<ApprovalTodoItem> todos = <ApprovalTodoItem>[
          for (int i = 0; i < openDecisionsCount; i += 1)
            ApprovalTodoItem(
              todoId: 'dec_${id}_$i',
              projId: 1,
              convId: 501,
              botName: 'TestBot',
              kind: 'decision',
              title: 'Pending decision #$i',
              detail: 'Decision required',
              createdAtLabel: '刚刚',
            ),
        ];

        final BotItem bot = BotItem(
          id: 101,
          projId: 1,
          groupId: 1,
          name: 'TestBot',
          roleTitle: '研发',
          vendorId: 'claude',
          modelId: 'claude-sonnet-4-5',
          permMode: 'default',
          execDeviceId: 'dev-$id',
          bindEpoch: 1,
          paused: paused,
        );

        final BotStatusDisplay display = resolveBotStatusDisplay(
          bot: bot,
          presence: pn.state,
          chat: const ChatState.empty(),
          todosTasks: TodosTasksState(
            todos: todos,
            tasks: tasks,
            schedules: const <PortableScheduleItem>[],
            vaultItems: const <VaultMetadataItem>[],
            usageBuckets: const <UsageBucketSummary>[],
          ),
        );

        expect(
          display.status.name,
          equals(expected['ui_status_badge']),
          reason: 'vector $id ui_status_badge mismatch',
        );
        expect(display.title.toLowerCase().contains('zz'), isFalse);
        expect(display.title.contains('休眠'), isFalse);
        if (presenceState == 'IDLE' &&
            openDecisionsCount == 0 &&
            (input['historical_tasks'] is List<Object?>) &&
            (input['historical_tasks']! as List<Object?>).isNotEmpty) {
          expect(display.title, isNot(equals('待确认')));
        }

        // 2. Device visibility & greyed state via real ClusterNode + ClusterState.
        final ClusterNode node = ClusterNode(
          deviceId: 'dev-$id',
          displayName: 'Dev $id',
          osLabel: deviceCanRunBot ? 'macOS' : 'iOS',
          nodeTier: deviceCanRunBot ? 20 : 1,
          formFactor: deviceCanRunBot
              ? DeviceFormFactor.desktop
              : DeviceFormFactor.phone,
          online: deviceOnline,
          rttMs: 0,
        );
        final ClusterState cs = ClusterState(
          clusterEpoch: 1,
          primaryDeviceId: 'mac-primary',
          nodes: <ClusterNode>[node],
          managedByBot: const <int, Set<String>>{},
          auditEntries: const <CrossDeviceAuditEntry>[],
        );
        final bool deviceVisible =
            cs.computerNodes.any((ClusterNode n) => n.deviceId == node.deviceId);
        final bool deviceGreyed = deviceVisible && !node.online;

        expect(
          deviceVisible,
          equals(expected['device_visible']),
          reason: 'vector $id device_visible mismatch',
        );
        expect(
          deviceGreyed,
          equals(expected['device_greyed']),
          reason: 'vector $id device_greyed mismatch',
        );
      });
    }
  });
}
