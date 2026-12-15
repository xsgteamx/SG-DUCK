import 'dart:convert';
import 'dart:io';
import 'dart:math' as math;
import 'dart:typed_data';
import 'package:crypto/crypto.dart';

enum ControlMode { ble, wifi }

class SpeedPreset {
  final String key;
  final String label;
  final int charDelay;
  final int riskDelay;
  final int lineDelay;
  final int lineStartDelay;
  final int chunkSize;
  final int chunkDelay;
  final int keyHold;

  const SpeedPreset({
    required this.key,
    required this.label,
    required this.charDelay,
    required this.riskDelay,
    required this.lineDelay,
    required this.lineStartDelay,
    required this.chunkSize,
    required this.chunkDelay,
    this.keyHold = 0,
  });

  static const List<SpeedPreset> all = [
    SpeedPreset(
      key: 'anti_jitter',
      label: '防抖动 25ms',
      charDelay: 25,
      riskDelay: 45,
      lineDelay: 140,
      lineStartDelay: 20,
      chunkSize: 64,
      chunkDelay: 120,
      keyHold: 6,
    ),
    SpeedPreset(
      key: 'safe',
      label: '保守 20ms',
      charDelay: 20,
      riskDelay: 20,
      lineDelay: 100,
      lineStartDelay: 0,
      chunkSize: 76,
      chunkDelay: 50,
      keyHold: 3,
    ),
    SpeedPreset(
      key: 'normal',
      label: '推荐 10ms',
      charDelay: 10,
      riskDelay: 10,
      lineDelay: 50,
      lineStartDelay: 0,
      chunkSize: 76,
      chunkDelay: 30,
      keyHold: 2,
    ),
    SpeedPreset(
      key: 'fast',
      label: '激进 5ms',
      charDelay: 5,
      riskDelay: 5,
      lineDelay: 30,
      lineStartDelay: 0,
      chunkSize: 76,
      chunkDelay: 20,
    ),
    SpeedPreset(
      key: 'extreme',
      label: '极限 2ms',
      charDelay: 2,
      riskDelay: 2,
      lineDelay: 20,
      lineStartDelay: 0,
      chunkSize: 76,
      chunkDelay: 10,
    ),
    SpeedPreset(
      key: 'turbo',
      label: '狂暴 1ms',
      charDelay: 1,
      riskDelay: 1,
      lineDelay: 5,
      lineStartDelay: 0,
      chunkSize: 76,
      chunkDelay: 0,
    ),
    SpeedPreset(
      key: 'max',
      label: '硬件极速 0ms',
      charDelay: 0,
      riskDelay: 0,
      lineDelay: 2,
      lineStartDelay: 0,
      chunkSize: 240,
      chunkDelay: 0,
    ),
  ];

  static SpeedPreset byKey(String key) {
    return all.firstWhere((p) => p.key == key, orElse: () => all[4]);
  }
}

class TypingConfig {
  int charDelay;
  int riskDelay;
  int lineDelay;
  int lineStartDelay;
  int chunkSize;
  int chunkDelay;
  int keyHold;
  int startDelay;

  TypingConfig({
    this.charDelay = 2,
    this.riskDelay = 2,
    this.lineDelay = 20,
    this.lineStartDelay = 0,
    this.chunkSize = 76,
    this.chunkDelay = 10,
    this.keyHold = 0,
    this.startDelay = 2000,
  });

  void applyPreset(SpeedPreset p) {
    charDelay = p.charDelay;
    riskDelay = p.riskDelay;
    lineDelay = p.lineDelay;
    lineStartDelay = p.lineStartDelay;
    chunkSize = p.chunkSize;
    chunkDelay = p.chunkDelay;
    keyHold = p.keyHold;
  }

  Map<String, dynamic> toJson() => {
        'charDelay': charDelay,
        'riskDelay': riskDelay,
        'lineDelay': lineDelay,
        'lineStartDelay': lineStartDelay,
        'chunkSize': chunkSize,
        'chunkDelay': chunkDelay,
        'keyHold': keyHold,
        'startDelay': startDelay,
      };
}

class MacroItem {
  String id;
  String name;
  String kind; // macro | key | text
  String desc;
  String content;

  MacroItem({
    required this.id,
    required this.name,
    required this.kind,
    required this.desc,
    required this.content,
  });

