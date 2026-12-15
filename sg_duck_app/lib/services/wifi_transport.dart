import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'dart:typed_data';
import 'package:http/http.dart' as http;
import 'ble_transport.dart';

class WifiTransport implements SgBridgeTransport {
  final void Function(Map<String, dynamic> obj) onMessage;
  final void Function(String msg) onLog;
  final String Function() getEndpoint;
  final String Function() getToken;
  bool _loggedCleartextNotice = false;

  WebSocket? _bridgeWs;
  StreamController<List<int>>? _bridgeCtrl;
  int _bridgeGen = 0;
  String _lastWsToken = '';

  WifiTransport({
    required this.onMessage,
    required this.onLog,
    required this.getEndpoint,
    required this.getToken,
  });

  bool get hasEndpoint => getEndpoint().trim().isNotEmpty;

  @override
  bool get connected => hasEndpoint;

  @override
  bool get hasBridgeChars => hasEndpoint;

  @override
  int get bridgeGeneration => _bridgeGen;

  @override
  bool get isBridgeWriteBusy => false;

  String getBridgeWsUrl({String? overrideToken}) {
    final uri = Uri.parse(getBaseUrl());
    final tok = (overrideToken ?? '').trim();
    if (tok.isEmpty) {
      throw StateError('缺少一次性 WS 桥接令牌（已禁止将长期连接密码拼入 URL）');
    }
    return 'ws://${uri.host}:81/bridge?token=${Uri.encodeQueryComponent(tok)}';
  }

  String getBaseUrl() {
    final raw = getEndpoint().trim();
    if (raw.isEmpty) {
      throw StateError('请先填写开发板 Wi-Fi IP（例如 192.168.1.123 或 192.168.4.1）');
    }
    final cleaned = raw.endsWith('/') ? raw.substring(0, raw.length - 1) : raw;
    final url = cleaned.startsWith('http://') || cleaned.startsWith('https://')
        ? cleaned
        : 'http://$cleaned';
    if (url.startsWith('http://') && !_loggedCleartextNotice) {
      _loggedCleartextNotice = true;
      onLog('提示：局域网 Wi-Fi HTTP 为明文传输，请仅在可信隔离局域网使用');
    }
    return url;
  }

  @override
  Future<Map<String, dynamic>> send(Map<String, dynamic> obj) async {
    final base = getBaseUrl();
    final token = getToken();
    final payload = Map<String, dynamic>.from(obj);
    payload['token'] = token;
    final bodyStr = jsonEncode(payload);
    final timeoutSec = obj['type'] == 'wifi_scan'
        ? 20
        : (bodyStr.length / 20000).ceil().clamp(0, 120) + 10;

    final res = await http
        .post(
          Uri.parse('$base/api/message'),
          headers: {
            'Content-Type': 'application/json',
            'X-Auth-Token': token,
          },
          body: bodyStr,
        )
        .timeout(Duration(seconds: timeoutSec));

    dynamic decoded;
    try {
      decoded = jsonDecode(utf8.decode(res.bodyBytes));
    } catch (_) {
      throw FormatException('设备返回非 JSON 响应 (HTTP ${res.statusCode})');
    }
    if (decoded is! Map<String, dynamic>) {
      throw FormatException('设备返回非 JSON 响应 (HTTP ${res.statusCode})');
    }
    final result = Map<String, dynamic>.from(decoded);
    if ((res.statusCode < 200 || res.statusCode >= 300) && result['ok'] != false) {
      result['ok'] = false;
      result['msg'] ??= 'HTTP ${res.statusCode}';
    }
    if (result['ok'] != false &&
        result['wsToken'] is String &&
        (result['wsToken'] as String).isNotEmpty) {
      _lastWsToken = result['wsToken'] as String;
    }
    if (obj['silent'] != true) {
      onMessage(result);
    }
    return result;
  }

