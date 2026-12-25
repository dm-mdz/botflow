import 'dart:convert';
import 'dart:typed_data';

import 'package:crypto/crypto.dart';

import '../../plat/qr_scanner_channel.dart';

/// Pure-Dart RFC 8032 Ed25519 (SHA-512 over twisted Edwards curve25519)
/// verifier & signer.
///
/// Synchronous by design so it directly satisfies both [Ed25519Verifier]
/// (`PrimaryConnector` failover notices) and [QrSignatureVerifier]
/// (`QrScannerChannel` pairing QRs), matching C11 `dm_crypto_ed25519_sign`
/// / `dm_crypto_ed25519_verify` byte-for-byte.
abstract final class Ed25519Crypto {
  static const int publicKeyLength = 32;
  static const int signatureLength = 64;
  static const int seedLength = 32;

  // Curve25519 prime p = 2^255 - 19
  static final BigInt _p = (BigInt.one << 255) - BigInt.from(19);
  // Group order L = 2^252 + 27742317777372353535851937790883648493
  static final BigInt _l = (BigInt.one << 252) +
      BigInt.parse('27742317777372353535851937790883648493');
  // Curve constant d = -121665 / 121666 mod p
  static final BigInt _d =
      (_mod(-BigInt.from(121665)) * _modInv(BigInt.from(121666))) % _p;
  // Square root of -1 mod p: 2^((p-1)/4) mod p
  static final BigInt _iVal =
      BigInt.two.modPow((_p - BigInt.one) >> 2, _p);

  static final _ExtPoint _basePoint = _makeBasePoint();

  static _ExtPoint _makeBasePoint() {
    final BigInt by =
        (BigInt.from(4) * _modInv(BigInt.from(5))) % _p;
    final BigInt bx = _recoverX(by, false)!;
    return _ExtPoint(bx, by, BigInt.one, (bx * by) % _p);
  }

  static BigInt _mod(BigInt a) {
    final BigInt r = a % _p;
    return r.isNegative ? r + _p : r;
  }

  static BigInt _modInv(BigInt a) => _mod(a).modPow(_p - BigInt.two, _p);

  static BigInt? _recoverX(BigInt y, bool sign) {
    if (y >= _p) {
      return null;
    }
    final BigInt y2 = (y * y) % _p;
    final BigInt u = _mod(y2 - BigInt.one);
    final BigInt v = _mod(_d * y2 + BigInt.one);
    final BigInt v3 = (v * v % _p) * v % _p;
    final BigInt v7 = (v3 * v3 % _p) * v % _p;
    // x = (u * v^3) * (u * v^7)^((p - 5) / 8) mod p
    BigInt x = (u * v3 % _p) *
        ((u * v7 % _p).modPow((_p - BigInt.from(5)) >> 3, _p)) %
        _p;
    final BigInt vx2 = (v * ((x * x) % _p)) % _p;
    if (vx2 != u) {
      if (vx2 == _mod(-u)) {
        x = (x * _iVal) % _p;
      } else {
        return null;
      }
    }
    if (x == BigInt.zero && sign) {
      return null;
    }
    if (x.isOdd != sign) {
      x = _p - x;
    }
    return x;
  }

  static _ExtPoint _pointAdd(_ExtPoint a, _ExtPoint b) {
    final BigInt a1 = _mod((a.y - a.x) * (b.y - b.x));
    final BigInt b1 = _mod((a.y + a.x) * (b.y + b.x));
    final BigInt c1 = _mod(BigInt.two * a.t * b.t * _d);
    final BigInt d1 = _mod(BigInt.two * a.z * b.z);
    final BigInt e = _mod(b1 - a1);
    final BigInt f = _mod(d1 - c1);
    final BigInt g = _mod(d1 + c1);
    final BigInt h = _mod(b1 + a1);
    return _ExtPoint(
      (e * f) % _p,
      (g * h) % _p,
      (f * g) % _p,
      (e * h) % _p,
    );
  }

  static _ExtPoint _scalarMult(_ExtPoint p, BigInt s) {
    _ExtPoint q = _ExtPoint.identity;
    _ExtPoint r = p;
    BigInt k = s;
    while (k > BigInt.zero) {
      if (k.isOdd) {
        q = _pointAdd(q, r);
      }
      r = _pointAdd(r, r);
      k >>= 1;
    }
    return q;
  }