  factory MacroItem.fromJson(Map<String, dynamic> j) => MacroItem(
        id: (j['id'] ?? 'm_${DateTime.now().millisecondsSinceEpoch}').toString(),
        name: (j['name'] ?? '').toString(),
        kind: (j['kind'] ?? 'macro').toString(),
        desc: (j['desc'] ?? '').toString(),
        content: (j['content'] ?? '').toString(),
      );

  Map<String, dynamic> toJson() => {
        'id': id,
        'name': name,
        'kind': kind,
        'desc': desc,
        'content': content,
      };
}

class WifiNetworkInfo {
  final String ssid;
  final int rssi;
  final int channel;
  final bool encrypted;

  const WifiNetworkInfo({
    required this.ssid,
    required this.rssi,
    required this.channel,
    required this.encrypted,
  });

  factory WifiNetworkInfo.fromJson(Map<String, dynamic> j) => WifiNetworkInfo(
        ssid: (j['ssid'] ?? '').toString(),
        rssi: (j['rssi'] is num) ? (j['rssi'] as num).toInt() : -99,
        channel: (j['channel'] is num) ? (j['channel'] as num).toInt() : 0,
        encrypted: j['encrypted'] == true,
      );
}

class FsFileItem {
  final String name;
  final int size;

  const FsFileItem({required this.name, required this.size});

  factory FsFileItem.fromJson(Map<String, dynamic> j) => FsFileItem(
        name: (j['name'] ?? '').toString(),
        size: (j['size'] is num) ? (j['size'] as num).toInt() : 0,
      );
}

class DropItem {
  final String id;
  final String kind; // text | file
  final String fromRole;
  final String fromName;
  final String toRole;
  final String toName;
  final String direction; // in | out
  final double createdAt;
  final String text;
  final String filename;
  final int size;
  final String sizeText;
  final String sha256;
  final String savedHint;
  final String mime;

  const DropItem({
    required this.id,
    required this.kind,
    required this.fromRole,
    required this.fromName,
    required this.toRole,
    required this.toName,
    required this.direction,
    required this.createdAt,
    this.text = '',
    this.filename = '',
    this.size = 0,
    this.sizeText = '',
    this.sha256 = '',
    this.savedHint = '',
    this.mime = 'application/octet-stream',
  });

  factory DropItem.fromJson(Map<String, dynamic> j) => DropItem(
        id: (j['id'] ?? '').toString(),
        kind: (j['kind'] ?? 'text').toString(),
        fromRole: (j['fromRole'] ?? '').toString(),
        fromName: (j['fromName'] ?? '').toString(),
        toRole: (j['toRole'] ?? '').toString(),
        toName: (j['toName'] ?? '').toString(),
        direction: (j['direction'] ?? 'in').toString(),
        createdAt: (j['createdAt'] is num) ? (j['createdAt'] as num).toDouble() : 0,
        text: (j['text'] ?? '').toString(),
        filename: (j['filename'] ?? '').toString(),
        size: (j['size'] is num) ? (j['size'] as num).toInt() : 0,
        sizeText: (j['sizeText'] ?? '').toString(),
        sha256: (j['sha256'] ?? '').toString(),
        savedHint: (j['savedHint'] ?? '').toString(),
        mime: (j['mime'] ?? 'application/octet-stream').toString(),
      );
}

class DeviceStatus {
  String firmware = '未知';
  bool typingActive = false;
  String typingState = 'idle';
  int typingProgress = 0;
  int typingTotal = 0;

  bool wifiConnected = false;
  bool wifiConnecting = false;
  bool setupPortalActive = false;
  String wifiSsid = '';
  String ip = '';

  bool bleEnabled = true;
  bool bleConnected = false;
  int bleMtu = 23;

  bool keepAliveEnabled = false;
  int keepAliveInterval = 180;
  String keepAliveAction = 'click_f5';

  bool rgbEnabled = true;
  int rgbPin = 48;
  int rgbBrightness = 24;

  int freePsramKB = 0;
  int psramSizeKB = 0;
  int littleFsUsedKB = 0;
  int littleFsTotalKB = 0;

  bool bridgeActive = false;
  String bridgeMode = 'none';
  int bridgeBaud = 921600;
  bool bridgeAutoStart = false;
  bool usbCdcConnected = false;
  int bridgeUartToUsbBytes = 0;
  int bridgeUsbToUartBytes = 0;

  bool mscUsbEnabled = false;
  bool mscAllocated = false;
  bool mscMounted = false;
  bool mscWritable = false;
  int mscUsedKB = 0;
  int mscTotalKB = 4059;
  String encPass = '';

