import 'dart:convert';
import 'dart:io';
import 'dart:math' as math;
import 'dart:typed_data';
import 'package:crypto/crypto.dart';
import 'sg_models.dart';

class SgBoxPackResult {
  final String text;
  final int packetBytes;
  final int rawSize;
  final bool gzipped;
  final bool encrypted;
  final String sha256;
  final String name;

  const SgBoxPackResult({
    required this.text,
    required this.packetBytes,
    required this.rawSize,
    required this.gzipped,
    required this.encrypted,
    required this.sha256,
    required this.name,
  });
}

class SgBoxUnpackResult {
  final String format;
  final String name;
  final String kind; // text | file
  final Uint8List bytes;
  final int size;
  final String sha256;
  final String expectedSha256;
  final bool shaOk;
  final bool encrypted;
  final bool gzipped;
  final String? textPreview;

  const SgBoxUnpackResult({
    required this.format,
    required this.name,
    required this.kind,
    required this.bytes,
    required this.size,
    required this.sha256,
    required this.expectedSha256,
    required this.shaOk,
    required this.encrypted,
    required this.gzipped,
    required this.textPreview,
  });
}

/// 纯 Dart 标准 PBKDF2-HMAC-SHA256 + AES-256-GCM 与 SGBOX v1 封包编解码器。
/// 与 Web 控制台 / L25 离线解密页 (web_src/codec.js) 逐字节完全互通。
class SgBoxCodec {
  static const String beginMarker = '-----BEGIN SGBOX-----';
  static const String endMarker = '-----END SGBOX-----';
  static const int defaultIterations = 20000;

  static final Uint8List _sbox = Uint8List.fromList(const [
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
  ]);

  static const List<int> _rcon = [0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40];

  static Uint8List _randomBytes(int len) {
    final rng = math.Random.secure();
    final out = Uint8List(len);
    for (int i = 0; i < len; i++) {
      out[i] = rng.nextInt(256);
    }
    return out;
  }

  static Uint8List pbkdf2Sha256(
    Uint8List passwordBytes,
    Uint8List salt,
    int iterations, {
    int dkLen = 32,
  }) {
    final hmac = Hmac(sha256, passwordBytes);
    final blocks = (dkLen + 31) ~/ 32;
    final out = Uint8List(blocks * 32);
    final sb = Uint8List(salt.length + 4);
    sb.setRange(0, salt.length, salt);
    final sdv = ByteData.view(sb.buffer);

    for (int b = 1; b <= blocks; b++) {
      sdv.setUint32(salt.length, b, Endian.big);
      var u = Uint8List.fromList(hmac.convert(sb).bytes);
      final t = Uint8List.fromList(u);
      for (int i = 1; i < iterations; i++) {
        u = Uint8List.fromList(hmac.convert(u).bytes);
        for (int j = 0; j < 32; j++) {
          t[j] ^= u[j];
        }
      }
      out.setRange((b - 1) * 32, b * 32, t);
    }
    return Uint8List.sublistView(out, 0, dkLen);
  }

  static Uint8List _expandKey256(Uint8List key) {
    final rk = Uint8List(240);
    rk.setRange(0, 32, key);
    int rconIdx = 0;
    for (int i = 32; i < 240; i += 4) {
      int t0 = rk[i - 4];
      int t1 = rk[i - 3];
      int t2 = rk[i - 2];
      int t3 = rk[i - 1];
      if ((i & 31) == 0) {
        final tmp = t0;
        t0 = _sbox[t1] ^ _rcon[rconIdx++];
        t1 = _sbox[t2];
        t2 = _sbox[t3];
        t3 = _sbox[tmp];
      } else if ((i & 31) == 16) {
        t0 = _sbox[t0];
        t1 = _sbox[t1];
        t2 = _sbox[t2];
        t3 = _sbox[t3];
      }
      rk[i] = rk[i - 32] ^ t0;
      rk[i + 1] = rk[i - 31] ^ t1;
      rk[i + 2] = rk[i - 30] ^ t2;
      rk[i + 3] = rk[i - 29] ^ t3;
    }
    return rk;
  }

