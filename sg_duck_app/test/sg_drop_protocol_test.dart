import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'dart:math' as math;
import 'dart:typed_data';

import 'package:crypto/crypto.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:sg_duck_app/models/sg_box_codec.dart';
import 'package:sg_duck_app/models/sg_models.dart';
import 'package:sg_duck_app/services/ble_transport.dart';
import 'package:sg_duck_app/services/json_framer.dart';
import 'package:sg_duck_app/services/sg_drop_ble_client.dart';

class _TestStringSink implements Sink<String> {
  final void Function(String) onChunk;
  _TestStringSink(this.onChunk);

  @override
  void add(String data) {
    if (data.isNotEmpty) onChunk(data);
  }

  @override
  void close() {}
}

/// Pure in-memory fake BLE bridge transport + reliable-link peer implementing
/// the exact COBS + CRC32 + sliding-window + MuxTunnel wire protocol used by
/// tools/sg_serial_bridge.py and SgDropBleClient.
class _FakeBridgePeer implements SgBridgeTransport {
  static const int ftData = 1;
  static const int ftAck = 2;
  static const int ftReset = 3;
  static const int ftResetAck = 4;
  static const int ftPing = 5;
  static const int ftPong = 6;

  static const int msgOpen = 1;
  static const int msgOpenOk = 2;
  static const int msgOpenErr = 3;
  static const int msgData = 4;
  static const int msgClose = 5;
  static const int msgEof = 6;

  static const int maxFramePayload = 460;
  static const int _peerSessionId = 4242;
  static final Uint32List _crcTable = _buildCrcTable();

  @override
  bool connected = true;
  @override
  bool isBridgeWriteBusy = false;
  bool throwOnSubscribe = false;
  int _bridgeGen = 0;

  final List<Map<String, dynamic>> controlSent = [];
  final Map<int, List<int>> streamEvents = {};
  final Map<int, BytesBuilder> _streamReqBuf = {};
  final List<int> _rxBuf = [];
  final BytesBuilder _reasm = BytesBuilder(copy: false);

  StreamController<List<int>>? _rxCtrl;
  int _peerTxSeq = 0;
  int _peerRxExpected = 0;

  /// Called when peer receives MSG_EOF on a stream after collecting request bytes.
  FutureOr<void> Function(int sid, Uint8List requestBytes, _FakeBridgePeer peer)?
      onHttpRequest;

  @override
  bool get hasBridgeChars => connected;

  @override
  int get bridgeGeneration => _bridgeGen;

  @override
  Future<Map<String, dynamic>> send(Map<String, dynamic> obj) async {
    controlSent.add(Map<String, dynamic>.from(obj));
    final type = obj['type']?.toString() ?? '';
    if (type == 'bridge_start') {
      return {
        'ok': true,
        'type': 'bridge_start',
        'usbCdcConnected': true,
      };
    }
    if (type == 'bridge_stop') {
      return {'ok': true, 'type': 'bridge_stop'};
    }
    return {'ok': true, 'type': type};
  }

  @override
  Future<StreamSubscription<List<int>>> subscribeBridge(
    void Function(Uint8List data) onData,
  ) async {
    if (throwOnSubscribe) {
      throw StateError('mock subscribeBridge failure');
    }
    await _rxCtrl?.close();
    _rxCtrl = StreamController<List<int>>();
    return _rxCtrl!.stream.listen((bytes) {
      if (bytes.isEmpty) return;
      onData(Uint8List.fromList(bytes));
    });
  }

  @override
  Future<void> unsubscribeBridge() async {
    _bridgeGen++;
    await _rxCtrl?.close();
    _rxCtrl = null;
  }

  @override
  Future<void> writeBridgeRaw(Uint8List bytes, {int? generation}) async {
    final expectedGen = generation ?? _bridgeGen;
    if (!connected || expectedGen != _bridgeGen) {
      throw StateError('BLE 透传通道未就绪');
    }
    _onClientWireBytes(bytes);
  }

