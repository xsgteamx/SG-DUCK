import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'dart:math' as math;
import 'dart:typed_data';
import 'package:crypto/crypto.dart';
import '../models/sg_models.dart';
import 'ble_transport.dart';

class _DigestSink implements Sink<Digest> {
  Digest? value;

  @override
  void add(Digest data) {
    value = data;
  }

  @override
  void close() {}
}

class _TxEntry {
  final Uint8List wire;
  DateTime sentAt;
  _TxEntry(this.wire, this.sentAt);
}

class _HttpResponseData {
  final int statusCode;
  final Map<String, String> headers;
  final Uint8List body;

  const _HttpResponseData({
    required this.statusCode,
    required this.headers,
    required this.body,
  });
}

class _MuxStream {
  final int id;
  final Completer<String> openCompleter = Completer<String>();
  final Completer<void> doneCompleter = Completer<void>();
  final BytesBuilder buffer = BytesBuilder(copy: false);
  void Function(int receivedBytes)? onBytes;
  bool localEof = false;
  bool remoteEof = false;
  bool closed = false;

  _MuxStream(this.id, {this.onBytes}) {
    openCompleter.future.ignore();
    doneCompleter.future.ignore();
  }
}

/// 纯 Dart 实现的 SG-DUCK BLE 5.0 无线透传 + SG-Drop 双向互传客户端。
/// 与 tools/sg_serial_bridge.py (COBS + CRC32 + 滑动窗口 + MuxTunnel) 完全协议兼容。
class SgDropBleClient {
  static const int _ftData = 1;
  static const int _ftAck = 2;
  static const int _ftReset = 3;
  static const int _ftResetAck = 4;
  static const int _ftPing = 5;
  static const int _ftPong = 6;

  static const int _msgOpen = 1;
  static const int _msgOpenOk = 2;
  static const int _msgOpenErr = 3;
  static const int _msgData = 4;
  static const int _msgClose = 5;
  static const int _msgEof = 6;

  static const int _downloadChunkSize = 64 * 1024; // Range 分片下载，支持断点重试与大文件流式落盘

  static final Uint32List _crcTable = _buildCrcTable();

  final SgBridgeTransport bleTx;
  final void Function(String msg) onLog;
  final String bridgeMode;
  final int maxFramePayload;
  final int windowSize;
  final int retxMs;
  final int uploadChunkSize;

  StreamSubscription<List<int>>? _bridgeSub;
  Timer? _retxTimer;

  bool _active = false;
  int _bridgeGen = 0;
  int _sessionId = 1;
  int _peerSessionId = 0;
  int _txNextSeq = 0;
  int _txUnackedSeq = 0;
  int _rxExpectedSeq = 0;
  int _nextStreamId = 1;

  final Map<int, _TxEntry> _txWindow = {};
  final List<Completer<void>> _windowWaiters = [];
  Completer<void>? _resetWaiter;

  final List<int> _rxBuf = [];
  final BytesBuilder _reasm = BytesBuilder(copy: false);
  final Map<int, _MuxStream> _streams = {};
  Future<void> _sendMsgChain = Future<void>.value();

  SgDropBleClient({
    required this.bleTx,
    required this.onLog,
    this.bridgeMode = 'ble',
    this.maxFramePayload = 460,
    this.windowSize = 4,
    this.retxMs = 650,
    this.uploadChunkSize = 32 * 1024,
  });

  String get channelLabel => bridgeMode == 'ws' ? 'Wi-Fi WS' : 'BLE 5.0';

  bool get isActive => _active && bleTx.connected;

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