  static int _xtime(int a) => ((a << 1) ^ ((a & 0x80) != 0 ? 0x1b : 0)) & 0xff;

  static Uint8List _encryptBlock256(Uint8List rk, Uint8List inp) {
    final s = Uint8List(16);
    for (int i = 0; i < 16; i++) {
      s[i] = inp[i] ^ rk[i];
    }
    for (int r = 1; r <= 14; r++) {
      final b0 = _sbox[s[0]];
      final b1 = _sbox[s[5]];
      final b2 = _sbox[s[10]];
      final b3 = _sbox[s[15]];
      final b4 = _sbox[s[4]];
      final b5 = _sbox[s[9]];
      final b6 = _sbox[s[14]];
      final b7 = _sbox[s[3]];
      final b8 = _sbox[s[8]];
      final b9 = _sbox[s[13]];
      final b10 = _sbox[s[2]];
      final b11 = _sbox[s[7]];
      final b12 = _sbox[s[12]];
      final b13 = _sbox[s[1]];
      final b14 = _sbox[s[6]];
      final b15 = _sbox[s[11]];
      final off = r * 16;
      if (r < 14) {
        final cols = [
          [b0, b1, b2, b3],
          [b4, b5, b6, b7],
          [b8, b9, b10, b11],
          [b12, b13, b14, b15],
        ];
        for (int c = 0; c < 4; c++) {
          final col = cols[c];
          final a0 = col[0];
          final a1 = col[1];
          final a2 = col[2];
          final a3 = col[3];
          final t = a0 ^ a1 ^ a2 ^ a3;
          final ci = c * 4;
          s[ci] = (a0 ^ t ^ _xtime(a0 ^ a1)) ^ rk[off + ci];
          s[ci + 1] = (a1 ^ t ^ _xtime(a1 ^ a2)) ^ rk[off + ci + 1];
          s[ci + 2] = (a2 ^ t ^ _xtime(a2 ^ a3)) ^ rk[off + ci + 2];
          s[ci + 3] = (a3 ^ t ^ _xtime(a3 ^ a0)) ^ rk[off + ci + 3];
        }
      } else {
        final fin = [b0, b1, b2, b3, b4, b5, b6, b7, b8, b9, b10, b11, b12, b13, b14, b15];
        for (int i = 0; i < 16; i++) {
          s[i] = fin[i] ^ rk[off + i];
        }
      }
    }
    return s;
  }

  static Uint8List _gcmMul(Uint8List x, Uint8List y) {
    final z = Uint8List(16);
    final v = Uint8List.fromList(y);
    for (int i = 0; i < 128; i++) {
      if ((x[i >> 3] & (0x80 >> (i & 7))) != 0) {
        for (int j = 0; j < 16; j++) {
          z[j] ^= v[j];
        }
      }
      final lsb = v[15] & 1;
      for (int j = 15; j > 0; j--) {
        v[j] = ((v[j] >> 1) | ((v[j - 1] & 1) << 7)) & 0xff;
      }
      v[0] = (v[0] >> 1) & 0xff;
      if (lsb != 0) v[0] ^= 0xe1;
    }
    return z;
  }

  static Uint8List _ghash(Uint8List h, Uint8List aad, Uint8List ct) {
    var y = Uint8List(16);
    void feed(Uint8List buf) {
      for (int off = 0; off < buf.length; off += 16) {
        final blk = Uint8List(16);
        final end = math.min(off + 16, buf.length);
        blk.setRange(0, end - off, buf, off);
        for (int j = 0; j < 16; j++) {
          y[j] ^= blk[j];
        }
        y = _gcmMul(y, h);
      }
    }

    if (aad.isNotEmpty) feed(aad);
    if (ct.isNotEmpty) feed(ct);
    final lenBlk = Uint8List(16);
    final dv = ByteData.view(lenBlk.buffer);
    final aadBits = aad.length * 8;
    final ctBits = ct.length * 8;
    dv.setUint32(0, (aadBits >> 32) & 0xffffffff, Endian.big);
    dv.setUint32(4, aadBits & 0xffffffff, Endian.big);
    dv.setUint32(8, (ctBits >> 32) & 0xffffffff, Endian.big);
    dv.setUint32(12, ctBits & 0xffffffff, Endian.big);
    for (int j = 0; j < 16; j++) {
      y[j] ^= lenBlk[j];
    }
    return _gcmMul(y, h);
  }