  void _emitToClient(Uint8List wire) {
    final ctrl = _rxCtrl;
    if (ctrl != null && !ctrl.isClosed) {
      ctrl.add(wire);
    }
  }

  void sendMux(int mtype, int sid, [Uint8List? body]) {
    final b = body ?? Uint8List(0);
    final payload = Uint8List(3 + b.length);
    payload[0] = mtype;
    payload[1] = (sid >> 8) & 0xFF;
    payload[2] = sid & 0xFF;
    if (b.isNotEmpty) {
      payload.setRange(3, 3 + b.length, b);
    }

    int offset = 0;
    bool first = true;
    while (true) {
      final end = math.min(offset + maxFramePayload, payload.length);
      final chunk = Uint8List.sublistView(payload, offset, end);
      offset = end;
      final more = offset < payload.length ? 1 : 0;
      final flags = more | (first ? 2 : 0);
      first = false;
      final seq = _peerTxSeq;
      _peerTxSeq = (_peerTxSeq + 1) & 0xFFFF;
      _emitToClient(_packFrame(ftData, flags, seq, _peerRxExpected, _peerSessionId, chunk));
      if (more == 0) break;
    }
  }

  void sendHttpBytes(int sid, Uint8List rawHttp, {bool sendEof = true, bool sendClose = false}) {
    const chunkSize = 2048;
    for (int off = 0; off < rawHttp.length; off += chunkSize) {
      final end = math.min(off + chunkSize, rawHttp.length);
      sendMux(msgData, sid, Uint8List.sublistView(rawHttp, off, end));
    }
    if (sendEof) {
      sendMux(msgEof, sid);
    }
    if (sendClose) {
      sendMux(msgClose, sid);
    }
  }

  void _onClientWireBytes(Uint8List data) {
    _rxBuf.addAll(data);
    while (true) {
      final sep = _rxBuf.indexOf(0);
      if (sep < 0) break;
      final rawFrame = Uint8List.fromList(_rxBuf.sublist(0, sep));
      _rxBuf.removeRange(0, sep + 1);
      if (rawFrame.isEmpty) continue;
      _handleClientFrame(rawFrame);
    }
  }

  void _handleClientFrame(Uint8List encoded) {
    final decoded = _cobsDecode(encoded);
    if (decoded == null || decoded.length < 12) return;
    final bodyAndHdrLen = decoded.length - 4;
    final bd = ByteData.sublistView(decoded);
    final recvCrc = bd.getUint32(bodyAndHdrLen, Endian.big);
    final calcCrc = _crc32(Uint8List.sublistView(decoded, 0, bodyAndHdrLen));
    if (recvCrc != calcCrc) return;

    final ftype = bd.getUint8(0);
    final flags = bd.getUint8(1);
    final seq = bd.getUint16(2, Endian.big);
    final payload = Uint8List.sublistView(decoded, 8, bodyAndHdrLen);

    if (ftype == ftReset) {
      _peerTxSeq = 0;
      _peerRxExpected = 0;
      _reasm.clear();
      _emitToClient(_packFrame(ftResetAck, 0, 0, 0, _peerSessionId, Uint8List(0)));
      return;
    }

    if (ftype == ftPing) {
      _emitToClient(_packFrame(ftPong, 0, seq, 0, _peerSessionId, payload));
      return;
    }

    if (ftype == ftData) {
      Uint8List? deliver;
      if (seq == _peerRxExpected) {
        _peerRxExpected = (_peerRxExpected + 1) & 0xFFFF;
        if ((flags & 2) != 0) _reasm.clear();
        _reasm.add(payload);
        if ((flags & 1) == 0) {
          deliver = _reasm.takeBytes();
        }
      }
      _emitToClient(_packFrame(ftAck, 0, 0, _peerRxExpected, _peerSessionId, Uint8List(0)));
      if (deliver != null) {
        _onClientMux(deliver);
      }
    }
  }

