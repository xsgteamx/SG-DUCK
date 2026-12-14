import 'dart:convert';
import 'dart:typed_data';
import 'package:http/http.dart' as http;

class WifiTransport {
  final void Function(Map<String, dynamic> obj) onMessage;
  final void Function(String msg) onLog;
  final String Function() getEndpoint;
  final String Function() getToken;

  WifiTransport({
    required this.onMessage,
    required this.onLog,
    required this.getEndpoint,
    required this.getToken,
  });

  bool get hasEndpoint => getEndpoint().trim().isNotEmpty;

  String getBaseUrl() {
    final raw = getEndpoint().trim();
    if (raw.isEmpty) {
      throw StateError('请先填写开发板 Wi-Fi IP（例如 192.168.1.123 或 192.168.4.1）');
    }
    final cleaned = raw.endsWith('/') ? raw.substring(0, raw.length - 1) : raw;
    return cleaned.startsWith('http://') || cleaned.startsWith('https://')
        ? cleaned
        : 'http://$cleaned';
  }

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

    final decoded = jsonDecode(utf8.decode(res.bodyBytes));
    if (decoded is! Map<String, dynamic>) {
      throw FormatException('设备返回非 JSON 响应 (HTTP ${res.statusCode})');
    }
    if (obj['silent'] != true) {
      onMessage(decoded);
    }
    return decoded;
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
    final qp = <String, String>{
      ...?query,
      'token': getToken(),
    };
    final uri = Uri.parse('$base$endpointPath').replace(queryParameters: qp);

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
    final decoded = jsonDecode(body);
    if (decoded is Map<String, dynamic>) {
      return decoded;
    }
    return {'ok': false, 'msg': 'HTTP ${streamed.statusCode}'};
  }

  Future<Uint8List> downloadBytes(
    String endpointPath, {
    Map<String, String>? query,
  }) async {
    final base = getBaseUrl();
    final qp = <String, String>{
      ...?query,
      'token': getToken(),
    };
    final uri = Uri.parse('$base$endpointPath').replace(queryParameters: qp);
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