  static _ExtPoint? _decodePoint(Uint8List bytes) {
    if (bytes.length != 32) {
      return null;
    }
    final bool sign = (bytes[31] & 0x80) != 0;
    final Uint8List copy = Uint8List.fromList(bytes);
    copy[31] &= 0x7F;
    final BigInt y = _fromLittleEndian(copy);
    final BigInt? x = _recoverX(y, sign);
    if (x == null) {
      return null;
    }
    return _ExtPoint(x, y, BigInt.one, (x * y) % _p);
  }

  static Uint8List _encodePoint(_ExtPoint pt) {
    final BigInt zInv = _modInv(pt.z);
    final BigInt x = (pt.x * zInv) % _p;
    final BigInt y = (pt.y * zInv) % _p;
    final Uint8List out = _toLittleEndian32(y);
    if (x.isOdd) {
      out[31] |= 0x80;
    }
    return out;
  }

  static BigInt _fromLittleEndian(Uint8List bytes) {
    BigInt acc = BigInt.zero;
    for (int i = bytes.length - 1; i >= 0; i -= 1) {
      acc = (acc << 8) | BigInt.from(bytes[i]);
    }
    return acc;
  }

  static Uint8List _toLittleEndian32(BigInt value) {
    final Uint8List out = Uint8List(32);
    BigInt v = value;
    for (int i = 0; i < 32; i += 1) {
      out[i] = (v & BigInt.from(0xFF)).toInt();
      v >>= 8;
    }
    return out;
  }

  static bool _pointsEqual(_ExtPoint a, _ExtPoint b) {
    if ((a.x * b.z - b.x * a.z) % _p != BigInt.zero) {
      return false;
    }
    if ((a.y * b.z - b.y * a.z) % _p != BigInt.zero) {
      return false;
    }
    return true;
  }

  /// Decodes even-length hex string (with optional colons/whitespace) into bytes.
  static Uint8List? decodeHex(String hex) {
    final String clean = hex.trim().replaceAll(':', '').replaceAll(' ', '');
    if (clean.isEmpty || clean.length.isOdd) {
      return null;
    }
    final Uint8List out = Uint8List(clean.length ~/ 2);
    for (int i = 0; i < out.length; i += 1) {
      final int? byte =
          int.tryParse(clean.substring(i * 2, i * 2 + 2), radix: 16);
      if (byte == null) {
        return null;
      }
      out[i] = byte;
    }
    return out;
  }

  /// Encodes bytes to lowercase hex string.
  static String encodeHex(Uint8List bytes) {
    const String digits = '0123456789abcdef';
    final StringBuffer sb = StringBuffer();
    for (final int b in bytes) {
      sb.write(digits[(b >> 4) & 0x0F]);
      sb.write(digits[b & 0x0F]);
    }
    return sb.toString();
  }

  /// Derives the 32-byte Ed25519 public key from a 32-byte RFC 8032 private seed.
  static Uint8List publicKeyFromSeed(Uint8List seed32) {
    if (seed32.length != seedLength) {
      throw ArgumentError.value(seed32.length, 'seed32', 'Must be 32 bytes');
    }
    final List<int> h = sha512.convert(seed32).bytes;
    final Uint8List clamped = Uint8List.fromList(h.sublist(0, 32));
    clamped[0] &= 248;
    clamped[31] &= 127;
    clamped[31] |= 64;
    final BigInt a = _fromLittleEndian(clamped);
    return _encodePoint(_scalarMult(_basePoint, a));
  }

  /// Signs [message] deterministically per RFC 8032 using a 32-byte [seed32].
  static Uint8List sign({
    required Uint8List seed32,
    required Uint8List message,
  }) {
    if (seed32.length != seedLength) {
      throw ArgumentError.value(seed32.length, 'seed32', 'Must be 32 bytes');
    }
    final List<int> h = sha512.convert(seed32).bytes;
    final Uint8List clamped = Uint8List.fromList(h.sublist(0, 32));
    clamped[0] &= 248;
    clamped[31] &= 127;
    clamped[31] |= 64;
    final BigInt a = _fromLittleEndian(clamped);
    final Uint8List pubKey = _encodePoint(_scalarMult(_basePoint, a));

    final Uint8List rInput = Uint8List(32 + message.length);
    rInput.setRange(0, 32, h.sublist(32, 64));
    rInput.setRange(32, rInput.length, message);
    final BigInt r =
        _fromLittleEndian(Uint8List.fromList(sha512.convert(rInput).bytes)) %
            _l;
    final Uint8List rEnc = _encodePoint(_scalarMult(_basePoint, r));

    final Uint8List kInput = Uint8List(64 + message.length);
    kInput.setRange(0, 32, rEnc);
    kInput.setRange(32, 64, pubKey);
    kInput.setRange(64, kInput.length, message);
    final BigInt k =
        _fromLittleEndian(Uint8List.fromList(sha512.convert(kInput).bytes)) %
            _l;
    final BigInt s = (r + k * a) % _l;
    final Uint8List sEnc = _toLittleEndian32(s);

    final Uint8List sig = Uint8List(signatureLength);
    sig.setRange(0, 32, rEnc);
    sig.setRange(32, 64, sEnc);
    return sig;
  }