  static Uint8List _gcmCtr(Uint8List rk, Uint8List iv12, Uint8List input) {
    final out = Uint8List(input.length);
    final ctr = Uint8List(16);
    ctr.setRange(0, 12, iv12);
    final dv = ByteData.view(ctr.buffer);
    int counter = 2;
    for (int off = 0; off < input.length; off += 16) {
      dv.setUint32(12, counter & 0xffffffff, Endian.big);
      counter = (counter + 1) & 0xffffffff;
      final ks = _encryptBlock256(rk, ctr);
      final end = math.min(16, input.length - off);
      for (int j = 0; j < end; j++) {
        out[off + j] = input[off + j] ^ ks[j];
      }
    }
    return out;
  }

  static Uint8List aes256GcmEncrypt({
    required String password,
    required Uint8List salt,
    required Uint8List iv12,
    required int iterations,
    required Uint8List plaintext,
    required Uint8List aad,
  }) {
    final key32 = pbkdf2Sha256(Uint8List.fromList(utf8.encode(password)), salt, iterations);
    final rk = _expandKey256(key32);
    final h = _encryptBlock256(rk, Uint8List(16));
    final j0 = Uint8List(16);
    j0.setRange(0, 12, iv12);
    j0[15] = 1;
    final s0 = _encryptBlock256(rk, j0);
    final ct = _gcmCtr(rk, iv12, plaintext);
    final tag = _ghash(h, aad, ct);
    for (int i = 0; i < 16; i++) {
      tag[i] ^= s0[i];
    }
    final res = Uint8List(ct.length + 16);
    res.setRange(0, ct.length, ct);
    res.setRange(ct.length, res.length, tag);
    return res;
  }

  static Uint8List aes256GcmDecrypt({
    required String password,
    required Uint8List salt,
    required Uint8List iv12,
    required int iterations,
    required Uint8List ctWithTag,
    required Uint8List aad,
  }) {
    if (ctWithTag.length < 16) {
      throw const FormatException('密文长度不合法');
    }
    final ct = Uint8List.sublistView(ctWithTag, 0, ctWithTag.length - 16);
    final recvTag = Uint8List.sublistView(ctWithTag, ctWithTag.length - 16);
    final key32 = pbkdf2Sha256(Uint8List.fromList(utf8.encode(password)), salt, iterations);
    final rk = _expandKey256(key32);
    final h = _encryptBlock256(rk, Uint8List(16));
    final j0 = Uint8List(16);
    j0.setRange(0, 12, iv12);
    j0[15] = 1;
    final s0 = _encryptBlock256(rk, j0);
    final calcTag = _ghash(h, aad, ct);
    int diff = 0;
    for (int i = 0; i < 16; i++) {
      diff |= (calcTag[i] ^ s0[i]) ^ recvTag[i];
    }
    if (diff != 0) {
      throw StateError('解密认证失败：密码错误或密文已损坏');
    }
    return _gcmCtr(rk, iv12, ct);
  }