  void _onClientMux(Uint8List raw) {
    if (raw.length < 3) return;
    final mtype = raw[0];
    final sid = (raw[1] << 8) | raw[2];
    final body = Uint8List.sublistView(raw, 3);
    streamEvents.putIfAbsent(sid, () => []).add(mtype);

    if (mtype == msgOpen) {
      final target = utf8.decode(body, allowMalformed: true);
      if (target == 'drop') {
        _streamReqBuf[sid] = BytesBuilder(copy: false);
        sendMux(msgOpenOk, sid);
      } else {
        sendMux(msgOpenErr, sid, Uint8List.fromList(utf8.encode('unknown_target:$target')));
      }
    } else if (mtype == msgData) {
      _streamReqBuf[sid]?.add(body);
    } else if (mtype == msgEof) {
      final reqBytes = _streamReqBuf.remove(sid)?.takeBytes() ?? Uint8List(0);
      final handler = onHttpRequest;
      if (handler != null) {
        handler(sid, reqBytes, this);
      }
    } else if (mtype == msgClose) {
      _streamReqBuf.remove(sid);
    }
  }

  static Uint32List _buildCrcTable() {
    final table = Uint32List(256);
    for (int i = 0; i < 256; i++) {
      int c = i;
      for (int k = 0; k < 8; k++) {
        c = (c & 1) != 0 ? (0xEDB88320 ^ (c >>> 1)) : (c >>> 1);
      }
      table[i] = c;
    }
    return table;
  }

  static int _crc32(Uint8List data) {
    int crc = 0xFFFFFFFF;
    for (int i = 0; i < data.length; i++) {
      crc = _crcTable[(crc ^ data[i]) & 0xFF] ^ (crc >>> 8);
    }
    return (crc ^ 0xFFFFFFFF) & 0xFFFFFFFF;
  }

  static Uint8List _cobsEncode(Uint8List data) {
    final out = <int>[0];
    int codeIdx = 0;
    int code = 1;
    for (int i = 0; i < data.length; i++) {
      final b = data[i];
      if (b == 0) {
        out[codeIdx] = code;
        codeIdx = out.length;
        out.add(0);
        code = 1;
      } else {
        out.add(b);
        code++;
        if (code == 0xFF) {
          out[codeIdx] = code;
          codeIdx = out.length;
          out.add(0);
          code = 1;
        }
      }
    }
    out[codeIdx] = code;
    return Uint8List.fromList(out);
  }

  static Uint8List? _cobsDecode(Uint8List data) {
    final out = BytesBuilder(copy: false);
    int i = 0;
    final n = data.length;
    while (i < n) {
      final code = data[i];
      if (code == 0 || i + code > n) return null;
      i++;
      final end = i + code - 1;
      for (int j = i; j < end; j++) {
        out.addByte(data[j]);
      }
      i = end;
      if (code < 0xFF && i < n) {
        out.addByte(0);
      }
    }
    return out.takeBytes();
  }

  static Uint8List _packFrame(
    int ftype,
    int flags,
    int seq,
    int ack,
    int sid,
    Uint8List body,
  ) {
    final raw = Uint8List(8 + body.length + 4);
    final bd = ByteData.view(raw.buffer);
    bd.setUint8(0, ftype);
    bd.setUint8(1, flags);
    bd.setUint16(2, seq & 0xFFFF, Endian.big);
    bd.setUint16(4, ack & 0xFFFF, Endian.big);
    bd.setUint16(6, sid & 0xFFFF, Endian.big);
    if (body.isNotEmpty) {
      raw.setRange(8, 8 + body.length, body);
    }
    final crc = _crc32(Uint8List.sublistView(raw, 0, 8 + body.length));
    bd.setUint32(8 + body.length, crc, Endian.big);

    final encoded = _cobsEncode(raw);
    final wire = Uint8List(encoded.length + 1);
    wire.setRange(0, encoded.length, encoded);
    wire[encoded.length] = 0;
    return wire;
  }
}