  void updateFromJson(Map<String, dynamic> j) {
    if (j['firmware'] != null) firmware = j['firmware'].toString();
    if (j['typingActive'] != null) typingActive = j['typingActive'] == true;
    if (j['typingState'] != null) typingState = j['typingState'].toString();
    if (j['typingProgress'] is num) typingProgress = (j['typingProgress'] as num).toInt();
    if (j['typingTotal'] is num) typingTotal = (j['typingTotal'] as num).toInt();

    if (j['wifiConnected'] != null) wifiConnected = j['wifiConnected'] == true;
    if (j['wifiConnecting'] != null) wifiConnecting = j['wifiConnecting'] == true;
    if (j['setupPortalActive'] != null) setupPortalActive = j['setupPortalActive'] == true;
    if (j['wifiSsid'] != null) wifiSsid = j['wifiSsid'].toString();
    if (j['ssid'] != null && j['type'] == 'wifi_status') wifiSsid = j['ssid'].toString();
    if (j['ip'] != null) ip = j['ip'].toString();

    if (j['bleEnabled'] != null) bleEnabled = j['bleEnabled'] == true;
    if (j['bleConnected'] != null) bleConnected = j['bleConnected'] == true;
    if (j['bleMtu'] is num) bleMtu = (j['bleMtu'] as num).toInt();

    if (j['keepAliveEnabled'] != null) keepAliveEnabled = j['keepAliveEnabled'] == true;
    if (j['keepAliveInterval'] is num) keepAliveInterval = (j['keepAliveInterval'] as num).toInt();
    if (j['keepAliveAction'] != null) keepAliveAction = j['keepAliveAction'].toString();

    if (j['rgbEnabled'] != null) rgbEnabled = j['rgbEnabled'] == true;
    if (j['rgbPin'] is num) rgbPin = (j['rgbPin'] as num).toInt();
    if (j['rgbBrightness'] is num) rgbBrightness = (j['rgbBrightness'] as num).toInt();

    if (j['freePsramKB'] is num) freePsramKB = (j['freePsramKB'] as num).toInt();
    if (j['psramSizeKB'] is num) psramSizeKB = (j['psramSizeKB'] as num).toInt();
    if (j['littleFsUsedKB'] is num) littleFsUsedKB = (j['littleFsUsedKB'] as num).toInt();
    if (j['littleFsTotalKB'] is num) littleFsTotalKB = (j['littleFsTotalKB'] as num).toInt();

    if (j['bridgeActive'] != null) bridgeActive = j['bridgeActive'] == true;
    if (j['bridgeMode'] != null) bridgeMode = j['bridgeMode'].toString();
    if (j['bridgeBaud'] is num) bridgeBaud = (j['bridgeBaud'] as num).toInt();
    if (j['bridgeAutoStart'] != null) bridgeAutoStart = j['bridgeAutoStart'] == true;
    if (j['usbCdcConnected'] != null) usbCdcConnected = j['usbCdcConnected'] == true;
    if (j['bridgeUartToUsbBytes'] is num) {
      bridgeUartToUsbBytes = (j['bridgeUartToUsbBytes'] as num).toInt();
    }
    if (j['bridgeUsbToUartBytes'] is num) {
      bridgeUsbToUartBytes = (j['bridgeUsbToUartBytes'] as num).toInt();
    }

    if (j['mscUsbEnabled'] != null) mscUsbEnabled = j['mscUsbEnabled'] == true;
    if (j['mscAllocated'] != null) mscAllocated = j['mscAllocated'] == true;
    if (j['mscMounted'] != null) mscMounted = j['mscMounted'] == true;
    if (j['mscWritable'] != null) mscWritable = j['mscWritable'] == true;
    if (j['mscUsedKB'] is num) mscUsedKB = (j['mscUsedKB'] as num).toInt();
    if (j['mscTotalKB'] is num) mscTotalKB = (j['mscTotalKB'] as num).toInt();
    if (j['encPass'] != null) encPass = j['encPass'].toString();
  }
}

class SgCodec {
  static const int maxB64PickBytes = 2 * 1024 * 1024;
  static const int maxB64FinalBytes = 512 * 1024;
  static const int maxSendPayloadChars = 950000;

  static final RegExp _cjkRegex = RegExp(r'[\u3400-\u9FFF\uF900-\uFAFF]');

  static String skipChineseChars(String text) {
    return text.replaceAll(_cjkRegex, '');
  }