  Uint8List _packFrame(int ftype, int flags, int seq, int ack, int sid, Uint8List body) {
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

  void _rawWrite(Uint8List wire) {
    if (!_active || !bleTx.connected) return;
    bleTx.writeBridgeRaw(wire, generation: _bridgeGen).catchError((Object e) {
      if (_active) onLog('BLE 透传写入异常: $e');
    });
  }

  void _notifyWindowWaiters() {
    if (_windowWaiters.isEmpty) return;
    final list = List<Completer<void>>.from(_windowWaiters);
    _windowWaiters.clear();
    for (final c in list) {
      if (!c.isCompleted) c.complete();
    }
  }

  Future<void> _waitWindowSlot(DateTime deadline) async {
    while (_txWindow.length >= windowSize && _active && bleTx.connected) {
      final rem = deadline.difference(DateTime.now());
      if (rem.isNegative || rem == Duration.zero) {
        throw TimeoutException('$channelLabel 透传发送窗口已满超时（请确认目标机 sg-duck-bridge 运行中）');
      }
      final c = Completer<void>();
      _windowWaiters.add(c);
      try {
        await c.future.timeout(
          rem < const Duration(milliseconds: 200) ? rem : const Duration(milliseconds: 200),
        );
      } on TimeoutException {
        _windowWaiters.remove(c);
      }
    }
    if (!_active || !bleTx.connected) {
      throw StateError('BLE 互传通道已关闭');
    }
  }

  Future<void> _sendReliable(Uint8List payload, {Duration timeout = const Duration(seconds: 25)}) {
    final fut = _sendMsgChain.catchError((_) {}).then((_) async {
      final deadline = DateTime.now().add(timeout);
      int offset = 0;
      bool first = true;
      while (true) {
        final end = math.min(offset + maxFramePayload, payload.length);
        final chunk = Uint8List.sublistView(payload, offset, end);
        offset = end;
        final more = offset < payload.length ? 1 : 0;
        final flags = more | (first ? 2 : 0);
        first = false;

        await _waitWindowSlot(deadline);
        final seq = _txNextSeq;
        _txNextSeq = (_txNextSeq + 1) & 0xFFFF;
        final wire = _packFrame(_ftData, flags, seq, _rxExpectedSeq, _sessionId, chunk);
        _txWindow[seq] = _TxEntry(wire, DateTime.now());
        _rawWrite(wire);

        if (more == 0) break;
      }
    });
    _sendMsgChain = fut;
    return fut;
  }

  Future<void> _sendMux(int mtype, int streamId, [Uint8List? body]) {
    final b = body ?? Uint8List(0);
    final msg = Uint8List(3 + b.length);
    msg[0] = mtype;
    msg[1] = (streamId >> 8) & 0xFF;
    msg[2] = streamId & 0xFF;
    if (b.isNotEmpty) {
      msg.setRange(3, 3 + b.length, b);
    }
    return _sendReliable(msg);
  }

  void _onRawBleBytes(Uint8List data) {
    if (!_active) return;
    _rxBuf.addAll(data);
    while (true) {
      final sep = _rxBuf.indexOf(0);
      if (sep < 0) {
        if (_rxBuf.length > 16384) _rxBuf.clear();
        break;
      }
      final rawFrame = Uint8List.fromList(_rxBuf.sublist(0, sep));
      _rxBuf.removeRange(0, sep + 1);
      if (rawFrame.isEmpty) continue;
      _handleWireFrame(rawFrame);
    }
  }

  void _processAck(int ack) {
    if (_txWindow.isEmpty) return;
    final inFlight = (_txNextSeq - _txUnackedSeq) & 0xFFFF;
    final advance = (ack - _txUnackedSeq) & 0xFFFF;
    if (advance > 0 && advance <= inFlight) {
      final keys = _txWindow.keys.toList();
      for (final s in keys) {
        if (((s - _txUnackedSeq) & 0xFFFF) < advance) {
          _txWindow.remove(s);
        }
      }
      _txUnackedSeq = ack;
      _notifyWindowWaiters();
    }
  }

  void _handleWireFrame(Uint8List encoded) {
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
    final ack = bd.getUint16(4, Endian.big);
    final sid = bd.getUint16(6, Endian.big);
    final payload = Uint8List.sublistView(decoded, 8, bodyAndHdrLen);

    if (ftype == _ftReset) {
      _peerSessionId = sid;
      _rxExpectedSeq = 0;
      _txNextSeq = 0;
      _txUnackedSeq = 0;
      _txWindow.clear();
      _reasm.clear();
      _notifyWindowWaiters();
      _rawWrite(_packFrame(_ftResetAck, 0, 0, 0, _sessionId, Uint8List(0)));
      return;
    }

    if (ftype == _ftResetAck) {
      _peerSessionId = sid;
      if (_resetWaiter != null && !_resetWaiter!.isCompleted) {
        _resetWaiter!.complete();
      }
      return;
    }

    if (ftype == _ftPing) {
      _rawWrite(_packFrame(_ftPong, 0, seq, 0, _sessionId, payload));
      return;
    }

    if (ftype == _ftAck) {
      _processAck(ack);
      return;
    }

    if (ftype == _ftData) {
      _processAck(ack);
      Uint8List? deliver;
      if (_peerSessionId == 0) {
        _peerSessionId = sid;
      } else if (sid != _peerSessionId) {
        _peerSessionId = sid;
        _rxExpectedSeq = 0;
        _reasm.clear();
      }
      if (seq == _rxExpectedSeq) {
        _rxExpectedSeq = (_rxExpectedSeq + 1) & 0xFFFF;
        if ((flags & 2) != 0) _reasm.clear();
        _reasm.add(payload);
        if ((flags & 1) == 0) {
          deliver = _reasm.takeBytes();
        }
      }
      _rawWrite(_packFrame(_ftAck, 0, 0, _rxExpectedSeq, _sessionId, Uint8List(0)));
      if (deliver != null) {
        _onMuxMessage(deliver);
      }
    }
  }

  void _onMuxMessage(Uint8List raw) {
    if (raw.length < 3) return;
    final mtype = raw[0];
    final streamId = (raw[1] << 8) | raw[2];
    final body = Uint8List.sublistView(raw, 3);
    final st = _streams[streamId];
    if (st == null) return;

    if (mtype == _msgOpenOk) {
      if (!st.openCompleter.isCompleted) st.openCompleter.complete('OK');
    } else if (mtype == _msgOpenErr) {
      final err = utf8.decode(body, allowMalformed: true);
      if (!st.openCompleter.isCompleted) st.openCompleter.complete(err.isEmpty ? 'open_err' : err);
    } else if (mtype == _msgData) {
      st.buffer.add(body);
      st.onBytes?.call(st.buffer.length);
    } else if (mtype == _msgEof) {
      st.remoteEof = true;
      if (!st.doneCompleter.isCompleted) st.doneCompleter.complete();
    } else if (mtype == _msgClose) {
      st.closed = true;
      if (!st.openCompleter.isCompleted) {
        st.openCompleter.completeError(StateError('目标机主动关闭了传输流'));
      }
      if (!st.doneCompleter.isCompleted) {
        st.doneCompleter.completeError(StateError('目标机传输流异常中断 (MSG_CLOSE)'));
      }
    }
  }

  int _allocStreamId() {
    final useParity = _peerSessionId != 0 && _peerSessionId != _sessionId;
    final wantOdd = _sessionId > _peerSessionId;
    while (true) {
      final sid = _nextStreamId;
      _nextStreamId = (_nextStreamId % 60000) + 1;
      if (useParity && ((sid & 1) == 1) != wantOdd) continue;
      if (!_streams.containsKey(sid)) return sid;
    }
  }

  Future<void> connect() async {
    if (!bleTx.connected) {
      throw StateError(
        bridgeMode == 'ws'
            ? '请先在「连接」页填写开发板 Wi-Fi IP'
            : '请先在「连接」页通过 BLE 5.0 连接 SG-DUCK',
      );
    }
    if (!bleTx.hasBridgeChars) {
      throw StateError(
        bridgeMode == 'ws'
            ? 'Wi-Fi 透传通道未就绪，请检查开发板 IP 与密码'
            : '当前开发板固件未发现 BLE 透传通道 (6e400004/05)，请确认固件为 V12+',
      );
    }
    await disconnect(sendStop: false);

    onLog('正在经 $channelLabel 开启 SG-Drop 无线透传通道...');
    final resp = await bleTx.send({'type': 'bridge_start', 'mode': bridgeMode});
    if (resp['ok'] == false) {
      throw StateError('开启 $channelLabel 透传失败: ${resp['msg'] ?? resp}');
    }
    if (resp['usbCdcConnected'] == false) {
      onLog('提示：开发板检测到 USB OTG 串口未就绪，仍尝试握手...');
    }

    _active = true;
    _sessionId = math.Random().nextInt(60000) + 1;
    _peerSessionId = 0;
    _txNextSeq = 0;
    _txUnackedSeq = 0;
    _rxExpectedSeq = 0;
    _txWindow.clear();
    _rxBuf.clear();
    _reasm.clear();

    try {
      _bridgeSub = await bleTx.subscribeBridge(_onRawBleBytes);
      _bridgeGen = bleTx.bridgeGeneration;
    } catch (_) {
      await disconnect(sendStop: true);
      rethrow;
    }

    _retxTimer = Timer.periodic(const Duration(milliseconds: 100), (_) {
      if (!_active || !bleTx.connected || bleTx.isBridgeWriteBusy) return;
      final now = DateTime.now();
      for (final entry in _txWindow.values) {
        if (now.difference(entry.sentAt).inMilliseconds >= retxMs) {
          entry.sentAt = now;
          _rawWrite(entry.wire);
        }
      }
    });

    // 与目标机 sg_serial_bridge.py 握手复位
    bool ok = false;
    try {
      ok = await _handshake(timeout: const Duration(seconds: 7));
    } catch (_) {
      await disconnect(sendStop: true);
      rethrow;
    }
    if (!ok) {
      await disconnect(sendStop: true);
      throw StateError('未收到目标机握手响应，请确认目标机已运行 sg-duck-bridge 且已开启 drop 服务');
    }
    onLog('SG-Drop $channelLabel 无线透传握手成功');
  }

  Future<bool> _handshake({Duration timeout = const Duration(seconds: 6)}) async {
    final deadline = DateTime.now().add(timeout);
    while (DateTime.now().isBefore(deadline) && _active && bleTx.connected) {
      _txNextSeq = 0;
      _txUnackedSeq = 0;
      _rxExpectedSeq = 0;
      _txWindow.clear();
      _resetWaiter = Completer<void>();
      _rawWrite(_packFrame(_ftReset, 0, 0, 0, _sessionId, Uint8List(0)));
      try {
        await _resetWaiter!.future.timeout(const Duration(milliseconds: 650));
        return true;
      } on TimeoutException {
        // retry
      }
    }
    return false;
  }

  Future<void> disconnect({bool sendStop = true}) async {
    final wasActive = _active;
    _active = false;
    _retxTimer?.cancel();
    _retxTimer = null;
    await _bridgeSub?.cancel();
    _bridgeSub = null;
    await bleTx.unsubscribeBridge();

    _notifyWindowWaiters();
    for (final st in _streams.values) {
      if (!st.openCompleter.isCompleted) {
        st.openCompleter.completeError(StateError('BLE 互传通道已断开'));
      }
      if (!st.doneCompleter.isCompleted) {
        st.doneCompleter.completeError(StateError('BLE 互传通道已断开'));
      }
    }
    _streams.clear();
    _txWindow.clear();
    _rxBuf.clear();
    _reasm.clear();

    if (sendStop && wasActive && bleTx.connected) {
      try {
        await bleTx.send({'type': 'bridge_stop'});
        onLog('已关闭 BLE 无线透传通道');
      } catch (_) {}
    }
  }

  Future<_HttpResponseData> _httpRequest(
    String method,
    String path, {
    Uint8List? body,
    String? contentType,
    Map<String, String>? extraHeaders,
    Duration timeout = const Duration(seconds: 45),
    void Function(int receivedBytes)? onReceiveBytes,
  }) async {
    if (!isActive) throw StateError('SG-Drop BLE 通道未连接');
    final sid = _allocStreamId();
    final st = _MuxStream(sid, onBytes: onReceiveBytes);
    _streams[sid] = st;

    try {
      await _sendMux(_msgOpen, sid, Uint8List.fromList(utf8.encode('drop')));
      final openRes = await st.openCompleter.future.timeout(
        const Duration(seconds: 10),
        onTimeout: () => 'timeout',
      );
      if (openRes != 'OK') {
        throw StateError('目标机未开放 drop 通道 ($openRes)，请确认目标机已运行 sg_drop.py');
      }

      final payload = body ?? Uint8List(0);
      final reqHdr = StringBuffer()
        ..write('$method $path HTTP/1.1\r\n')
        ..write('Host: 127.0.0.1\r\n')
        ..write('Connection: close\r\n')
        ..write('Content-Length: ${payload.length}\r\n');
      if (contentType != null) {
        reqHdr.write('Content-Type: $contentType\r\n');
      }
      if (extraHeaders != null) {
        extraHeaders.forEach((k, v) {
          reqHdr.write('$k: $v\r\n');
        });
      }
      reqHdr.write('\r\n');
      final hdrBytes = Uint8List.fromList(utf8.encode(reqHdr.toString()));

      final fullReq = Uint8List(hdrBytes.length + payload.length);
      fullReq.setRange(0, hdrBytes.length, hdrBytes);
      if (payload.isNotEmpty) {
        fullReq.setRange(hdrBytes.length, fullReq.length, payload);
      }

      const sliceSize = 2048;
      for (int off = 0; off < fullReq.length; off += sliceSize) {
        final end = math.min(off + sliceSize, fullReq.length);
        await _sendMux(_msgData, sid, Uint8List.sublistView(fullReq, off, end));
      }
      await _sendMux(_msgEof, sid);
      st.localEof = true;

      await st.doneCompleter.future.timeout(timeout);
      final rawResp = st.buffer.takeBytes();
      return _parseHttpResponse(rawResp);
    } finally {
      _streams.remove(sid);
      final cleanBothEof = st.localEof && st.remoteEof;
      if (isActive && !st.closed && !cleanBothEof) {
        unawaited(_sendMux(_msgClose, sid).catchError((_) {}));
      }
    }
  }

  _HttpResponseData _parseHttpResponse(Uint8List raw) {
    int sepIdx = -1;
    for (int i = 0; i <= raw.length - 4; i++) {
      if (raw[i] == 13 && raw[i + 1] == 10 && raw[i + 2] == 13 && raw[i + 3] == 10) {
        sepIdx = i;
        break;
      }
    }
    if (sepIdx < 0) {
      throw FormatException('收到不完整的 HTTP 响应 (${raw.length} B)');
    }
    final headerText = utf8.decode(Uint8List.sublistView(raw, 0, sepIdx), allowMalformed: true);
    final lines = headerText.split('\r\n');
    if (lines.isEmpty) throw const FormatException('HTTP 状态行为空');
    final statusParts = lines.first.split(' ');
    final statusCode = statusParts.length >= 2 ? (int.tryParse(statusParts[1]) ?? 500) : 500;
    final headers = <String, String>{};
    for (int i = 1; i < lines.length; i++) {
      final idx = lines[i].indexOf(':');
      if (idx > 0) {
        headers[lines[i].substring(0, idx).trim().toLowerCase()] =
            lines[i].substring(idx + 1).trim();
      }
    }
    var body = Uint8List.sublistView(raw, sepIdx + 4);
    final clRaw = headers['content-length'];
    if (clRaw != null) {
      final expectedLen = int.tryParse(clRaw);
      if (expectedLen == null || expectedLen < 0) {
        throw FormatException('无效的 Content-Length: $clRaw');
      }
      if (body.length < expectedLen) {
        throw FormatException('HTTP 响应体被截断 (${body.length} / $expectedLen B)');
      }
      if (body.length > expectedLen) {
        body = Uint8List.sublistView(body, 0, expectedLen);
      }
    }
    return _HttpResponseData(statusCode: statusCode, headers: headers, body: body);
  }

  // ===================== High-Level SG-Drop API =====================

  Future<Map<String, dynamic>> fetchInfo() async {
    final resp = await _httpRequest('GET', '/api/info');
    if (resp.statusCode != 200) {
      throw StateError('读取 SG-Drop 状态失败 (HTTP ${resp.statusCode})');
    }
    return jsonDecode(utf8.decode(resp.body)) as Map<String, dynamic>;
  }

  Future<Map<String, dynamic>> poll(int rev) async {
    final resp = await _httpRequest(
      'GET',
      '/api/poll?rev=$rev',
      timeout: const Duration(seconds: 15),
    );
    if (resp.statusCode != 200) {
      throw StateError('轮询失败 (HTTP ${resp.statusCode})');
    }
    return jsonDecode(utf8.decode(resp.body)) as Map<String, dynamic>;
  }

  Future<DropItem> sendText(String text) async {
    final body = Uint8List.fromList(utf8.encode(jsonEncode({'text': text})));
    final resp = await _httpRequest(
      'POST',
      '/api/text',
      body: body,
      contentType: 'application/json',
    );
    if (resp.statusCode != 200) {
      throw StateError('发送文字失败: ${utf8.decode(resp.body, allowMalformed: true)}');
    }
    final j = jsonDecode(utf8.decode(resp.body)) as Map<String, dynamic>;
    return DropItem.fromJson(j['item'] as Map<String, dynamic>);
  }

  Future<DropItem> uploadFileFromPath(
    String filename,
    String filePath,
    int totalSize, {
    void Function(double progress, String statusText)? onProgress,
  }) async {
    final file = File(filePath);
    final diskSize = await file.length();
    final actualSize = diskSize >= 0 ? diskSize : totalSize;
    final raf = await file.open(mode: FileMode.read);
    try {
      return await _uploadStreaming(
        filename: filename,
        totalSize: actualSize,
        readSlice: (int offset, int length) async {
          await raf.setPosition(offset);
          return raf.read(length);
        },
        onProgress: onProgress,
      );
    } finally {
      await raf.close();
    }
  }

  Future<DropItem> uploadFile(
    String filename,
    Uint8List bytes, {
    void Function(double progress, String statusText)? onProgress,
  }) {
    return _uploadStreaming(
      filename: filename,
      totalSize: bytes.length,
      readSlice: (int offset, int length) async =>
          Uint8List.sublistView(bytes, offset, offset + length),
      onProgress: onProgress,
    );
  }

  Future<DropItem> _uploadStreaming({
    required String filename,
    required int totalSize,
    required Future<Uint8List> Function(int offset, int length) readSlice,
    void Function(double progress, String statusText)? onProgress,
  }) async {
    final sw = Stopwatch()..start();
    onProgress?.call(0.0, '初始化传输...');

    final initBody = Uint8List.fromList(
      utf8.encode(jsonEncode({'filename': filename, 'size': totalSize})),
    );
    final initResp = await _httpRequest(
      'POST',
      '/api/upload/init',
      body: initBody,
      contentType: 'application/json',
    );
    if (initResp.statusCode != 200) {
      throw StateError('初始化上传失败: ${utf8.decode(initResp.body, allowMalformed: true)}');
    }
    final initJson = jsonDecode(utf8.decode(initResp.body)) as Map<String, dynamic>;
    final uploadId = initJson['uploadId']?.toString() ?? '';
    if (uploadId.isEmpty) throw StateError('未返回 uploadId');

    final digestSink = _DigestSink();
    final hashSink = sha256.startChunkedConversion(digestSink);

    int offset = 0;
    while (offset < totalSize) {
      final wantLen = math.min(uploadChunkSize, totalSize - offset);
      final slice = await readSlice(offset, wantLen);
      if (slice.length != wantLen) {
        throw StateError('读取本地文件异常（文件长度变化或已截断）');
      }

      bool chunkOk = false;
      Object? lastErr;
      for (int attempt = 1; attempt <= 3; attempt++) {
        try {
          final r = await _httpRequest(
            'POST',
            '/api/upload/chunk?id=${Uri.encodeQueryComponent(uploadId)}&offset=$offset',
            body: slice,
            contentType: 'application/octet-stream',
            timeout: const Duration(seconds: 60),
          );
          if (r.statusCode != 200) {
            throw StateError('HTTP ${r.statusCode}');
          }
          chunkOk = true;
          break;
        } catch (e) {
          lastErr = e;
          if (!isActive || attempt == 3) break;
          await Future.delayed(Duration(milliseconds: 500 * attempt));
        }
      }
      if (!chunkOk) {
        throw StateError('分片上传失败: $lastErr');
      }

      hashSink.add(slice);
      offset += slice.length;
      final pct = totalSize == 0 ? 1.0 : (offset / totalSize).clamp(0.0, 1.0);
      final secs = math.max(0.1, sw.elapsedMilliseconds / 1000.0);
      final kbps = (offset / 1024.0) / secs;
      onProgress?.call(
        pct,
        '${(pct * 100).round()}% · ${kbps.toStringAsFixed(1)} KB/s',
      );
    }

    onProgress?.call(0.99, '校验 SHA-256...');
    hashSink.close();
    final digest = digestSink.value?.toString() ?? '';
    final finBody = Uint8List.fromList(
      utf8.encode(jsonEncode({'uploadId': uploadId, 'sha256': digest})),
    );
    final finResp = await _httpRequest(
      'POST',
      '/api/upload/finish',
      body: finBody,
      contentType: 'application/json',
    );
    if (finResp.statusCode != 200) {
      throw StateError('完成校验失败: ${utf8.decode(finResp.body, allowMalformed: true)}');
    }
    final finJson = jsonDecode(utf8.decode(finResp.body)) as Map<String, dynamic>;
    onProgress?.call(1.0, '传输完成');
    return DropItem.fromJson(finJson['item'] as Map<String, dynamic>);
  }

  Future<File> downloadFileToTemp(
    String itemId,
    int expectedSize,
    String expectedSha256, {
    void Function(double progress)? onProgress,
  }) async {
    final ts = DateTime.now().microsecondsSinceEpoch;
    final rand = math.Random().nextInt(0x7FFFFFFF);
    final tempFile = File(
      '${Directory.systemTemp.path}${Platform.pathSeparator}sg_drop_dl_${ts}_$rand.part',
    );
    final sink = tempFile.openWrite();
    bool sinkClosed = false;

    final digestSink = _DigestSink();
    final hashSink = sha256.startChunkedConversion(digestSink);

    try {
      final path = '/api/download/${Uri.encodeComponent(itemId)}';
      int received = 0;

      if (expectedSize <= 0) {
        final resp = await _httpRequest(
          'GET',
          path,
          timeout: const Duration(seconds: 45),
        );
        if (resp.statusCode != 200) {
          throw StateError('下载失败 (HTTP ${resp.statusCode})');
        }
        if (resp.body.isNotEmpty) {
          sink.add(resp.body);
          await sink.flush();
          hashSink.add(resp.body);
          received = resp.body.length;
        }
      } else {
        while (received < expectedSize) {
          final chunkEnd = math.min(received + _downloadChunkSize - 1, expectedSize - 1);
          final expectedChunkLen = chunkEnd - received + 1;
          final baseReceived = received;

          _HttpResponseData? resp;
          Object? lastErr;
          for (int attempt = 1; attempt <= 3; attempt++) {
            try {
              final r = await _httpRequest(
                'GET',
                path,
                extraHeaders: {'Range': 'bytes=$baseReceived-$chunkEnd'},
                timeout: const Duration(seconds: 45),
                onReceiveBytes: (rxBytes) {
                  final chunkDone = math.min(rxBytes, expectedChunkLen);
                  final pct = ((baseReceived + chunkDone) / expectedSize).clamp(0.0, 0.99);
                  onProgress?.call(pct);
                },
              );
              if (r.statusCode != 206 && r.statusCode != 200) {
                throw StateError('下载分片失败 (HTTP ${r.statusCode})');
              }
              if (r.statusCode == 206 && r.body.isEmpty) {
                throw StateError('下载分片返回空数据 ($baseReceived-$chunkEnd)');
              }
              resp = r;
              break;
            } catch (e) {
              lastErr = e;
              if (!isActive || attempt == 3) break;
              await Future.delayed(Duration(milliseconds: 500 * attempt));
            }
          }
          if (resp == null) {
            throw lastErr ?? StateError('下载分片失败');
          }

          if (resp.statusCode == 200) {
            final Uint8List slice;
            if (baseReceived == 0) {
              slice = resp.body;
            } else if (resp.body.length > baseReceived) {
              slice = Uint8List.sublistView(resp.body, baseReceived);
            } else {
              throw StateError('服务端返回 200 但长度不足 (${resp.body.length} / $expectedSize B)');
            }
            if (slice.isNotEmpty) {
              sink.add(slice);
              await sink.flush();
              hashSink.add(slice);
              received += slice.length;
            }
            onProgress?.call((received / expectedSize).clamp(0.0, 0.99));
            break;
          } else {
            sink.add(resp.body);
            await sink.flush();
            hashSink.add(resp.body);
            received += resp.body.length;
            onProgress?.call((received / expectedSize).clamp(0.0, 0.99));
          }
        }
        if (received != expectedSize) {
          throw StateError('下载文件大小不匹配 ($received / $expectedSize B)');
        }
      }

      await sink.flush();
      await sink.close();
      sinkClosed = true;

      hashSink.close();
      final actualSha = digestSink.value?.toString() ?? '';
      final wantSha = expectedSha256.trim().toLowerCase();
      if (wantSha.isNotEmpty && actualSha.toLowerCase() != wantSha) {
        throw StateError('文件 SHA-256 校验失败，可能传输已损坏');
      }

      onProgress?.call(1.0);
      return tempFile;
    } catch (_) {
      if (!sinkClosed) {
        try {
          await sink.close();
        } catch (_) {}
      }
      try {
        if (await tempFile.exists()) {
          await tempFile.delete();
        }
      } catch (_) {}
      rethrow;
    }
  }

  Future<void> deleteItem(String itemId) async {
    await _httpRequest('DELETE', '/api/items/${Uri.encodeComponent(itemId)}');
  }

  Future<void> clearItems() async {
    await _httpRequest('DELETE', '/api/items');
  }
}