Uint8List _buildHttpResponse(
  int statusCode,
  String reason,
  Uint8List body, {
  Map<String, String>? headers,
  int? overrideContentLength,
}) {
  final sb = StringBuffer()..write('HTTP/1.1 $statusCode $reason\r\n');
  sb.write('Content-Length: ${overrideContentLength ?? body.length}\r\n');
  if (headers != null) {
    headers.forEach((k, v) => sb.write('$k: $v\r\n'));
  }
  sb.write('\r\n');
  final hdr = utf8.encode(sb.toString());
  final out = Uint8List(hdr.length + body.length);
  out.setRange(0, hdr.length, hdr);
  if (body.isNotEmpty) {
    out.setRange(hdr.length, out.length, body);
  }
  return out;
}

({String method, String path, Map<String, String> headers, Uint8List body}) _parseHttpRequest(
  Uint8List raw,
) {
  int sepIdx = -1;
  for (int i = 0; i <= raw.length - 4; i++) {
    if (raw[i] == 13 && raw[i + 1] == 10 && raw[i + 2] == 13 && raw[i + 3] == 10) {
      sepIdx = i;
      break;
    }
  }
  final hdrText = utf8.decode(Uint8List.sublistView(raw, 0, sepIdx));
  final lines = hdrText.split('\r\n');
  final reqLine = lines.first.split(' ');
  final headers = <String, String>{};
  for (int i = 1; i < lines.length; i++) {
    final idx = lines[i].indexOf(':');
    if (idx > 0) {
      headers[lines[i].substring(0, idx).trim().toLowerCase()] =
          lines[i].substring(idx + 1).trim();
    }
  }
  final body = Uint8List.sublistView(raw, sepIdx + 4);
  return (method: reqLine[0], path: reqLine[1], headers: headers, body: body);
}

