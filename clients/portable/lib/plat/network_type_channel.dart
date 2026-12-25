import 'package:flutter/services.dart';

/// Network transport categories reported by `botflow.native/network_type`.
enum PortableNetworkType {
  wifi,
  cellular,
  ethernet,
  none;

  static PortableNetworkType fromWire(String? raw) {
    switch (raw) {
      case 'wifi':
        return PortableNetworkType.wifi;
      case 'cellular':
        return PortableNetworkType.cellular;
      case 'ethernet':
        return PortableNetworkType.ethernet;
      default:
        return PortableNetworkType.none;
    }
  }
}

/// Unified native channel wrapper for `botflow.native/network_type`.
class NetworkTypeChannel {
  NetworkTypeChannel({MethodChannel? channel})
      : _channel = channel ?? const MethodChannel(channelName);

  static const String channelName = 'botflow.native/network_type';

  final MethodChannel _channel;

  Future<PortableNetworkType> getNetworkType() async {
    try {
      final String? raw = await _channel.invokeMethod<String>('getNetworkType');
      return PortableNetworkType.fromWire(raw);
    } on PlatformException {
      return PortableNetworkType.none;
    } on MissingPluginException {
      return PortableNetworkType.wifi;
    }
  }

  Future<bool> isCellular() async {
    final PortableNetworkType type = await getNetworkType();
    return type == PortableNetworkType.cellular;
  }
}
