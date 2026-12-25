import 'dart:convert';
import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../state/app_providers.dart';
import '../state/approvals_state.dart';
import '../state/interaction_registry.dart';
import '../theme/bf_ui_primitives.dart';
import 'desktop_modal_frame.dart';

const String _kVaultInvalidatedMsg = '该凭据请求已失效或已处理，请关闭后重新发起';
const String _kVaultSubmitFailedMsg = '凭据提交失败或连接已断开，请检查网络后重试';

/// 0x04 encrypted password vault dialog with immediate buffer zeroing,
/// live pending-todo invalidation guard, and `Future<bool>` error retention (`BF-746`).
class SecureInputVaultModal extends ConsumerStatefulWidget {
  const SecureInputVaultModal({
    super.key,
    required this.request,
    required this.actions,
  });

  final InteractionRequest request;
  final InteractionActions actions;

  @override
  ConsumerState<SecureInputVaultModal> createState() =>
      _SecureInputVaultModalState();
}

class _SecureInputVaultModalState extends ConsumerState<SecureInputVaultModal> {
  final TextEditingController _secretCtrl = TextEditingController();
  bool _submitting = false;
  late final bool _trackLiveTodo;
  String? _errorText;

  @override
  void initState() {
    super.initState();
    _trackLiveTodo =
        ref.read(approvalsProvider).todoById(widget.request.id) != null;
  }

  @override
  void dispose() {
    _secretCtrl.clear();
    _secretCtrl.dispose();
    super.dispose();
  }

  bool _isLiveTodoGone() {
    return _trackLiveTodo &&
        ref.read(approvalsProvider).todoById(widget.request.id) == null;
  }

  Future<void> _submit() async {
    if (_submitting) {
      return;
    }
    if (_isLiveTodoGone()) {
      _secretCtrl.clear();
      if (mounted) {
        setState(() => _errorText = _kVaultInvalidatedMsg);
      }
      return;
    }
    final String raw = _secretCtrl.text;
    _secretCtrl.clear();
    if (raw.isEmpty) {
      return;
    }
    setState(() {
      _submitting = true;
      _errorText = null;
    });
    final Uint8List bytes = Uint8List.fromList(utf8.encode(raw));
    bool ok = false;
    try {
      final Future<bool> Function(
        InteractionRequest req,
        String label,
        Uint8List secretBytes,
      )? handler = widget.actions.onSubmitSecureVault;
      if (handler != null) {
        ok = await handler(
          widget.request,
          widget.request.title.isNotEmpty ? widget.request.title : '安全凭据',
          bytes,
        );
      }
    } on Object {
      ok = false;
    } finally {
      bytes.fillRange(0, bytes.length, 0);
      if (mounted) {
        setState(() {
          _submitting = false;
          if (!ok) {
            _errorText = _isLiveTodoGone()
                ? _kVaultInvalidatedMsg
                : _kVaultSubmitFailedMsg;
          }
        });
      }
    }
    if (ok && mounted) {
      Navigator.of(context).pop();
    }
  }

  void _closeDialog() {
    _secretCtrl.clear();
    Navigator.of(context).pop();
    widget.actions.onDismiss?.call();
  }

  @override
  Widget build(BuildContext context) {
    final bool liveStillPending = ref.watch(
      approvalsProvider.select(
        (ApprovalsState s) => s.todoById(widget.request.id) != null,
      ),
    );
    ref.listen<bool>(
      approvalsProvider.select(
        (ApprovalsState s) => s.todoById(widget.request.id) != null,
      ),
      (bool? previous, bool next) {
        if (_trackLiveTodo && !_submitting && !next) {
          _secretCtrl.clear();
          if (mounted) {
            setState(() => _errorText = _kVaultInvalidatedMsg);
          }
        }
      },
    );

    final bool isInvalidated =
        _trackLiveTodo && !_submitting && !liveStillPending;
    final String? displayError =
        isInvalidated ? _kVaultInvalidatedMsg : _errorText;

    return BfDesktopModalFrame(
      key: Key('interaction_secure_modal_${widget.request.id}'),
      title: '密码保险箱 · ${widget.request.title}',
      maxWidth: 440,
      onClose: _closeDialog,
      actions: <Widget>[
        BfModalButton.secondary(
          label: '取消',
          onPressed: _closeDialog,
        ),
        BfModalButton.primary(
          key: Key('interaction_secure_submit_${widget.request.id}'),
          label: _submitting ? '提交中…' : '加密提交',
          onPressed: (_submitting || isInvalidated) ? null : _submit,
        ),
      ],
      child: Column(
        mainAxisSize: MainAxisSize.min,
        crossAxisAlignment: CrossAxisAlignment.stretch,
        children: <Widget>[
          TextField(
            key: Key('interaction_secure_field_${widget.request.id}'),
            controller: _secretCtrl,
            enabled: !_submitting && !isInvalidated,
            obscureText: true,
            enableSuggestions: false,
            autocorrect: false,
            decoration: const InputDecoration(
              labelText: '输入敏感凭据（0x04 加密提交后自动擦零）',
              border: OutlineInputBorder(),
              isDense: true,
            ),
          ),
          if (displayError != null && displayError.isNotEmpty) ...<Widget>[
            const SizedBox(height: 8),
            Text(
              displayError,
              key: Key('interaction_secure_error_${widget.request.id}'),
              style: const TextStyle(
                fontSize: 12,
                color: BfPalette.rose,
              ),
            ),
          ],
        ],
      ),
    );
  }
}
