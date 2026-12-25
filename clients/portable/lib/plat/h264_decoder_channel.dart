import 'package:flutter/services.dart';

/// Unified native channel wrapper for `botflow.native/h264_decoder`.
/// Tracks consecutive hardware decode failures and automatically sets
/// [needsJpegFallback] after [maxConsecutiveFailures] (3) failures.
class H264DecoderChannel {
  H264DecoderChannel({
    MethodChannel? channel,
    this.maxConsecutiveFailures = 3,
    this.onFallbackToJpeg,
  }) : _channel = channel ?? const MethodChannel(channelName);

  static const String channelName = 'botflow.native/h264_decoder';

  final MethodChannel _channel;
  final int maxConsecutiveFailures;
  final VoidCallback? onFallbackToJpeg;

  int? _textureId;
  int _consecutiveFailures = 0;
  bool _needsJpegFallback = false;

  int? get textureId => _textureId;
  int get consecutiveFailures => _consecutiveFailures;
  bool get needsJpegFallback => _needsJpegFallback;

  /// Initializes native hardware H.264 decoder (MediaCodec / VideoToolbox / AVCodecKit)
  /// and returns a Flutter external texture ID, or `null` if hardware decode is unavailable.
  Future<int?> init({
    required int width,
    required int height,
    required Uint8List sps,
    required Uint8List pps,
  }) async {
    try {
      final Object? result = await _channel.invokeMethod<Object?>(
        'init',
        <String, Object?>{
          'width': width,
          'height': height,
          'sps': sps,
          'pps': pps,
        },
      );
      if (result is int && result >= 0) {
        _textureId = result;
        _consecutiveFailures = 0;
        _needsJpegFallback = false;
        return result;
      }
      if (result is Map<Object?, Object?>) {
        final Object? tid = result['textureId'];
        if (tid is int && tid >= 0) {
          _textureId = tid;
          _consecutiveFailures = 0;
          _needsJpegFallback = false;
          return tid;
        }
      }
      _triggerJpegFallback();
      return null;
    } on PlatformException {
      _triggerJpegFallback();
      return null;
    } on MissingPluginException {
      _triggerJpegFallback();
      return null;
    }
  }

  /// Feeds one H.264 NALU frame to hardware decoder.
  /// After 3 consecutive failures, flips [needsJpegFallback] to `true`.
  Future<bool> decodeFrame({
    required Uint8List nalu,
    required int ptsUs,
    required int seq,
  }) async {
    if (_needsJpegFallback) {
      return false;
    }
    try {
      final bool? ok = await _channel.invokeMethod<bool>(
        'decodeFrame',
        <String, Object?>{
          'nalu': nalu,
          'ptsUs': ptsUs,
          'seq': seq,
        },
      );
      if (ok == true) {
        _consecutiveFailures = 0;
        return true;
      }
      _recordFailure();
      return false;
    } on PlatformException {
      _recordFailure();
      return false;
    } on MissingPluginException {
      _recordFailure();
      return false;
    }
  }

  Future<void> flush() async {
    try {
      await _channel.invokeMethod<void>('flush');
    } on PlatformException {
      // Ignore flush error during teardown.
    } on MissingPluginException {
      // Ignore in headless tests.
    }
  }

  Future<void> release() async {
    _textureId = null;
    try {
      await _channel.invokeMethod<void>('release');
    } on PlatformException {
      // Ignore release error during teardown.
    } on MissingPluginException {
      // Ignore in headless tests.
    }
  }

  void resetFallbackState() {
    _consecutiveFailures = 0;
    _needsJpegFallback = false;
  }

  void _recordFailure() {
    _consecutiveFailures += 1;
    if (_consecutiveFailures >= maxConsecutiveFailures && !_needsJpegFallback) {
      _triggerJpegFallback();
    }
  }

  void _triggerJpegFallback() {
    _needsJpegFallback = true;
    onFallbackToJpeg?.call();
  }
}