  static SgBoxPackResult pack({
    required Uint8List bytes,
    required String name,
    String kind = 'file',
    bool autoGzip = true,
    bool encrypt = false,
    String password = '',
    int iterations = defaultIterations,
  }) {
    final safeName = SgCodec.sanitizeTargetFilename(
      name.isEmpty ? (kind == 'text' ? 'message.txt' : 'sg_file.bin') : name,
    );
    final hash = SgCodec.sha256Hex(bytes);
    final gzRes = (autoGzip && bytes.length >= 48)
        ? SgCodec.maybeGzip(bytes, true)
        : (bytes: bytes, gzipped: false);
    final payload = gzRes.bytes;
    final usedGzip = gzRes.gzipped;

    final metaBytes = Uint8List.fromList(
      utf8.encode(
        jsonEncode({
          'name': safeName,
          'size': bytes.length,
          'sha256': hash,
          'kind': kind == 'text' ? 'text' : 'file',
        }),
      ),
    );
    if (metaBytes.length > 65535) {
      throw StateError('元数据过长');
    }
    final inner = Uint8List(2 + metaBytes.length + payload.length);
    inner[0] = (metaBytes.length >> 8) & 0xff;
    inner[1] = metaBytes.length & 0xff;
    inner.setRange(2, 2 + metaBytes.length, metaBytes);
    inner.setRange(2 + metaBytes.length, inner.length, payload);

    int flags = 0;
    if (encrypt) flags |= 0x01;
    if (usedGzip) flags |= 0x02;
    if (kind == 'text') flags |= 0x04;

    final Uint8List packet;
    if (encrypt) {
      if (password.isEmpty) {
        throw StateError('已选择 AES-256-GCM 加密，请先填写加密密码');
      }
      final salt = _randomBytes(16);
      final iv = _randomBytes(12);
      final header = Uint8List(37);
      header[0] = 0x53;
      header[1] = 0x47;
      header[2] = 0x42;
      header[3] = 0x31; // "SGB1"
      header[4] = flags;
      ByteData.view(header.buffer).setUint32(5, iterations, Endian.big);
      header.setRange(9, 25, salt);
      header.setRange(25, 37, iv);
      final ct = aes256GcmEncrypt(
        password: password,
        salt: salt,
        iv12: iv,
        iterations: iterations,
        plaintext: inner,
        aad: header,
      );
      packet = Uint8List(header.length + ct.length);
      packet.setRange(0, header.length, header);
      packet.setRange(header.length, packet.length, ct);
    } else {
      packet = Uint8List(5 + inner.length);
      packet[0] = 0x53;
      packet[1] = 0x47;
      packet[2] = 0x42;
      packet[3] = 0x31;
      packet[4] = flags;
      packet.setRange(5, packet.length, inner);
    }

    final b64 = SgCodec.normalizeBase64(base64Encode(packet));
    final text = '$beginMarker\n$b64\n$endMarker\n';
    return SgBoxPackResult(
      text: text,
      packetBytes: packet.length,
      rawSize: bytes.length,
      gzipped: usedGzip,
      encrypted: encrypt,
      sha256: hash,
      name: safeName,
    );
  }

  static bool _looksLikeText(Uint8List bytes) {
    if (bytes.isEmpty) return true;
    int bad = 0;
    final sample = math.min(bytes.length, 4096);
    for (int i = 0; i < sample; i++) {
      final b = bytes[i];
      if (b == 0) return false;
      if (b < 0x09 || (b > 0x0d && b < 0x20 && b != 0x1b)) bad++;
    }
    return bad / sample < 0.02;
  }