void main() {
  group('ResponseQueue & JsonStreamFramer', () {
    test('normalizes msc_*, hid_led_clear, and matches bridge_status to bridge_start/stop', () async {
      expect(ResponseQueue.normalizeExpectType('msc_mount'), 'msc_status');
      expect(ResponseQueue.normalizeExpectType('msc_put'), 'msc_status');
      expect(ResponseQueue.normalizeExpectType('msc_wipe'), 'msc_status');
      expect(ResponseQueue.normalizeExpectType('msc_delete'), 'msc_status');
      expect(ResponseQueue.normalizeExpectType('msc_eject'), 'msc_status');
      expect(ResponseQueue.normalizeExpectType('hid_led_clear'), 'hid_led_status');
      expect(ResponseQueue.normalizeExpectType('bridge_start'), 'bridge_start');

      final queue = ResponseQueue();

      final mscMountFut = queue.wait(2000, 'msc_mount');
      queue.resolve({'ok': true, 'type': 'msc_status', 'mounted': true});
      final mscMountRes = await mscMountFut;
      expect(mscMountRes['mounted'], isTrue);

      final mscPutFut = queue.wait(2000, 'msc_put');
      queue.resolve({'ok': true, 'type': 'msc_status', 'msg': 'msc_put_ok'});
      expect((await mscPutFut)['msg'], 'msc_put_ok');

      final mscWipeFut = queue.wait(2000, 'msc_wipe');
      queue.resolve({'ok': true, 'type': 'msc_status', 'usedKB': 0});
      expect((await mscWipeFut)['usedKB'], 0);

      final ledFut = queue.wait(2000, 'hid_led_clear');
      queue.resolve({'ok': true, 'type': 'hid_led_status'});
      expect((await ledFut)['type'], 'hid_led_status');

      final bridgeStartAlreadyActive = queue.wait(2000, 'bridge_start');
      queue.resolve({
        'ok': true,
        'type': 'bridge_status',
        'msg': 'ble_bridge_already_active',
      });
      expect((await bridgeStartAlreadyActive)['msg'], 'ble_bridge_already_active');

      final bridgeStartFresh = queue.wait(2000, 'bridge_start');
      queue.resolve({'ok': true, 'type': 'bridge_start', 'msg': 'ble_bridge_started'});
      expect((await bridgeStartFresh)['msg'], 'ble_bridge_started');

      final bridgeStopFut = queue.wait(2000, 'bridge_stop');
      queue.resolve({'ok': true, 'type': 'bridge_status', 'bridgeActive': false});
      expect((await bridgeStopFut)['bridgeActive'], isFalse);

      // cancel removes pending waiter cleanly
      final cancelledFut = queue.wait(50, 'status');
      expect(queue.cancel(cancelledFut), isTrue);
      expect(queue.cancel(cancelledFut), isFalse);
    });

    test('chunked Utf8Decoder preserves split multi-byte CJK across notifications', () {
      final decoded = <Map<String, dynamic>>[];
      final framer = JsonStreamFramer(
        onJson: decoded.add,
        onLog: (_) {},
      );
      final sink = const Utf8Decoder(allowMalformed: true).startChunkedConversion(
        _TestStringSink(framer.push),
      );
      final rawBytes = utf8.encode('{"type":"status","msg":"中文蓝牙分片测试成功"}');
      // Feed 1 byte at a time so every 3-byte CJK character crosses chunk boundaries
      for (final b in rawBytes) {
        sink.add([b]);
      }
      sink.close();
      expect(decoded, hasLength(1));
      expect(decoded.first['msg'], '中文蓝牙分片测试成功');
    });
  });

  group('SgDropBleClient protocol & integrity', () {
    test('completes handshake, sends MSG_EOF after HTTP request, and closes cleanly', () async {
      final peer = _FakeBridgePeer();
      final client = SgDropBleClient(bleTx: peer, onLog: (_) {});
      addTearDown(() => client.disconnect(sendStop: false));

      int? handledSid;
      peer.onHttpRequest = (sid, reqBytes, p) {
        handledSid = sid;
        final req = _parseHttpRequest(reqBytes);
        expect(req.method, 'GET');
        expect(req.path, '/api/info');
        final body = Uint8List.fromList(utf8.encode(jsonEncode({'rev': 7, 'items': []})));
        p.sendHttpBytes(sid, _buildHttpResponse(200, 'OK', body));
      };

      await client.connect();
      expect(client.isActive, isTrue);

      final info = await client.fetchInfo();
      expect(info['rev'], 7);
      expect(handledSid, isNotNull);

      // Verify client sent MSG_OPEN -> MSG_DATA -> MSG_EOF and did NOT leak/require MSG_CLOSE
      final events = peer.streamEvents[handledSid!]!;
      expect(events.first, _FakeBridgePeer.msgOpen);
      expect(events, contains(_FakeBridgePeer.msgData));
      expect(events.last, _FakeBridgePeer.msgEof);
      expect(events, isNot(contains(_FakeBridgePeer.msgClose)));
    });

    test('rejects HTTP response truncated below Content-Length', () async {
      final peer = _FakeBridgePeer();
      final client = SgDropBleClient(bleTx: peer, onLog: (_) {});
      addTearDown(() => client.disconnect(sendStop: false));

      peer.onHttpRequest = (sid, _, p) {
        final partialBody = Uint8List.fromList(utf8.encode('{"rev":1'));
        p.sendHttpBytes(
          sid,
          _buildHttpResponse(200, 'OK', partialBody, overrideContentLength: 120),
        );
      };

      await client.connect();
      await expectLater(client.fetchInfo(), throwsA(isA<FormatException>()));
    });

    test('rejects unexpected early MSG_CLOSE as StateError', () async {
      final peer = _FakeBridgePeer();
      final client = SgDropBleClient(bleTx: peer, onLog: (_) {});
      addTearDown(() => client.disconnect(sendStop: false));

      peer.onHttpRequest = (sid, _, p) {
        final partial = Uint8List.fromList(utf8.encode('HTTP/1.1 200 OK\r\nContent-Length: 50\r\n\r\nabc'));
        p.sendHttpBytes(sid, partial, sendEof: false, sendClose: true);
      };

      await client.connect();
      await expectLater(client.fetchInfo(), throwsA(isA<StateError>()));
    });

    test('disconnect() completes pending stream with StateError instead of silent truncation', () async {
      final peer = _FakeBridgePeer();
      final client = SgDropBleClient(bleTx: peer, onLog: (_) {});

      final requestArrived = Completer<void>();
      peer.onHttpRequest = (sid, _, p) {
        final partial = Uint8List.fromList(
          utf8.encode('HTTP/1.1 200 OK\r\nContent-Length: 500\r\n\r\npartial_payload'),
        );
        p.sendHttpBytes(sid, partial, sendEof: false, sendClose: false);
        if (!requestArrived.isCompleted) requestArrived.complete();
      };

      await client.connect();
      final pendingFuture = client.fetchInfo();
      await requestArrived.future;
      await client.disconnect(sendStop: false);

      await expectLater(pendingFuture, throwsA(isA<StateError>()));
    });

    test('downloadFileToTemp downloads 64 KB Range chunks, verifies SHA-256, and handles 200 fallback', () async {
      final peer = _FakeBridgePeer();
      final client = SgDropBleClient(bleTx: peer, onLog: (_) {});
      addTearDown(() => client.disconnect(sendStop: false));

      // 150 KB deterministic payload -> 3 Range chunks (64 KB + 64 KB + 22 KB)
      final payload = Uint8List(150 * 1024);
      for (int i = 0; i < payload.length; i++) {
        payload[i] = (i * 31 + 7) & 0xFF;
      }
      final expectedSha = sha256.convert(payload).toString();
      final seenRanges = <String>[];

      peer.onHttpRequest = (sid, reqBytes, p) {
        final req = _parseHttpRequest(reqBytes);
        final rangeHdr = req.headers['range'];
        if (rangeHdr != null && rangeHdr.startsWith('bytes=')) {
          seenRanges.add(rangeHdr);
          final parts = rangeHdr.substring(6).split('-');
          final start = int.parse(parts[0]);
          final end = int.parse(parts[1]);
          final slice = Uint8List.sublistView(payload, start, end + 1);
          p.sendHttpBytes(
            sid,
            _buildHttpResponse(
              206,
              'Partial Content',
              slice,
              headers: {'Content-Range': 'bytes $start-$end/${payload.length}'},
            ),
          );
        } else {
          p.sendHttpBytes(sid, _buildHttpResponse(200, 'OK', payload));
        }
      };

      await client.connect();
      final progressValues = <double>[];
      final tempFile = await client.downloadFileToTemp(
        'item_150k',
        payload.length,
        expectedSha,
        onProgress: progressValues.add,
      );
      try {
        expect(seenRanges, [
          'bytes=0-65535',
          'bytes=65536-131071',
          'bytes=131072-153599',
        ]);
        expect(await tempFile.exists(), isTrue);
        expect(await tempFile.readAsBytes(), payload);
        expect(progressValues.last, 1.0);
      } finally {
        if (await tempFile.exists()) await tempFile.delete();
      }

      // 200 OK fallback (server ignores Range header and returns full file)
      final smallPayload = Uint8List.fromList(utf8.encode('hello-200-fallback-payload'));
      final smallSha = sha256.convert(smallPayload).toString();
      peer.onHttpRequest = (sid, _, p) {
        p.sendHttpBytes(sid, _buildHttpResponse(200, 'OK', smallPayload));
      };
      final fallbackFile = await client.downloadFileToTemp(
        'item_200',
        smallPayload.length,
        smallSha,
      );
      try {
        expect(await fallbackFile.readAsBytes(), smallPayload);
      } finally {
        if (await fallbackFile.exists()) await fallbackFile.delete();
      }
    });

    test('downloadFileToTemp rejects SHA-256 mismatch and deletes temp file', () async {
      final peer = _FakeBridgePeer();
      final client = SgDropBleClient(bleTx: peer, onLog: (_) {});
      addTearDown(() => client.disconnect(sendStop: false));

      final payload = Uint8List.fromList(List<int>.generate(4096, (i) => i & 0xFF));
      peer.onHttpRequest = (sid, _, p) {
        p.sendHttpBytes(
          sid,
          _buildHttpResponse(
            206,
            'Partial Content',
            payload,
            headers: {'Content-Range': 'bytes 0-4095/4096'},
          ),
        );
      };

      await client.connect();
      final beforeParts = Directory.systemTemp
          .listSync()
          .where((e) => e.path.contains('sg_drop_dl_'))
          .map((e) => e.path)
          .toSet();

      await expectLater(
        client.downloadFileToTemp('bad_sha', payload.length, '0' * 64),
        throwsA(isA<StateError>()),
      );

      final afterParts = Directory.systemTemp
          .listSync()
          .where((e) => e.path.contains('sg_drop_dl_'))
          .map((e) => e.path)
          .toSet();
      expect(afterParts.difference(beforeParts), isEmpty);
    });

    test('uploadFileFromPath streams 32 KB chunks and verifies incremental SHA-256', () async {
      final peer = _FakeBridgePeer();
      final client = SgDropBleClient(bleTx: peer, onLog: (_) {});
      addTearDown(() => client.disconnect(sendStop: false));

      final payload = Uint8List(70 * 1024);
      for (int i = 0; i < payload.length; i++) {
        payload[i] = (i * 17 + 3) & 0xFF;
      }
      final expectedSha = sha256.convert(payload).toString();
      final srcFile = File(
        '${Directory.systemTemp.path}${Platform.pathSeparator}sg_drop_test_src_${DateTime.now().microsecondsSinceEpoch}.bin',
      );
      await srcFile.writeAsBytes(payload);
      addTearDown(() async {
        if (await srcFile.exists()) await srcFile.delete();
      });

      final uploadedBuf = BytesBuilder(copy: false);
      final chunkOffsets = <int>[];
      String? finishSha;

      peer.onHttpRequest = (sid, reqBytes, p) {
        final req = _parseHttpRequest(reqBytes);
        if (req.path == '/api/upload/init') {
          final body = Uint8List.fromList(utf8.encode(jsonEncode({'uploadId': 'up_1'})));
          p.sendHttpBytes(sid, _buildHttpResponse(200, 'OK', body));
        } else if (req.path.startsWith('/api/upload/chunk')) {
          final uri = Uri.parse('http://127.0.0.1${req.path}');
          chunkOffsets.add(int.parse(uri.queryParameters['offset']!));
          uploadedBuf.add(req.body);
          final body = Uint8List.fromList(utf8.encode(jsonEncode({'ok': true})));
          p.sendHttpBytes(sid, _buildHttpResponse(200, 'OK', body));
        } else if (req.path == '/api/upload/finish') {
          final j = jsonDecode(utf8.decode(req.body)) as Map<String, dynamic>;
          finishSha = j['sha256']?.toString();
          final respBody = Uint8List.fromList(
            utf8.encode(
              jsonEncode({
                'ok': true,
                'item': {
                  'id': 'it_up_1',
                  'kind': 'file',
                  'filename': 'sample.bin',
                  'size': payload.length,
                  'sha256': finishSha,
                },
              }),
            ),
          );
          p.sendHttpBytes(sid, _buildHttpResponse(200, 'OK', respBody));
        }
      };

      await client.connect();
      final item = await client.uploadFileFromPath('sample.bin', srcFile.path, payload.length);
      expect(item.id, 'it_up_1');
      expect(chunkOffsets, [0, 32768, 65536]);
      expect(uploadedBuf.takeBytes(), payload);
      expect(finishSha, expectedSha);
    });

    test('connect() rolls back _active and sends bridge_stop when subscribeBridge throws', () async {
      final peer = _FakeBridgePeer()..throwOnSubscribe = true;
      final client = SgDropBleClient(bleTx: peer, onLog: (_) {});

      await expectLater(client.connect(), throwsA(isA<StateError>()));
      expect(client.isActive, isFalse);
      expect(peer.controlSent.map((e) => e['type']), ['bridge_start', 'bridge_stop']);
    });

    test('supports Wi-Fi WebSocket bridgeMode=ws with bridge_start mode=ws', () async {
      final peer = _FakeBridgePeer();
      final client = SgDropBleClient(
        bleTx: peer,
        onLog: (_) {},
        bridgeMode: 'ws',
        maxFramePayload: 768,
        windowSize: 6,
        retxMs: 260,
        uploadChunkSize: 64 * 1024,
      );
      addTearDown(() => client.disconnect(sendStop: false));

      peer.onHttpRequest = (sid, reqBytes, p) {
        final body = Uint8List.fromList(utf8.encode(jsonEncode({'rev': 9, 'items': []})));
        p.sendHttpBytes(sid, _buildHttpResponse(200, 'OK', body));
      };

      await client.connect();
      expect(peer.controlSent.first['mode'], 'ws');
      final info = await client.fetchInfo();
      expect(info['rev'], 9);
    });
  });

  group('SgBoxCodec & v12.5 presets', () {
    test('AES-256-GCM matches WebCrypto golden ciphertext bit-for-bit', () {
      const pass = 'SgDuck#2026!中文';
      final salt = Uint8List.fromList(List<int>.generate(16, (i) => (i * 17 + 3) & 0xff));
      final iv = Uint8List.fromList(List<int>.generate(12, (i) => (i * 31 + 7) & 0xff));
      final aad = Uint8List.fromList(utf8.encode('SGB1-GOLDEN-AAD'));
      final pt = Uint8List.fromList(utf8.encode('Hello L25! 中文跨端加密测试'));

      final ct = SgBoxCodec.aes256GcmEncrypt(
        password: pass,
        salt: salt,
        iv12: iv,
        iterations: 2000,
        plaintext: pt,
        aad: aad,
      );
      expect(base64Encode(ct), 'GtmuiS1beLiF4dS5rDP49hm7NMgZlUyYTPHRrSWVkzQhdTAXfNtqaJDQqQBSP68cVd1o');

      final dec = SgBoxCodec.aes256GcmDecrypt(
        password: pass,
        salt: salt,
        iv12: iv,
        iterations: 2000,
        ctWithTag: ct,
        aad: aad,
      );
      expect(dec, pt);

      expect(
        () => SgBoxCodec.aes256GcmDecrypt(
          password: 'wrong',
          salt: salt,
          iv12: iv,
          iterations: 2000,
          ctWithTag: ct,
          aad: aad,
        ),
        throwsStateError,
      );
    });

    test('SGBOX pack/unpack round-trips encrypted text, plain binary, and rejects tampering', () {
      final text = '你好 L25！跨平台 SGBOX 加密传输验证。' * 10;
      final packed = SgBoxCodec.pack(
        bytes: Uint8List.fromList(utf8.encode(text)),
        name: 'note.txt',
        kind: 'text',
        autoGzip: true,
        encrypt: true,
        password: 'MyPass#123',
        iterations: 2000,
      );
      expect(packed.encrypted, isTrue);
      expect(packed.gzipped, isTrue);
      expect(packed.text.contains('note.txt'), isFalse);

      expect(() => SgBoxCodec.unpack(packed.text), throwsStateError);
      final unpacked = SgBoxCodec.unpack(packed.text, password: 'MyPass#123');
      expect(unpacked.name, 'note.txt');
      expect(unpacked.shaOk, isTrue);
      expect(unpacked.textPreview, text);

      final bin = Uint8List.fromList(List<int>.generate(256, (i) => i));
      final plainPack = SgBoxCodec.pack(
        bytes: bin,
        name: 'data.bin',
        kind: 'file',
        autoGzip: false,
        encrypt: false,
      );
      final plainUnpack = SgBoxCodec.unpack(plainPack.text);
      expect(plainUnpack.encrypted, isFalse);
      expect(plainUnpack.shaOk, isTrue);
      expect(plainUnpack.bytes, bin);
    });

    test('anti_jitter speed preset and keyHold serialize in TypingConfig', () {
      final p = SpeedPreset.byKey('anti_jitter');
      expect(p.charDelay, 25);
      expect(p.keyHold, 6);
      final cfg = TypingConfig()..applyPreset(p);
      expect(cfg.toJson()['keyHold'], 6);
      expect(cfg.toJson()['lineStartDelay'], 20);
    });
  });
}
