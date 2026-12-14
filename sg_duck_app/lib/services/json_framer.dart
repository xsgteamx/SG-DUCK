import 'dart:async';
import 'dart:convert';
import 'dart:typed_data';

class JsonStreamFramer {
  String _buf = '';
  final void Function(Map<String, dynamic> obj) onJson;
  final void Function(String msg) onLog;

  JsonStreamFramer({required this.onJson, required this.onLog});

  void reset() {
    _buf = '';
  }

  void push(String chunk) {
    _buf += chunk;
    if (_buf.length > 32768) {
      _buf = _buf.substring(_buf.length - 16384);
    }
    while (true) {
      final start = _buf.indexOf('{');
      if (start < 0) {
        if (_buf.length > 2048) {
          _buf = _buf.substring(_buf.length - 512);
        }
        return;
      }
      if (start > 0) {
        _buf = _buf.substring(start);
      }

      int depth = 0;
      bool inStr = false;
      bool esc = false;
      int end = -1;

      for (int i = 0; i < _buf.length; i++) {
        final ch = _buf[i];
        if (esc) {
          esc = false;
          continue;
        }
        if (ch == r'\') {
          esc = true;
          continue;
        }
        if (ch == '"') {
          inStr = !inStr;
          continue;
        }
        if (inStr) continue;
        if (ch == '{') {
          depth++;
        } else if (ch == '}') {
          depth--;
          if (depth == 0) {
            end = i;
            break;
          }
        }
      }

      if (end < 0) return;

      final raw = _buf.substring(0, end + 1);
      _buf = _buf.substring(end + 1);
      try {
        final decoded = jsonDecode(raw);
        if (decoded is Map<String, dynamic>) {
          onJson(decoded);
        }
      } catch (e) {
        onLog('JSON 解析失败: $e');
      }
    }
  }
}

class _PendingRequest {
  final Completer<Map<String, dynamic>> completer;
  final Timer timer;
  final String expectType;

  _PendingRequest({
    required this.completer,
    required this.timer,
    required this.expectType,
  });
}

class ResponseQueue {
  final List<_PendingRequest> _pending = [];

  static String normalizeExpectType(String? type) {
    final t = type ?? '';
    if (t.startsWith('msc_')) return 'msc_status';
    if (t == 'hid_led_clear') return 'hid_led_status';
    return t;
  }

  Future<Map<String, dynamic>> wait(int timeoutMs, String? expectType) {
    final completer = Completer<Map<String, dynamic>>();
    late _PendingRequest item;
    final timer = Timer(Duration(milliseconds: timeoutMs), () {
      _pending.remove(item);
      if (!completer.isCompleted) {
        completer.completeError(
          TimeoutException('等待设备响应超时 (${(timeoutMs / 1000).round()}s)'),
        );
      }
    });
    item = _PendingRequest(
      completer: completer,
      timer: timer,
      expectType: normalizeExpectType(expectType),
    );
    _pending.add(item);
    return completer.future;
  }

  bool cancel(Future<Map<String, dynamic>> future) {
    final idx = _pending.indexWhere((x) => identical(x.completer.future, future));
    if (idx < 0) return false;
    final item = _pending.removeAt(idx);
    item.timer.cancel();
    return true;
  }

  void resolve(Map<String, dynamic> obj) {
    if (obj['msg'] == 'ready' || obj['type'] == 'type_done') return;
    final objType = normalizeExpectType(obj['type']?.toString());
    int idx = objType.isNotEmpty
        ? _pending.indexWhere((x) => x.expectType == objType)
        : -1;
    if (idx < 0 && objType == 'bridge_status') {
      idx = _pending.indexWhere(
        (x) => x.expectType == 'bridge_start' || x.expectType == 'bridge_stop',
      );
    }
    if (idx < 0 && (obj['ok'] == false || objType.isEmpty)) {
      idx = 0;
    }
    if (idx < 0 || idx >= _pending.length) return;
    final item = _pending.removeAt(idx);
    item.timer.cancel();
    if (!item.completer.isCompleted) {
      item.completer.complete(obj);
    }
  }

  void clear(String reason) {
    final copy = List<_PendingRequest>.from(_pending);
    _pending.clear();
    for (final item in copy) {
      item.timer.cancel();
      if (!item.completer.isCompleted) {
        item.completer.completeError(StateError(reason));
      }
    }
  }
}

Uint8List buildFramedPacket(Map<String, dynamic> obj) {
  final body = utf8.encode(jsonEncode(obj));
  final head = utf8.encode('\nESPMSG:${body.length}\n');
  final pkt = Uint8List(head.length + body.length);
  pkt.setRange(0, head.length, head);
  pkt.setRange(head.length, pkt.length, body);
  return pkt;
}

int estimateBleTimeoutMs(Map<String, dynamic> obj, int byteLen) {
  if (obj['type'] == 'wifi_scan') return 20000;
  if (byteLen > 4096) {
    return ((byteLen / 4500).ceil() * 1000 + 15000).clamp(15000, 180000);
  }
  return 12000;
}