  @override
  Future<StreamSubscription<List<int>>> subscribeBridge(
    void Function(Uint8List data) onData,
  ) async {
    await unsubscribeBridge();
    final oneTimeToken = _lastWsToken.trim();
    _lastWsToken = '';
    final url = getBridgeWsUrl(overrideToken: oneTimeToken);
    final ws = await WebSocket.connect(url).timeout(const Duration(seconds: 6));
    _bridgeWs = ws;
    final ctrl = StreamController<List<int>>();
    _bridgeCtrl = ctrl;
    ws.listen(
      (event) {
        if (ctrl.isClosed) return;
        if (event is Uint8List) {
          ctrl.add(event);
        } else if (event is List<int>) {
          ctrl.add(event);
        }
      },
      onError: (Object e) {
        onLog('Wi-Fi WS 透传异常: $e');
      },
      onDone: () {
        if (_bridgeWs == ws) _bridgeWs = null;
        if (!ctrl.isClosed) ctrl.close();
      },
    );
    return ctrl.stream.listen((bytes) {
      if (bytes.isEmpty) return;
      onData(bytes is Uint8List ? bytes : Uint8List.fromList(bytes));
    });
  }

  @override
  Future<void> unsubscribeBridge() async {
    _bridgeGen++;
    final ws = _bridgeWs;
    _bridgeWs = null;
    if (ws != null) {
      try {
        await ws.close();
      } catch (_) {}
    }
    final ctrl = _bridgeCtrl;
    _bridgeCtrl = null;
    if (ctrl != null && !ctrl.isClosed) {
      try {
        await ctrl.close();
      } catch (_) {}
    }
  }

  @override
  Future<void> writeBridgeRaw(Uint8List bytes, {int? generation}) async {
    final expectedGen = generation ?? _bridgeGen;
    final ws = _bridgeWs;
    if (expectedGen != _bridgeGen || ws == null || ws.readyState != WebSocket.open) {
      throw StateError('Wi-Fi WS 透传通道未就绪');
    }
    ws.add(bytes);
  }

  Future<Map<String, dynamic>> uploadMultipart({
    required String endpointPath,
    required String fieldName,
    required String filename,
    required Uint8List bytes,
    Map<String, String>? query,
    void Function(double progress)? onProgress,
  }) async {
    final base = getBaseUrl();
    final qp = query == null ? const <String, String>{} : Map<String, String>.from(query);
    final uri = Uri.parse('$base$endpointPath').replace(
      queryParameters: qp.isEmpty ? null : qp,
    );

    final req = http.MultipartRequest('POST', uri);
    req.headers['X-Auth-Token'] = getToken();

    final total = bytes.length;
    const chunkSize = 16384;
    int sent = 0;

    Stream<List<int>> byteStream() async* {
      for (int off = 0; off < total; off += chunkSize) {
        final end = (off + chunkSize > total) ? total : off + chunkSize;
        final chunk = bytes.sublist(off, end);
        sent += chunk.length;
        onProgress?.call(total > 0 ? sent / total : 1.0);
        yield chunk;
      }
    }

    req.files.add(
      http.MultipartFile(
        fieldName,
        byteStream(),
        total,
        filename: filename,
      ),
    );

    final streamed = await req.send().timeout(const Duration(seconds: 180));
    final body = await streamed.stream.bytesToString();
    try {
      final decoded = jsonDecode(body);
      if (decoded is Map<String, dynamic>) {
        final result = Map<String, dynamic>.from(decoded);
        if ((streamed.statusCode < 200 || streamed.statusCode >= 300) &&
            result['ok'] != false) {
          result['ok'] = false;
          result['msg'] ??= 'HTTP ${streamed.statusCode}';
        }
        return result;
      }
    } catch (_) {
      // 非 JSON 响应回退下方统一错误格式
    }
    return {'ok': false, 'msg': 'HTTP ${streamed.statusCode}'};
  }

  Future<Uint8List> downloadBytes(
    String endpointPath, {
    Map<String, String>? query,
  }) async {
    final base = getBaseUrl();
    final qp = query == null ? const <String, String>{} : Map<String, String>.from(query);
    final uri = Uri.parse('$base$endpointPath').replace(
      queryParameters: qp.isEmpty ? null : qp,
    );
    final res = await http.get(
      uri,
      headers: {'X-Auth-Token': getToken()},
    ).timeout(const Duration(seconds: 120));
    if (res.statusCode != 200) {
      throw StateError('下载失败 (HTTP ${res.statusCode})');
    }
    return res.bodyBytes;
  }
}