  /// Verifies an RFC 8032 Ed25519 [signature] (64 bytes) over [message]
  /// against 32-byte [publicKey]. Strictly fail-closed on any malformed input.
  static bool verify({
    required Uint8List publicKey,
    required Uint8List message,
    required Uint8List signature,
  }) {
    if (publicKey.length != publicKeyLength ||
        signature.length != signatureLength) {
      return false;
    }
    final _ExtPoint? aPt = _decodePoint(publicKey);
    if (aPt == null) {
      return false;
    }
    final Uint8List rBytes = Uint8List.sublistView(signature, 0, 32);
    final Uint8List sBytes = Uint8List.sublistView(signature, 32, 64);
    final _ExtPoint? rPt = _decodePoint(rBytes);
    if (rPt == null) {
      return false;
    }
    final BigInt s = _fromLittleEndian(sBytes);
    if (s < BigInt.zero || s >= _l) {
      return false;
    }

    final Uint8List kInput = Uint8List(64 + message.length);
    kInput.setRange(0, 32, rBytes);
    kInput.setRange(32, 64, publicKey);
    kInput.setRange(64, kInput.length, message);
    final BigInt k =
        _fromLittleEndian(Uint8List.fromList(sha512.convert(kInput).bytes)) %
            _l;

    // Check [8][S]B == [8]R + [8][k]A (co-factored RFC 8032 equation)
    final _ExtPoint lhs = _scalarMult(_basePoint, s);
    final _ExtPoint rhs = _pointAdd(rPt, _scalarMult(aPt, k));
    return _pointsEqual(
      _scalarMult(lhs, BigInt.from(8)),
      _scalarMult(rhs, BigInt.from(8)),
    );
  }

  /// Matches `Ed25519Verifier` typedef in `primary_connector_types.dart`.
  static bool verifyHex({
    required Uint8List publicKey,
    required Uint8List message,
    required String signatureHex,
  }) {
    final Uint8List? sigBytes = decodeHex(signatureHex);
    if (sigBytes == null || sigBytes.length != signatureLength) {
      return false;
    }
    return verify(
      publicKey: publicKey,
      message: message,
      signature: sigBytes,
    );
  }

  /// Builds a fail-closed [QrSignatureVerifier] verifying Ed25519 signatures.
  ///
  /// When [trustedPublicKey] is absent or not 32 bytes, tries an embedded
  /// `pubkey=<64-hex>` only if [allowEmbeddedPublicKey] is explicitly true;
  /// otherwise strictly fails closed (`false`).
  static QrSignatureVerifier buildQrVerifier({
    Uint8List? trustedPublicKey,
  }) {
    final Uint8List? pinnedKey =
        (trustedPublicKey != null && trustedPublicKey.length == publicKeyLength)
            ? Uint8List.fromList(trustedPublicKey)
            : null;
    return (String canonicalPayload, String signatureHex) {
      if (pinnedKey == null || canonicalPayload.isEmpty) {
        return false;
      }
      final Uint8List? sigBytes = decodeHex(signatureHex);
      if (sigBytes == null || sigBytes.length != signatureLength) {
        return false;
      }
      return verify(
        publicKey: pinnedKey,
        message: Uint8List.fromList(utf8.encode(canonicalPayload)),
        signature: sigBytes,
      );
    };
  }
}

class _ExtPoint {
  const _ExtPoint(this.x, this.y, this.z, this.t);

  final BigInt x;
  final BigInt y;
  final BigInt z;
  final BigInt t;

  static final _ExtPoint identity =
      _ExtPoint(BigInt.zero, BigInt.one, BigInt.one, BigInt.zero);
}