  static SgBoxUnpackResult unpack(String rawText, {String password = ''}) {
    final beginIdx = rawText.indexOf(beginMarker);
    if (beginIdx >= 0) {
      final endIdx = rawText.indexOf(endMarker, beginIdx + beginMarker.length);
      if (endIdx < 0) {
        throw const FormatException('SGBOX 内容尚未完整（缺少结束标记）');
      }
      final body = rawText
          .substring(beginIdx + beginMarker.length, endIdx)
          .replaceAll(RegExp(r'[^A-Za-z0-9+/=]'), '');
      final packet = base64Decode(body);
      if (packet.length < 7 ||
          packet[0] != 0x53 ||
          packet[1] != 0x47 ||
          packet[2] != 0x42 ||
          packet[3] != 0x31) {
        throw const FormatException('无效的 SGBOX 数据头');
      }
      final flags = packet[4];
      final encrypted = (flags & 0x01) != 0;
      final gzipped = (flags & 0x02) != 0;
      final isTextFlag = (flags & 0x04) != 0;

      final Uint8List inner;
      if (encrypted) {
        if (password.isEmpty) {
          throw StateError('该内容已使用 AES-256-GCM 加密，请输入解密密码');
        }
        if (packet.length < 37 + 16) {
          throw const FormatException('加密数据包长度不完整');
        }
        final header = Uint8List.sublistView(packet, 0, 37);
        final iters = ByteData.sublistView(packet, 5, 9).getUint32(0, Endian.big);
        if (iters < 1000 || iters > 1000000) {
          throw FormatException('异常的密钥迭代参数: $iters');
        }
        final salt = Uint8List.sublistView(packet, 9, 25);
        final iv = Uint8List.sublistView(packet, 25, 37);
        final ct = Uint8List.sublistView(packet, 37);
        inner = aes256GcmDecrypt(
          password: password,
          salt: salt,
          iv12: iv,
          iterations: iters,
          ctWithTag: ct,
          aad: header,
        );
      } else {
        inner = Uint8List.sublistView(packet, 5);
      }

      if (inner.length < 2) throw const FormatException('SGBOX 内部帧损坏');
      final metaLen = (inner[0] << 8) | inner[1];
      if (inner.length < 2 + metaLen) throw const FormatException('SGBOX 元数据越界');
      final meta = jsonDecode(
        utf8.decode(Uint8List.sublistView(inner, 2, 2 + metaLen)),
      ) as Map<String, dynamic>;
      Uint8List payload = Uint8List.sublistView(inner, 2 + metaLen);
      bool gunzipped = false;
      if (gzipped) {
        payload = _safeGunzip(payload);
        gunzipped = true;
      }
      final calcSha = SgCodec.sha256Hex(payload);
      final expectSha = (meta['sha256'] ?? '').toString().toLowerCase();
      final shaOk = expectSha.isEmpty || calcSha == expectSha;
      final kind = (meta['kind'] == 'text' || isTextFlag) ? 'text' : 'file';
      final preview = (kind == 'text' || _looksLikeText(payload))
          ? utf8.decode(payload, allowMalformed: true)
          : null;
      return SgBoxUnpackResult(
        format: 'sgbox',
        name: SgCodec.sanitizeTargetFilename(
          (meta['name'] ?? (kind == 'text' ? 'message.txt' : 'sg_file.bin')).toString(),
        ),
        kind: kind,
        bytes: payload,
        size: payload.length,
        sha256: calcSha,
        expectedSha256: expectSha,
        shaOk: shaOk,
        encrypted: encrypted,
        gzipped: gunzipped,
        textPreview: preview,
      );
    }

    // Plain Base64 fallback
    final cleaned = rawText.replaceAll(RegExp(r'[^A-Za-z0-9+/=]'), '');
    if (cleaned.length < 4) throw const FormatException('无可解码的 Base64 / SGBOX 内容');
    Uint8List payload = base64Decode(cleaned);
    bool gunzipped = false;
    if (payload.length >= 18 &&
        payload[0] == 0x1f &&
        payload[1] == 0x8b &&
        payload[2] == 0x08) {
      try {
        payload = _safeGunzip(payload);
        gunzipped = true;
      } catch (_) {}
    }
    final isText = _looksLikeText(payload);
    final calcSha = SgCodec.sha256Hex(payload);
    return SgBoxUnpackResult(
      format: 'raw_b64',
      name: isText ? 'decoded.txt' : 'decoded.bin',
      kind: isText ? 'text' : 'file',
      bytes: payload,
      size: payload.length,
      sha256: calcSha,
      expectedSha256: '',
      shaOk: true,
      encrypted: false,
      gzipped: gunzipped,
      textPreview: isText ? utf8.decode(payload, allowMalformed: true) : null,
    );
  }

  static const int maxDecompressedBytes = 16 * 1024 * 1024;

  static Uint8List _safeGunzip(Uint8List data, {int maxBytes = maxDecompressedBytes}) {
    final out = BytesBuilder(copy: false);
    int total = 0;
    final sink = gzip.decoder.startChunkedConversion(
      _BoundedByteSink((chunk) {
        total += chunk.length;
        if (total > maxBytes) {
          throw FormatException('解压后体积超过安全上限 (${maxBytes ~/ (1024 * 1024)} MB)，已中止防 gzip 炸弹');
        }
        out.add(chunk);
      }),
    );
    sink.add(data);
    sink.close();
    return out.takeBytes();
  }
}

class _BoundedByteSink implements Sink<List<int>> {
  final void Function(List<int>) _onData;
  _BoundedByteSink(this._onData);

  @override
  void add(List<int> data) => _onData(data);

  @override
  void close() {}
}