  static String convertChineseToUnicode(String text) {
    final buf = StringBuffer();
    for (int i = 0; i < text.length; i++) {
      final code = text.codeUnitAt(i);
      if (code > 127) {
        buf.write('\\u${code.toRadixString(16).padLeft(4, '0')}');
      } else {
        buf.writeCharCode(code);
      }
    }
    return buf.toString();
  }

  static String normalizeBase64(String text, {int lineLength = 76}) {
    final pure = text.replaceAll(RegExp(r'[^A-Za-z0-9+/=]'), '');
    if (pure.isEmpty) return '';
    final buf = StringBuffer();
    for (int i = 0; i < pure.length; i += lineLength) {
      final end = math.min(i + lineLength, pure.length);
      buf.write(pure.substring(i, end));
      if (end < pure.length) buf.write('\n');
    }
    return buf.toString();
  }

  static String sanitizeTargetFilename(String name) {
    final parts = name.split(RegExp(r'[/\\]'));
    final base = parts.last.replaceAll(RegExp(r'''['"`$\r\n;&|<>]'''), '_').trim();
    return base.isEmpty ? 'sg_file.bin' : base;
  }

  static String sha256Hex(List<int> bytes) {
    return sha256.convert(bytes).toString();
  }

  static ({Uint8List bytes, bool gzipped}) maybeGzip(Uint8List rawBytes, bool enable) {
    if (!enable) return (bytes: rawBytes, gzipped: false);
    try {
      final gz = Uint8List.fromList(gzip.encode(rawBytes));
      if (gz.length < rawBytes.length * 0.95) {
        return (bytes: gz, gzipped: true);
      }
    } catch (_) {}
    return (bytes: rawBytes, gzipped: false);
  }

  static String wrapBase64DecodeCommand({
    required String pureB64,
    required String target, // ps | bash | transfer_txt | raw
    required String filename,
    required bool gzipped,
    Uint8List? originalRawBytes,
  }) {
    if (target == 'raw') return pureB64;
    final fn = sanitizeTargetFilename(filename);
    if (target == 'transfer_txt') {
      final dec = (originalRawBytes != null && !gzipped)
          ? originalRawBytes
          : base64Decode(pureB64.replaceAll(RegExp(r'\s+'), ''));
      final hash = sha256Hex(dec);
      return 'FILE_NAME=$fn\nFILE_SIZE=${dec.length}\nSHA256=$hash\n\n--------------------------------\n\n$pureB64\n';
    }
    if (target == 'ps') {
      if (gzipped) {
        return "\$b=@'\n$pureB64\n'@\n\$ms=New-Object IO.MemoryStream(,[Convert]::FromBase64String(\$b));\$gz=New-Object IO.Compression.GzipStream(\$ms,[IO.Compression.CompressionMode]::Decompress);\$o=[IO.File]::Create('$fn');\$gz.CopyTo(\$o);\$o.Close();\$gz.Close();\$ms.Close()\n";
      }
      return "\$b=@'\n$pureB64\n'@\n[IO.File]::WriteAllBytes('$fn',[Convert]::FromBase64String(\$b))\n";
    }
    if (target == 'bash') {
      if (gzipped) {
        return "cat <<'SG_B64_EOF' | base64 -d | gzip -d > '$fn'\n$pureB64\nSG_B64_EOF\n";
      }
      return "cat <<'SG_B64_EOF' | base64 -d > '$fn'\n$pureB64\nSG_B64_EOF\n";
    }
    return pureB64;
  }

  static String formatBytes(int bytes) {
    if (bytes < 1024) return '$bytes B';
    if (bytes < 1024 * 1024) return '${(bytes / 1024).toStringAsFixed(1)} KB';
    return '${(bytes / 1024 / 1024).toStringAsFixed(2)} MB';
  }

  static String formatDuration(int sec) {
    if (sec < 60) return '$sec 秒';
    final m = sec ~/ 60;
    final s = sec % 60;
    return '$m 分 $s 秒';
  }

  static int estimateTypingSeconds(int len, TypingConfig cfg) {
    final hold = math.max(0, cfg.keyHold);
    final c = math.max(1.5, cfg.charDelay + hold + 1.5);
    final cs = math.max(1, cfg.chunkSize);
    final lines = (len / 76).ceil();
    final chunks = (len / cs).ceil();
    final totalMs = cfg.startDelay +
        len * c +
        lines * (cfg.lineDelay + cfg.lineStartDelay) +
        chunks * cfg.chunkDelay;
    return (totalMs / 1000).ceil();
  }
}
