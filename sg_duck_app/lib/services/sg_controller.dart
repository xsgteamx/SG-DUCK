import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:shared_preferences/shared_preferences.dart';
import '../models/sg_box_codec.dart';
import '../models/sg_models.dart';
import 'ble_transport.dart';
import 'secure_token_store.dart';
import 'sg_drop_ble_client.dart';
import 'wifi_transport.dart';

class SgController extends ChangeNotifier {
  ControlMode mode = ControlMode.ble;
  ThemeMode themeMode = ThemeMode.dark;

  String authToken = '';
  String wifiIp = '';
  bool wifiReachable = false;
  bool _wifiIpManualOverride = false;
  String _lastSyncedWifiIp = '';

  static const Set<String> _mutatingTypes = <String>{
    'wifi_save',
    'wifi_connect',
    'wifi_delete',
    'wifi_clear',
    'wifi_ap_stop',
    'type',
    'settings',
    'reboot',
    'macros_save',
    'macro_run',
    'fs_delete',
    'bridge_start',
    'bridge_stop',
    'msc_mount',
    'msc_eject',
    'msc_wipe',
    'msc_delete',
    'msc_put',
  };

  // 工作台状态
  String draftText = '';
  String sendContentMode = 'text'; // text | sgbox | base64
  String chineseMode = 'unicode'; // unicode | keep | skip
  String sgboxProtectMode = 'plain'; // plain | aes
  String encPassword = '';
  String speedPresetKey = 'extreme';
  String b64DecodeTarget = 'ps'; // ps | bash | transfer_txt | raw
  String b64TargetFile = 'sg_file.bin';
  bool b64AutoGzip = true;
  bool b64IsGzipped = false;
  String? b64SourceName;
  Uint8List? b64SourceBytes;
  String b64InfoText = '支持输入文本或选择任意文件（压缩后 ≤ 512 KB，原始 ≤ 2 MB）';

  // 触控板
  double padSensitivity = 1.8;
  bool hapticEnabled = true;

  // 发送与进度状态
  bool isDeviceBusy = false;
  String? alertLevel; // ok | warn | err
  String alertTitle = '';
  String alertText = '';
  double? alertProgress;
  Timer? _countdownTimer;
  Timer? _statusPollTimer;
  Timer? _wifiPollTimer;
  DateTime? _typingStartedAt;

  // 鼠标 35ms 自动合包缓冲
  double _padDx = 0;
  double _padDy = 0;
  double _padWheel = 0;
  Timer? _padFlushTimer;

  // 设备数据
  final DeviceStatus status = DeviceStatus();
  int statusRevision = 0;
  final TypingConfig typingConfig = TypingConfig();
  List<MacroItem> macros = [];
  List<WifiNetworkInfo> wifiNetworks = [];
  List<FsFileItem> fsFiles = [];
  int fsUsedKB = 0;
  int fsTotalKB = 0;
  List<FsFileItem> mscFiles = [];
  final List<String> logs = [];

  // SG-Drop 双向互传状态（BLE 5.0 + Wi-Fi WebSocket 双通道）
  static const int maxMscFileBytes = 3900 * 1024;
  bool dropConnecting = false;
  bool dropBusy = false;
  bool _dropPolling = false;
  double dropProgress = 0;
  String dropProgressText = '';
  int dropRev = 0;
  String dropLocalName = 'SG-DUCK 手机';
  String dropPeerName = '目标机';
  bool dropPeerOnline = false;
  List<DropItem> dropItems = [];
  Timer? _dropPollTimer;
  String activeDropChannel = ''; // ble | ws | ''
  late final SgDropBleClient bleDropClient;
  late final SgDropBleClient wifiDropClient;

  SgDropBleClient get dropClient =>
      activeDropChannel == 'ws' ? wifiDropClient : bleDropClient;

  // BLE 扫描状态
  bool isScanningBle = false;
  List<BleScanEntry> bleScanList = [];

  // 启动时自动恢复上次连接
  bool isRestoring = false;
  String lastBleId = '';
  String lastBleName = '';

  late final BleTransport bleTx;
  late final WifiTransport wifiTx;
  final SecureTokenStore _secureStore;
  SharedPreferences? _prefs;
  Future<void> _pendingTokenWrite = Future<void>.value();

  SgController({SecureTokenStore? tokenStore})
      : _secureStore = tokenStore ?? const PlatformSecureTokenStore() {
    bleTx = BleTransport(
      onMessage: _onDeviceMessage,
      onStateChange: _onBleStateChanged,
      onLog: addLog,
      getToken: () => authToken.trim(),
    );
    wifiTx = WifiTransport(
      onMessage: _onDeviceMessage,
      onLog: addLog,
      getEndpoint: () => wifiIp.trim(),
      getToken: () => authToken.trim(),
    );
    bleDropClient = SgDropBleClient(
      bleTx: bleTx,
      onLog: addLog,
      bridgeMode: 'ble',
    );
    wifiDropClient = SgDropBleClient(
      bleTx: wifiTx,
      onLog: addLog,
      bridgeMode: 'ws',
      maxFramePayload: 768,
      windowSize: 6,
      retxMs: 260,
      uploadChunkSize: 64 * 1024,
    );
  }

  bool get isDropConnected =>
      (activeDropChannel == 'ws' && wifiDropClient.isActive) ||
      (activeDropChannel == 'ble' && bleDropClient.isActive);

  String get dropChannelLabel => activeDropChannel == 'ws'
      ? 'Wi-Fi WS'
      : (activeDropChannel == 'ble' ? 'BLE 5.0' : '');

  bool get isBleConnected => bleTx.connected;
  bool get isCurrentConnected =>
      mode == ControlMode.ble ? bleTx.connected : (wifiTx.hasEndpoint && wifiReachable);

  bool get canSendNow =>
      mode == ControlMode.ble ? bleTx.connected : wifiTx.hasEndpoint;

  Future<void> flushSecureStorage() => _pendingTokenWrite;

  void _queueSecurePersist(String key, String value) {
    final trimmed = value.trim();
    _pendingTokenWrite = _pendingTokenWrite.then((_) async {
      if (trimmed.isEmpty) {
        await _secureStore.delete(key);
      } else {
        await _secureStore.write(key, trimmed);
      }
      final p = _prefs;
      if (p != null && p.containsKey(key)) {
        await p.remove(key);
      }
    }).catchError((_) {});
  }

  void _queueAuthTokenPersist(String value) => _queueSecurePersist('authToken', value);

  Future<String> _loadOrMigrateSecret(String key, String label) async {
    final secureVal = (await _secureStore.read(key) ?? '').trim();
    final legacyVal = (_prefs?.getString(key) ?? '').trim();
    if (secureVal.isNotEmpty) {
      if (legacyVal.isNotEmpty) {
        await _prefs?.remove(key);
      }
      return secureVal;
    }
    if (legacyVal.isNotEmpty) {
      final migrated = await _secureStore.write(key, legacyVal);
      if (migrated) {
        await _prefs?.remove(key);
        addLog('已将历史$label迁移至系统加密安全存储并清除明文缓存');
      }
      return legacyVal;
    }
    if (_prefs?.containsKey(key) == true) {
      await _prefs?.remove(key);
    }
    return '';
  }

  Future<void> init() async {
    _prefs = await SharedPreferences.getInstance();
    authToken = await _loadOrMigrateSecret('authToken', '连接口令');
    encPassword = await _loadOrMigrateSecret('encPassword', 'SGBOX 加密密码');
    if (_prefs?.containsKey('draftText') == true) {
      await _prefs?.remove('draftText');
    }
    wifiIp = _prefs?.getString('wifiIp') ?? '';
    final savedMode = _prefs?.getString('mode') ?? 'ble';
    mode = savedMode == 'wifi' ? ControlMode.wifi : ControlMode.ble;
    final savedTheme = _prefs?.getString('theme') ?? 'dark';
    themeMode = savedTheme == 'light' ? ThemeMode.light : ThemeMode.dark;
    draftText = '';
    sendContentMode = _prefs?.getString('sendContentMode') ?? 'text';
    if (!['text', 'sgbox', 'base64'].contains(sendContentMode)) {
      sendContentMode = 'text';
    }
    chineseMode = _prefs?.getString('chineseMode') ?? 'unicode';
    sgboxProtectMode = _prefs?.getString('sgboxProtectMode') ?? 'plain';
    speedPresetKey = _prefs?.getString('speedPresetKey') ?? 'extreme';
    b64DecodeTarget = _prefs?.getString('b64DecodeTarget') ?? 'ps';
    b64TargetFile = _prefs?.getString('b64TargetFile') ?? 'sg_file.bin';
    b64AutoGzip = _prefs?.getBool('b64AutoGzip') ?? true;
    padSensitivity = _prefs?.getDouble('padSensitivity') ?? 1.8;
    hapticEnabled = _prefs?.getBool('hapticEnabled') ?? true;
    lastBleId = _prefs?.getString('lastBleId') ?? '';
    lastBleName = _prefs?.getString('lastBleName') ?? '';

    typingConfig.applyPreset(SpeedPreset.byKey(speedPresetKey));
    addLog('SG-DUCK 移动端控制台已就绪 (v1.2.0 / FW V12.5)');
    notifyListeners();
    unawaited(_restoreLastConnection());
  }

  /// 按上次的通道尝试连接一次；失败就停在待连接状态，不重试。
  Future<void> _restoreLastConnection() async {
    final useBle = mode == ControlMode.ble;
    if (useBle ? lastBleId.isEmpty : !wifiTx.hasEndpoint) return;
    isRestoring = true;
    notifyListeners();
    try {
      if (useBle) {
        addLog('尝试恢复上次 BLE 连接: ${lastBleName.isEmpty ? lastBleId : lastBleName}');
        await bleTx.reconnect(lastBleId, displayName: lastBleName.isEmpty ? null : lastBleName);
      } else {
        addLog('尝试恢复上次 Wi-Fi 连接: $wifiIp');
        await testWifiConnection();
      }
    } catch (e) {
      addLog('自动恢复连接失败，请手动连接: $e');
    } finally {
      isRestoring = false;
      notifyListeners();
    }
  }

  Future<void> _savePrefs() async {
    final p = _prefs;
    if (p == null) return;
    if (p.containsKey('authToken')) await p.remove('authToken');
    if (p.containsKey('encPassword')) await p.remove('encPassword');
    if (p.containsKey('draftText')) await p.remove('draftText');
    await p.setString('wifiIp', wifiIp);
    await p.setString('mode', mode == ControlMode.wifi ? 'wifi' : 'ble');
    await p.setString('theme', themeMode == ThemeMode.light ? 'light' : 'dark');
    await p.setString('sendContentMode', sendContentMode);
    await p.setString('chineseMode', chineseMode);
    await p.setString('sgboxProtectMode', sgboxProtectMode);
    await p.setString('speedPresetKey', speedPresetKey);
    await p.setString('b64DecodeTarget', b64DecodeTarget);
    await p.setString('b64TargetFile', b64TargetFile);
    await p.setBool('b64AutoGzip', b64AutoGzip);
    await p.setDouble('padSensitivity', padSensitivity);
    await p.setBool('hapticEnabled', hapticEnabled);
    await p.setString('lastBleId', lastBleId);
    await p.setString('lastBleName', lastBleName);
  }

  void addLog(String msg) {
    final now = DateTime.now();
    final ts =
        '${now.hour.toString().padLeft(2, '0')}:${now.minute.toString().padLeft(2, '0')}:${now.second.toString().padLeft(2, '0')}';
    logs.add('[$ts] $msg');
    if (logs.length > 200) {
      logs.removeRange(0, logs.length - 150);
    }
    notifyListeners();
  }

  void clearLogs() {
    logs.clear();
    notifyListeners();
  }

  void toggleTheme() {
    themeMode = themeMode == ThemeMode.dark ? ThemeMode.light : ThemeMode.dark;
    _savePrefs();
    notifyListeners();
  }

  void setMode(ControlMode next) {
    mode = next;
    _savePrefs();
    addLog('切换主控通道: ${next == ControlMode.ble ? "BLE 5.0" : "Wi-Fi 局域网"}');
    notifyListeners();
  }

  void setAuthToken(String v) {
    authToken = v.trim();
    _queueAuthTokenPersist(authToken);
    notifyListeners();
  }

  void setWifiIp(String v) {
    wifiIp = v.trim();
    _wifiIpManualOverride = wifiIp.isNotEmpty;
    wifiReachable = false;
    _savePrefs();
    notifyListeners();
  }

  static bool _isValidIpv4(String ip) {
    final m = RegExp(r'^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$').firstMatch(ip.trim());
    if (m == null) return false;
    final parts = [
      int.parse(m.group(1)!),
      int.parse(m.group(2)!),
      int.parse(m.group(3)!),
      int.parse(m.group(4)!),
    ];
    if (parts.any((p) => p < 0 || p > 255)) return false;
    if (parts.every((p) => p == 0)) return false;
    return true;
  }

  void _syncDeviceIp(String rawIp, {bool force = false}) {
    final cleanIp = rawIp.trim();
    if (!_isValidIpv4(cleanIp)) return;
    final canOverwrite =
        wifiIp.isEmpty || wifiIp == _lastSyncedWifiIp || force;
    if (_wifiIpManualOverride && !canOverwrite) {
      if (cleanIp != wifiIp) {
        addLog('检测到开发板新 IP $cleanIp，保留当前手动指定的目标地址 $wifiIp');
      }
      return;
    }
    if (cleanIp != wifiIp) {
      wifiIp = cleanIp;
      _lastSyncedWifiIp = cleanIp;
      _wifiIpManualOverride = false;
      _savePrefs();
      addLog('已自动同步开发板 Wi-Fi IP: $wifiIp');
    } else {
      _lastSyncedWifiIp = cleanIp;
    }
  }

  Map<String, dynamic> _assertDeviceOk(Map<String, dynamic> res, String fallbackMsg) {
    if (res['ok'] == false) {
      final msg = res['msg']?.toString().trim();
      throw StateError((msg != null && msg.isNotEmpty) ? msg : fallbackMsg);
    }
    return res;
  }

  void setPadSensitivity(double v) {
    padSensitivity = v;
    _savePrefs();
    notifyListeners();
  }

  void setHapticEnabled(bool v) {
    hapticEnabled = v;
    _savePrefs();
    notifyListeners();
  }

  void _hapticLight() {
    if (hapticEnabled) HapticFeedback.lightImpact();
  }

  void _hapticMedium() {
    if (hapticEnabled) HapticFeedback.mediumImpact();
  }

  void _onBleStateChanged(bool connected) {
    if (connected) {
      mode = ControlMode.ble;
      lastBleId = bleTx.deviceId;
      lastBleName = bleTx.deviceName;
      _savePrefs();
      queryStatus().catchError((_) => <String, dynamic>{});
      loadMacros().catchError((_) {});
    } else {
      if (activeDropChannel == 'ble') {
        _stopDropPoll();
        dropPeerOnline = false;
        activeDropChannel = '';
        unawaited(bleDropClient.disconnect(sendStop: false));
      }
      if (mode == ControlMode.ble) {
        isDeviceBusy = false;
        _stopTimers();
      }
    }
    notifyListeners();
  }

  // ===================== BLE & Wi-Fi Connection =====================
  Future<void> scanBle() async {
    if (isScanningBle) return;
    isScanningBle = true;
    bleScanList = [];
    notifyListeners();
    try {
      final list = await bleTx.scan(
        onUpdate: (partial) {
          bleScanList = partial;
          notifyListeners();
        },
      );
      bleScanList = list;
      addLog('BLE 扫描完成，发现 ${list.length} 个设备');
    } catch (e) {
      addLog('BLE 扫描失败: $e');
      rethrow;
    } finally {
      isScanningBle = false;
      notifyListeners();
    }
  }

  Future<void> connectBle(BleScanEntry entry) async {
    await bleTx.connect(entry.device, displayName: entry.name);
    notifyListeners();
  }

  Future<void> disconnectBle() async {
    // 手动断开 = 不希望下次自动连回去
    lastBleId = '';
    lastBleName = '';
    _savePrefs();
    await bleTx.disconnect();
    notifyListeners();
  }

  Future<bool> testWifiConnection() async {
    if (!wifiTx.hasEndpoint) {
      throw StateError('请先填写开发板 IP');
    }
    mode = ControlMode.wifi;
    _savePrefs();
    notifyListeners();
    try {
      final res = await wifiTx.send({'type': 'status'});
      if (res['ok'] == false) {
        wifiReachable = false;
        final reason = res['msg']?.toString() ?? '设备拒绝或口令错误';
        addLog('Wi-Fi HTTP 鉴权/连接失败: $reason');
        notifyListeners();
        throw StateError(reason);
      }
      wifiReachable = true;
      addLog('Wi-Fi HTTP 连接成功: ${wifiTx.getBaseUrl()}');
      loadMacros().catchError((_) {});
      refreshFsList().catchError((_) {});
      notifyListeners();
      return true;
    } catch (e) {
      wifiReachable = false;
      addLog('Wi-Fi HTTP 连接失败: $e');
      notifyListeners();
      rethrow;
    }
  }

  Future<Map<String, dynamic>> sendMessage(Map<String, dynamic> obj) async {
    if (mode == ControlMode.ble) {
      return bleTx.send(obj);
    }
    final res = await wifiTx.send(obj);
    wifiReachable = res['ok'] != false;
    return res;
  }

  Future<Map<String, dynamic>> sendViaAnyTransport(Map<String, dynamic> obj) async {
    final type = obj['type']?.toString() ?? '';
    final isMutating = _mutatingTypes.contains(type);
    if (mode == ControlMode.ble) {
      if (bleTx.connected) return bleTx.send(obj);
      if (wifiTx.hasEndpoint) return wifiTx.send(obj);
    } else {
      if (wifiTx.hasEndpoint) {
        try {
          return await wifiTx.send(obj);
        } catch (e) {
          if (isMutating) {
            throw StateError('变更指令经 Wi-Fi 发送失败或超时（为防重复执行已禁止自动回退 BLE）: $e');
          }
          if (bleTx.connected) return bleTx.send(obj);
          rethrow;
        }
      }
      if (bleTx.connected) return bleTx.send(obj);
    }
    throw StateError('请先连接 BLE 5.0 或填写开发板 Wi-Fi IP');
  }

  // ===================== Text / Base64 Workbench =====================
  void updateDraftText(String text, {bool clearFile = true}) {
    draftText = text;
    if (clearFile) {
      b64SourceBytes = null;
      b64SourceName = null;
      b64IsGzipped = false;
    }
    notifyListeners();
  }

  void setSendContentMode(String v) {
    sendContentMode = v;
    _savePrefs();
    notifyListeners();
  }

  void setChineseMode(String v) {
    chineseMode = v;
    _savePrefs();
    notifyListeners();
  }

  void setSgboxProtectMode(String v) {
    sgboxProtectMode = v == 'aes' ? 'aes' : 'plain';
    _savePrefs();
    if (b64SourceBytes != null) _rebuildBase64FromFile();
    notifyListeners();
  }

  void setEncPassword(String v) {
    encPassword = v;
    _queueSecurePersist('encPassword', encPassword);
    notifyListeners();
  }

  Future<void> saveEncPassToDevice() async {
    final res = await sendMessage({'type': 'settings', 'encPass': encPassword.trim()});
    if (res['ok'] == false) {
      throw StateError(res['msg']?.toString() ?? '保存失败');
    }
    status.encPass = encPassword.trim();
    addLog(encPassword.trim().isEmpty ? '已清空板载加密密码' : '已将加密密码同步保存到 SG-DUCK NVS');
    notifyListeners();
  }

  Future<String> pullEncPassFromDevice() async {
    final res = await sendMessage({'type': 'settings', 'pullEncPass': true});
    if (res['ok'] == false) {
      throw StateError(res['msg']?.toString() ?? '拉取失败');
    }
    final ep = (res['encPass'] ?? '').toString();
    if (ep.isNotEmpty) {
      encPassword = ep;
      _queueSecurePersist('encPassword', encPassword);
      addLog('已从 SG-DUCK NVS 拉取加密密码并存入安全存储');
      notifyListeners();
    }
    return ep;
  }

  void setSpeedPreset(String key) {
    speedPresetKey = key;
    typingConfig.applyPreset(SpeedPreset.byKey(key));
    _savePrefs();
    if (b64SourceBytes != null) {
      _rebuildBase64FromFile();
    }
    notifyListeners();
  }

  void setB64Target(String target) {
    b64DecodeTarget = target;
    _savePrefs();
    if (b64SourceBytes != null) _rebuildBase64FromFile();
    notifyListeners();
  }

  void setB64TargetFile(String name) {
    b64TargetFile = name;
    _savePrefs();
    notifyListeners();
  }

  void setB64AutoGzip(bool v) {
    b64AutoGzip = v;
    _savePrefs();
    if (b64SourceBytes != null) _rebuildBase64FromFile();
    notifyListeners();
  }

  void loadLocalFileForBase64(String name, Uint8List bytes) {
    if (bytes.isEmpty) {
      b64InfoText = '所选文件为空';
      notifyListeners();
      return;
    }
    if (bytes.length > SgCodec.maxB64PickBytes) {
      b64InfoText = '文件超过 2 MB 上限 (${SgCodec.formatBytes(bytes.length)})';
      setAlert('err', '文件过大', b64InfoText);
      return;
    }
    if (sendContentMode == 'text') {
      sendContentMode = 'sgbox';
    }
    b64SourceName = SgCodec.sanitizeTargetFilename(name);
    b64SourceBytes = bytes;
    b64TargetFile = b64SourceName!;
    _rebuildBase64FromFile();
    addLog('载入本地文件: $b64SourceName (${SgCodec.formatBytes(bytes.length)})');
  }

  void _rebuildBase64FromFile() {
    final raw = b64SourceBytes;
    if (raw == null) return;
    final wantGz = b64AutoGzip &&
        (sendContentMode == 'sgbox' || (b64DecodeTarget != 'transfer_txt' && b64DecodeTarget != 'raw'));
    final res = sendContentMode == 'sgbox'
        ? (bytes: raw, gzipped: false)
        : SgCodec.maybeGzip(raw, wantGz);
    if (res.bytes.length > SgCodec.maxB64FinalBytes) {
      b64InfoText =
          '${res.gzipped ? "gzip 压缩后仍" : "文件"}超过 512 KB 上限 (${SgCodec.formatBytes(res.bytes.length)})';
      setAlert('err', '文件超限', b64InfoText);
      notifyListeners();
      return;
    }
    b64IsGzipped = res.gzipped;
    final b64 = SgCodec.normalizeBase64(base64Encode(res.bytes));
    if (sendContentMode == 'sgbox') {
      draftText = '[已载入待发送文件: $b64SourceName (${SgCodec.formatBytes(raw.length)})，直接点击发送或预览]';
    } else {
      draftText = b64;
    }
    final est = SgCodec.estimateTypingSeconds(b64.length, typingConfig);
    final note = sendContentMode == 'sgbox'
        ? (sgboxProtectMode == 'aes' ? 'SGBOX + AES-256-GCM 加密' : 'SGBOX 明文封包')
        : (b64DecodeTarget == 'transfer_txt'
            ? 'TXT 原始字节 + SHA-256'
            : (b64DecodeTarget == 'raw'
                ? '纯 Base64（已自动关闭 gzip）'
                : (res.gzipped
                    ? 'gzip → ${SgCodec.formatBytes(res.bytes.length)} (省 ${((1 - res.bytes.length / raw.length) * 100).round()}%)'
                    : '未压缩')));
    b64InfoText =
        '已载入 $b64SourceName (${SgCodec.formatBytes(raw.length)} · $note) · 预计 ${SgCodec.formatDuration(est)}';
    notifyListeners();
  }

  String getProcessedPayload() {
    if (draftText.contains(SgBoxCodec.beginMarker) && draftText.contains(SgBoxCodec.endMarker)) {
      return draftText.endsWith('\n') ? draftText : '$draftText\n';
    }
    if (sendContentMode == 'sgbox') {
      final isFile = b64SourceBytes != null;
      if (!isFile && draftText.isEmpty) return '';
      final bytes = isFile
          ? b64SourceBytes!
          : Uint8List.fromList(utf8.encode(draftText));
      final fn = isFile
          ? b64TargetFile
          : ((b64TargetFile.trim().isNotEmpty && b64TargetFile.trim() != 'sg_file.bin')
              ? b64TargetFile.trim()
              : 'message.txt');
      final packed = SgBoxCodec.pack(
        bytes: bytes,
        name: fn,
        kind: isFile ? 'file' : 'text',
        autoGzip: b64AutoGzip,
        encrypt: sgboxProtectMode == 'aes',
        password: encPassword.trim(),
      );
      return packed.text;
    }
    if (sendContentMode == 'base64') {
      final pure = SgCodec.normalizeBase64(draftText);
      if (pure.isEmpty) return '';
      return SgCodec.wrapBase64DecodeCommand(
        pureB64: pure,
        target: b64DecodeTarget,
        filename: b64TargetFile,
        gzipped: b64IsGzipped,
        originalRawBytes: b64SourceBytes,
      );
    }
    if (chineseMode == 'skip') return SgCodec.skipChineseChars(draftText);
    if (chineseMode == 'unicode') return SgCodec.convertChineseToUnicode(draftText);
    return draftText;
  }

  void setAlert(String? level, String title, String text, {double? progress}) {
    alertLevel = level;
    alertTitle = title;
    alertText = text;
    alertProgress = progress;
    notifyListeners();
  }

  void _stopTimers() {
    _countdownTimer?.cancel();
    _countdownTimer = null;
    _statusPollTimer?.cancel();
    _statusPollTimer = null;
  }

  void _startCountdown(int ms, String label) {
    _countdownTimer?.cancel();
    int remain = (ms / 1000).ceil();
    setAlert('warn', label, '倒计时 $remain 秒后开始模拟键盘输出（随时可点右上角急停）', progress: 0);
    _countdownTimer = Timer.periodic(const Duration(seconds: 1), (t) {
      remain--;
      if (remain > 0) {
        setAlert('warn', label, '倒计时 $remain 秒后开始模拟键盘输出（随时可点右上角急停）', progress: 0);
      } else {
        t.cancel();
        _countdownTimer = null;
        _typingStartedAt = DateTime.now();
        setAlert('ok', '正在输出...', '请保持目标窗口聚焦，可随时点击急停。', progress: 0.02);
      }
    });
  }

  void _startProgressPoll() {
    _statusPollTimer?.cancel();
    _statusPollTimer = Timer.periodic(const Duration(seconds: 1), (_) {
      if (!canSendNow) {
        _stopTimers();
        return;
      }
      sendMessage({'type': 'status'}).catchError((_) => <String, dynamic>{});
    });
  }

  Future<void> sendWorkbenchText() async {
    final String text;
    try {
      text = getProcessedPayload();
    } catch (e) {
      setAlert('err', '内容处理 / 加密失败', '$e');
      return;
    }
    if (text.isEmpty) {
      setAlert('err', '内容为空', '处理后没有可发送的字符');
      return;
    }
    if (text.length > SgCodec.maxSendPayloadChars) {
      setAlert('err', '内容超限', '长度 ${text.length} 超过单包上限 ${SgCodec.maxSendPayloadChars}');
      return;
    }
    _hapticMedium();
    setAlert('warn', '正在下发到开发板...', '总长度 ${text.length} 字符');
    try {
      final resp = await sendMessage({
        'type': 'type',
        'text': text,
        'config': typingConfig.toJson(),
      });
      if (resp['ok'] == false) {
        setAlert('err', '设备拒绝', resp['msg']?.toString() ?? 'error');
        return;
      }
      isDeviceBusy = true;
      _startCountdown(typingConfig.startDelay, '准备输出，请切到目标窗口');
      _startProgressPoll();
      addLog('已启动非阻塞输出: ${text.length} 字符');
      notifyListeners();
    } catch (e) {
      isDeviceBusy = false;
      _stopTimers();
      setAlert('err', '发送失败', '$e');
      addLog('发送失败: $e');
    }
  }

  Future<void> stopTyping() async {
    _hapticMedium();
    setAlert('warn', '正在紧急停止...', '已下发急停并释放所有按键');
    try {
      await sendViaAnyTransport({'type': 'type_stop'});
    } catch (e) {
      addLog('急停失败: $e');
    }
  }

  // ===================== Touchpad & Live Keyboard =====================
  void queueMouseMove(double dx, double dy, {double wheel = 0}) {
    _padDx += dx;
    _padDy += dy;
    _padWheel += wheel;
    _padFlushTimer ??= Timer(const Duration(milliseconds: 35), () {
      _padFlushTimer = null;
      final mx = _padDx.round();
      final my = _padDy.round();
      final mw = _padWheel.round();
      _padDx = 0;
      _padDy = 0;
      _padWheel = 0;
      if ((mx != 0 || my != 0 || mw != 0) && canSendNow && !isDeviceBusy) {
        sendMessage({
          'type': 'hid_mouse',
          'action': 'move',
          'dx': mx,
          'dy': my,
          'wheel': mw,
          'silent': true,
        }).catchError((_) => <String, dynamic>{});
      }
    });
  }

  Future<void> sendMouseAction(String action, {String button = 'left'}) async {
    if (!canSendNow) return;
    _hapticLight();
    try {
      await sendMessage({
        'type': 'hid_mouse',
        'action': action,
        'button': button,
        'silent': true,
      });
    } catch (e) {
      addLog('鼠标指令失败: $e');
    }
  }

  Future<void> sendKeyCombo(String combo) async {
    _hapticLight();
    try {
      _assertDeviceOk(await sendMessage({'type': 'hid_key', 'combo': combo}), '组合键被设备拒绝');
      addLog('已触发组合键: $combo');
    } catch (e) {
      addLog('组合键失败: $e');
      rethrow;
    }
  }

  Future<void> sendRawQuickText(String text) async {
    if (text.isEmpty) return;
    _hapticLight();
    // 固件 hid_text_raw 单次上限 64 字符，超长自动分段
    const maxChunk = 60;
    for (int i = 0; i < text.length; i += maxChunk) {
      final end = (i + maxChunk > text.length) ? text.length : i + maxChunk;
      _assertDeviceOk(
        await sendMessage({
          'type': 'hid_text_raw',
          'text': text.substring(i, end),
        }),
        '实时直发被设备拒绝',
      );
    }
    addLog('实时直发: ${text.length} 字符');
  }

  // ===================== Macros =====================
  Future<void> loadMacros() async {
    if (!canSendNow) return;
    final res = await sendMessage({'type': 'macros_get'});
    if (res['ok'] == false) return;
    if (res['macros'] is List) {
      macros = (res['macros'] as List)
          .whereType<Map<String, dynamic>>()
          .map(MacroItem.fromJson)
          .toList();
      notifyListeners();
    }
  }

  Future<void> saveMacrosToDevice() async {
    _assertDeviceOk(
      await sendMessage({
        'type': 'macros_save',
        'macros': macros.map((e) => e.toJson()).toList(),
      }),
      '保存宏库被设备拒绝',
    );
    addLog('宏库已同步到板载 LittleFS (${macros.length} 条)');
    notifyListeners();
  }

  Future<void> upsertMacro(MacroItem item) async {
    final idx = macros.indexWhere((e) => e.id == item.id);
    if (idx >= 0) {
      macros[idx] = item;
    } else {
      macros.add(item);
    }
    notifyListeners();
    await saveMacrosToDevice();
  }

  Future<void> deleteMacro(int index) async {
    if (index < 0 || index >= macros.length) return;
    macros.removeAt(index);
    notifyListeners();
    await saveMacrosToDevice();
  }

  Future<void> runMacro(MacroItem m) async {
    _hapticMedium();
    if (m.kind == 'key') {
      await sendKeyCombo(m.content);
      return;
    }
    if (m.kind == 'text') {
      _assertDeviceOk(
        await sendMessage({
          'type': 'type',
          'text': m.content,
          'config': typingConfig.toJson(),
        }),
        '执行文本宏被设备拒绝',
      );
      isDeviceBusy = true;
      _startCountdown(typingConfig.startDelay, '执行文本宏: ${m.name}');
      _startProgressPoll();
      notifyListeners();
      return;
    }
    _assertDeviceOk(
      await sendMessage({
        'type': 'macro_run',
        'script': m.content,
        'startDelay': 1200,
      }),
      '执行宏脚本被设备拒绝',
    );
    isDeviceBusy = true;
    _startCountdown(1200, '执行宏脚本: ${m.name}');
    _startProgressPoll();
    notifyListeners();
    addLog('已触发宏: ${m.name}');
  }

  // ===================== Device / Bridge / Wi-Fi / FS / OTA =====================
  Future<Map<String, dynamic>> queryStatus() async {
    return sendViaAnyTransport({'type': 'status'});
  }

  Future<void> saveKeepAliveSettings({
    required bool enabled,
    required int interval,
    required String action,
  }) async {
    _assertDeviceOk(
      await sendViaAnyTransport({
        'type': 'settings',
        'keepAliveEnabled': enabled,
        'keepAliveInterval': interval.clamp(10, 86400),
        'keepAliveAction': action,
      }),
      '保存保活设置被设备拒绝',
    );
    status.keepAliveEnabled = enabled;
    status.keepAliveInterval = interval;
    status.keepAliveAction = action;
    addLog('保活设置已保存');
    notifyListeners();
  }

  Future<void> saveHardwareSettings({
    required bool bleEnabled,
    required bool rgbEnabled,
    required int rgbPin,
    required int rgbBrightness,
  }) async {
    _assertDeviceOk(
      await sendViaAnyTransport({
        'type': 'settings',
        'bleEnabled': bleEnabled,
        'rgbEnabled': rgbEnabled,
        'rgbPin': rgbPin,
        'rgbBrightness': rgbBrightness.clamp(0, 255),
      }),
      '保存硬件设置被设备拒绝',
    );
    status.bleEnabled = bleEnabled;
    status.rgbEnabled = rgbEnabled;
    status.rgbPin = rgbPin;
    status.rgbBrightness = rgbBrightness;
    addLog('硬件设置（BLE / RGB）已保存');
    notifyListeners();
  }

  Future<void> startSerialBridge(int baud) async {
    _hapticMedium();
    final res = _assertDeviceOk(
      await sendViaAnyTransport({
        'type': 'bridge_start',
        'baud': baud,
        'save': true,
      }),
      '开启双串口透传被设备拒绝',
    );
    status.updateFromJson(res);
    addLog('已开启 V11 双串口透传 ($baud bps)');
    notifyListeners();
  }

  Future<void> stopSerialBridge() async {
    _hapticMedium();
    final res = _assertDeviceOk(
      await sendViaAnyTransport({'type': 'bridge_stop'}),
      '停止双串口透传被设备拒绝',
    );
    status.updateFromJson(res);
    addLog('已停止双串口透传，恢复 115200 控制台');
    notifyListeners();
  }

  Future<void> refreshBridgeStatus() async {
    final res = await sendViaAnyTransport({'type': 'bridge_status'});
    if (res['ok'] == false) return;
    status.updateFromJson(res);
    notifyListeners();
  }

  Future<void> saveBridgeDefaults(int baud, bool autoStart) async {
    _assertDeviceOk(
      await sendViaAnyTransport({
        'type': 'settings',
        'bridgeBaud': baud,
        'bridgeAutoStart': autoStart,
      }),
      '保存透传配置被设备拒绝',
    );
    status.bridgeBaud = baud;
    status.bridgeAutoStart = autoStart;
    addLog('透传默认配置已保存: $baud bps，开机自启=${autoStart ? "开" : "关"}');
    notifyListeners();
  }

  Future<void> scanDeviceWifi() async {
    final res = _assertDeviceOk(
      await sendViaAnyTransport({'type': 'wifi_scan'}),
      'Wi-Fi 扫描被设备拒绝',
    );
    if (res['networks'] is List) {
      wifiNetworks = (res['networks'] as List)
          .whereType<Map<String, dynamic>>()
          .map(WifiNetworkInfo.fromJson)
          .toList()
        ..sort((a, b) => b.rssi.compareTo(a.rssi));
      addLog('开发板扫描到 ${wifiNetworks.length} 个 2.4GHz Wi-Fi');
      notifyListeners();
    }
  }

  Future<void> saveDeviceWifi(String ssid, String password) async {
    _assertDeviceOk(
      await sendViaAnyTransport({
        'type': 'wifi_save',
        'ssid': ssid.trim(),
        'password': password,
      }),
      '保存 Wi-Fi 配网被设备拒绝',
    );
    addLog('已提交配网: $ssid，正在等待开发板回传 IP...');
    _startWifiPoll();
  }

  Future<void> clearDeviceWifi() async {
    _assertDeviceOk(
      await sendViaAnyTransport({'type': 'wifi_clear'}),
      '清空 Wi-Fi 配置被设备拒绝',
    );
    addLog('已清空开发板 Wi-Fi 配置（切回 SG_Duck 配网热点）');
    notifyListeners();
  }

  void _startWifiPoll() {
    _wifiPollTimer?.cancel();
    int tries = 0;
    _wifiPollTimer = Timer.periodic(const Duration(milliseconds: 1600), (t) {
      if (++tries > 12) {
        t.cancel();
        _wifiPollTimer = null;
        return;
      }
      sendViaAnyTransport({'type': 'wifi_status'}).catchError((_) => <String, dynamic>{});
    });
  }

  Future<void> refreshFsList() async {
    if (!canSendNow) return;
    final res = await sendViaAnyTransport({'type': 'fs_list'});
    if (res['files'] is List) {
      fsFiles = (res['files'] as List)
          .whereType<Map<String, dynamic>>()
          .map(FsFileItem.fromJson)
          .toList();
      fsUsedKB = (res['usedKB'] is num) ? (res['usedKB'] as num).toInt() : fsUsedKB;
      fsTotalKB = (res['totalKB'] is num) ? (res['totalKB'] as num).toInt() : fsTotalKB;
      notifyListeners();
    }
  }

  Future<void> deleteFsFile(String path) async {
    _assertDeviceOk(
      await sendViaAnyTransport({'type': 'fs_delete', 'path': path}),
      '删除板载文件被设备拒绝',
    );
    addLog('已删除板载文件: $path');
    await refreshFsList();
  }

  Future<Map<String, dynamic>> uploadOtaFirmware(
    String filename,
    Uint8List bytes,
    void Function(double) onProgress,
  ) async {
    final res = await wifiTx.uploadMultipart(
      endpointPath: '/api/ota',
      fieldName: 'firmware',
      filename: filename,
      bytes: bytes,
      onProgress: onProgress,
    );
    addLog('Web OTA ${res['ok'] == false ? "失败" : "结果"}: ${res['msg'] ?? res}');
    return res;
  }

  Future<Map<String, dynamic>> uploadFsFile(
    String filename,
    Uint8List bytes,
  ) async {
    final res = await wifiTx.uploadMultipart(
      endpointPath: '/api/fs/upload',
      fieldName: 'file',
      filename: filename,
      bytes: bytes,
    );
    addLog('LittleFS 上传${res['ok'] == false ? "失败" : "结果"}: ${res['path'] ?? res['msg']}');
    if (res['ok'] != false) {
      await refreshFsList();
    }
    return res;
  }

  Future<void> rebootDevice() async {
    _assertDeviceOk(
      await sendViaAnyTransport({'type': 'reboot'}),
      '重启指令被设备拒绝',
    );
    addLog('已发送重启指令');
  }

  // ===================== 4 MB PSRAM Virtual USB Drive (MSC) =====================
  void _applyMscJson(Map<String, dynamic> res) {
    if (res['usbEnabled'] != null) status.mscUsbEnabled = res['usbEnabled'] == true;
    if (res['allocated'] != null) status.mscAllocated = res['allocated'] == true;
    if (res['mounted'] != null) status.mscMounted = res['mounted'] == true;
    if (res['writable'] != null) status.mscWritable = res['writable'] == true;
    if (res['usedKB'] is num) status.mscUsedKB = (res['usedKB'] as num).toInt();
    if (res['totalKB'] is num) status.mscTotalKB = (res['totalKB'] as num).toInt();
    if (res['files'] is List) {
      mscFiles = (res['files'] as List)
          .whereType<Map<String, dynamic>>()
          .map(FsFileItem.fromJson)
          .toList();
    }
    notifyListeners();
  }

  Future<void> refreshMscStatus() async {
    if (!canSendNow) return;
    final res = await sendViaAnyTransport({'type': 'msc_status'});
    _applyMscJson(res);
  }

  Future<void> mountMsc({required bool writable}) async {
    _hapticMedium();
    final res = await sendViaAnyTransport({'type': 'msc_mount', 'writable': writable});
    if (res['ok'] == false) {
      throw StateError('挂载虚拟 U 盘失败: ${res['msg'] ?? res}');
    }
    _applyMscJson(res);
    addLog('4 MB 虚拟 U 盘已${writable ? "可写" : "只读"}挂载至目标机');
  }

  Future<void> ejectMsc() async {
    _hapticLight();
    final res = _assertDeviceOk(
      await sendViaAnyTransport({'type': 'msc_eject'}),
      '弹出虚拟 U 盘被设备拒绝',
    );
    _applyMscJson(res);
    addLog('4 MB 虚拟 U 盘已弹出');
  }

  Future<void> wipeMsc() async {
    _hapticMedium();
    final res = _assertDeviceOk(
      await sendViaAnyTransport({'type': 'msc_wipe'}),
      '清空虚拟 U 盘被设备拒绝',
    );
    _applyMscJson(res);
    addLog('4 MB 虚拟 U 盘已一键即焚清零');
  }

  Future<void> deleteMscFile(String name) async {
    final res = await sendViaAnyTransport({'type': 'msc_delete', 'name': name});
    if (res['ok'] == false) {
      throw StateError('删除失败: ${res['msg'] ?? res}');
    }
    _applyMscJson(res);
    addLog('已从虚拟 U 盘删除: $name');
  }

  Future<void> uploadMscFile(
    String filename,
    Uint8List bytes, {
    bool autoMountReadOnly = true,
    void Function(double progress)? onProgress,
  }) async {
    if (bytes.length > maxMscFileBytes) {
      throw StateError('文件超过 4 MB 虚拟 U 盘可用空间 (${SgCodec.formatBytes(bytes.length)} / 3.81 MB)');
    }
    if (wifiTx.hasEndpoint) {
      bool wifiUploaded = false;
      try {
        final res = await wifiTx.uploadMultipart(
          endpointPath: '/api/msc/upload',
          fieldName: 'file',
          filename: filename,
          bytes: bytes,
          query: autoMountReadOnly ? const {'mount': '1', 'writable': '0'} : null,
          onProgress: onProgress,
        );
        if (res['ok'] == false) {
          throw StateError('${res['msg'] ?? 'upload_failed'}');
        }
        wifiUploaded = true;
        _applyMscJson(res);
        addLog('已通过 Wi-Fi 写入 4 MB 虚拟 U 盘: $filename (${SgCodec.formatBytes(bytes.length)})');
      } catch (e) {
        if (!bleTx.connected) rethrow;
        addLog('Wi-Fi 写入失败，尝试改用 BLE 写入虚拟 U 盘: $e');
      }
      if (wifiUploaded) {
        if (autoMountReadOnly && !status.mscMounted) {
          await mountMsc(writable: false);
        }
        return;
      }
    }

    if (!bleTx.connected) {
      throw StateError('请先连接 BLE 5.0 或开发板 Wi-Fi');
    }
    if (bytes.length > 300 * 1024) {
      throw StateError('纯 BLE 写入虚拟 U 盘建议 ≤ 300 KB；更大文件请连 Wi-Fi 或使用 SG-Drop 互传');
    }
    onProgress?.call(0.35);
    final res = await bleTx.send({
      'type': 'msc_put',
      'name': filename,
      'b64': base64Encode(bytes),
      'mount': autoMountReadOnly,
      'writable': false,
    });
    if (res['ok'] == false) {
      throw StateError('BLE 写入虚拟 U 盘失败: ${res['msg'] ?? res}');
    }
    onProgress?.call(1.0);
    _applyMscJson(res);
    addLog('已通过 BLE 写入虚拟 U 盘: $filename (${SgCodec.formatBytes(bytes.length)})');
  }

  Future<Uint8List> downloadMscFile(String name) async {
    if (!wifiTx.hasEndpoint) {
      throw StateError('从 4 MB 虚拟 U 盘下载到手机需要填写开发板 Wi-Fi IP（与板子同网段或连板子热点）');
    }
    final data = await wifiTx.downloadBytes('/api/msc/download', query: {'name': name});
    addLog('已从虚拟 U 盘读取: $name (${SgCodec.formatBytes(data.length)})');
    return data;
  }

  // ===================== SG-Drop BLE Bidirectional Share =====================
  void _stopDropPoll() {
    _dropPollTimer?.cancel();
    _dropPollTimer = null;
  }

  void _startDropPoll() {
    _stopDropPoll();
    _dropPollTimer = Timer.periodic(const Duration(seconds: 3), (_) {
      if (!isDropConnected || dropBusy || _dropPolling) return;
      unawaited(pollDrop(silent: true));
    });
  }

  Future<void> connectDropBridge({String? preferredChannel}) async {
    if (dropConnecting) return;
    dropConnecting = true;
    notifyListeners();
    try {
      String targetCh = preferredChannel ?? '';
      if (targetCh.isEmpty) {
        if (mode == ControlMode.wifi && wifiTx.hasEndpoint) {
          targetCh = 'ws';
        } else if (bleTx.connected) {
          targetCh = 'ble';
        } else if (wifiTx.hasEndpoint) {
          targetCh = 'ws';
        } else {
          throw StateError('请先连接 BLE 5.0 或在「连接」页填写开发板 Wi-Fi IP');
        }
      }

      if (activeDropChannel.isNotEmpty && activeDropChannel != targetCh) {
        await disconnectDropBridge();
      }
      activeDropChannel = targetCh;
      final client = dropClient;
      await client.connect();
      try {
        final info = await client.fetchInfo();
        _applyDropSnapshot(info);
        _startDropPoll();
      } catch (_) {
        _stopDropPoll();
        await client.disconnect(sendStop: true);
        activeDropChannel = '';
        rethrow;
      }
    } catch (_) {
      if (!isDropConnected) activeDropChannel = '';
      rethrow;
    } finally {
      dropConnecting = false;
      notifyListeners();
    }
  }

  Future<void> disconnectDropBridge() async {
    _stopDropPoll();
    final ch = activeDropChannel;
    activeDropChannel = '';
    if (ch == 'ws') {
      await wifiDropClient.disconnect(sendStop: true);
    } else if (ch == 'ble') {
      await bleDropClient.disconnect(sendStop: true);
    } else {
      await bleDropClient.disconnect(sendStop: false);
      await wifiDropClient.disconnect(sendStop: false);
    }
    dropPeerOnline = false;
    notifyListeners();
  }

  void _applyDropSnapshot(Map<String, dynamic> data) {
    if (data['rev'] is num) dropRev = (data['rev'] as num).toInt();
    if (data['me'] is Map) {
      dropLocalName = (data['me']['name'] ?? dropLocalName).toString();
    }
    if (data['peer'] is Map) {
      dropPeerName = (data['peer']['name'] ?? dropPeerName).toString();
      dropPeerOnline = data['peer']['online'] == true;
    }
    if (data['peerOnline'] != null) {
      dropPeerOnline = data['peerOnline'] == true;
    }
    if (data['items'] is List) {
      dropItems = (data['items'] as List)
          .whereType<Map<String, dynamic>>()
          .map(DropItem.fromJson)
          .toList();
    }
    notifyListeners();
  }

  Future<void> pollDrop({bool force = false, bool silent = false}) async {
    if (!isDropConnected || _dropPolling) return;
    _dropPolling = true;
    try {
      final res = await dropClient.poll(force ? 0 : dropRev);
      dropPeerOnline = res['peerOnline'] == true;
      if (res['changed'] == true) {
        _applyDropSnapshot(res);
      } else {
        notifyListeners();
      }
    } catch (e) {
      if (!silent) {
        addLog('SG-Drop 同步失败: $e');
        rethrow;
      }
    } finally {
      _dropPolling = false;
    }
  }

  Future<void> sendDropText(String text) async {
    final clean = text.trim();
    if (clean.isEmpty) return;
    _hapticLight();
    await dropClient.sendText(clean);
    await pollDrop(force: true, silent: true);
    addLog('SG-Drop 已发送文字 (${clean.length} 字)');
  }

  Future<void> sendDropFileFromPath(String filename, String filePath, int totalSize) async {
    if (dropBusy) throw StateError('当前已有传输任务正在进行');
    dropBusy = true;
    dropProgress = 0;
    dropProgressText = '准备发送 $filename ...';
    notifyListeners();
    try {
      final item = await dropClient.uploadFileFromPath(
        filename,
        filePath,
        totalSize,
        onProgress: (p, txt) {
          dropProgress = p;
          dropProgressText = '$filename · $txt';
          notifyListeners();
        },
      );
      final displaySize = item.size > 0 ? item.size : totalSize;
      addLog('SG-Drop 已发送文件: $filename (${SgCodec.formatBytes(displaySize)})');
      await pollDrop(force: true, silent: true);
    } finally {
      dropBusy = false;
      dropProgress = 0;
      dropProgressText = '';
      notifyListeners();
    }
  }

  Future<void> sendDropFile(String filename, Uint8List bytes) async {
    if (dropBusy) throw StateError('当前已有传输任务正在进行');
    dropBusy = true;
    dropProgress = 0;
    dropProgressText = '准备发送 $filename ...';
    notifyListeners();
    try {
      await dropClient.uploadFile(
        filename,
        bytes,
        onProgress: (p, txt) {
          dropProgress = p;
          dropProgressText = '$filename · $txt';
          notifyListeners();
        },
      );
      addLog('SG-Drop 已发送文件: $filename (${SgCodec.formatBytes(bytes.length)})');
      await pollDrop(force: true, silent: true);
    } finally {
      dropBusy = false;
      dropProgress = 0;
      dropProgressText = '';
      notifyListeners();
    }
  }

  Future<File> downloadDropFile(DropItem item) async {
    if (dropBusy) throw StateError('当前已有传输任务正在进行');
    dropBusy = true;
    dropProgress = 0;
    dropProgressText = '正在接收 ${item.filename} ...';
    notifyListeners();
    try {
      final tempFile = await dropClient.downloadFileToTemp(
        item.id,
        item.size,
        item.sha256,
        onProgress: (p) {
          dropProgress = p;
          dropProgressText = '接收 ${item.filename} · ${(p * 100).round()}%';
          notifyListeners();
        },
      );
      final actualLen = await tempFile.length();
      addLog('SG-Drop 已接收文件: ${item.filename} (${SgCodec.formatBytes(actualLen)})');
      return tempFile;
    } finally {
      dropBusy = false;
      dropProgress = 0;
      dropProgressText = '';
      notifyListeners();
    }
  }

  Future<void> deleteDropItem(String id) async {
    await dropClient.deleteItem(id);
    await pollDrop(force: true, silent: true);
  }

  Future<void> clearDropItems() async {
    await dropClient.clearItems();
    await pollDrop(force: true, silent: true);
  }

  // ===================== Incoming JSON Message Handler =====================
  void _onDeviceMessage(Map<String, dynamic> obj) {
    final type = obj['type']?.toString() ?? '';
    if (obj['firmware'] != null) {
      status.firmware = obj['firmware'].toString();
    }

    if (type == 'type_done') {
      isDeviceBusy = false;
      _stopTimers();
      final total = obj['total'] ?? 0;
      final sent = obj['sent'] ?? total;
      setAlert(
        'ok',
        obj['msg'] == 'macro_done' ? '宏脚本执行完成' : '输入完成',
        '已完成 $sent / $total',
        progress: 1.0,
      );
      addLog('任务完成: $sent / $total');
      notifyListeners();
      return;
    }

    if (type == 'type_stop') {
      isDeviceBusy = false;
      _stopTimers();
      setAlert(
        'warn',
        '已紧急停止',
        '已中止输出并释放所有按键 (${obj['sent'] ?? 0}/${obj['total'] ?? 0})',
      );
      addLog('设备已急停');
      notifyListeners();
      return;
    }

    if (type == 'status') {
      final wasBusy = isDeviceBusy;
      status.updateFromJson(obj);
      statusRevision++;
      isDeviceBusy = status.typingActive;

      if (status.wifiConnected && status.ip.isNotEmpty) {
        _syncDeviceIp(status.ip, force: false);
      }

      if (isDeviceBusy && (status.typingState == 'typing' || status.typingState == 'macro')) {
        _countdownTimer?.cancel();
        _countdownTimer = null;
        final done = status.typingProgress;
        final total = status.typingTotal > 0 ? status.typingTotal : 1;
        final pct = (done / total).clamp(0.0, 1.0);
        final elapsed = _typingStartedAt != null
            ? DateTime.now().difference(_typingStartedAt!).inMilliseconds / 1000.0
            : 1.0;
        final rate = (elapsed > 0.5 && done > 0) ? (done / elapsed).round() : 0;
        final eta = rate > 0
            ? ' · 约剩 ${SgCodec.formatDuration(((total - done) / rate).ceil())}'
            : '';
        setAlert(
          'ok',
          status.typingState == 'macro' ? '正在运行宏脚本' : '正在模拟键盘输出',
          '进度: $done / $total${rate > 0 ? " ($rate 字/秒$eta)" : ""}',
          progress: pct,
        );
      } else if (!isDeviceBusy && wasBusy && _statusPollTimer != null) {
        _stopTimers();
        setAlert('ok', '输出完成', '开发板已完成全部输出任务', progress: 1.0);
      }
      notifyListeners();
      return;
    }

    if (type == 'wifi_status' || type == 'wifi_save') {
      final ipStr = obj['ip']?.toString() ?? '';
      if (ipStr.isNotEmpty) {
        _syncDeviceIp(ipStr, force: type == 'wifi_save');
      }
      if (obj['connected'] == true) {
        _wifiPollTimer?.cancel();
        _wifiPollTimer = null;
        status.wifiConnected = true;
        status.ip = ipStr;
        status.wifiSsid = obj['ssid']?.toString() ?? status.wifiSsid;
        addLog('开发板已连入 Wi-Fi: ${status.wifiSsid} ($ipStr)');
      }
      notifyListeners();
      return;
    }

    if (type == 'bridge_status' || type == 'bridge_start' || type == 'bridge_stop') {
      status.updateFromJson(obj);
      statusRevision++;
      notifyListeners();
      return;
    }

    if (type == 'settings') {
      status.updateFromJson(obj);
      statusRevision++;
      addLog('设备配置同步: ${obj['msg'] ?? 'ok'}');
      notifyListeners();
      return;
    }

    if (obj['ok'] == false) {
      addLog('设备错误: ${obj['msg'] ?? obj}');
    }
  }

  @override
  void dispose() {
    _stopTimers();
    _stopDropPoll();
    unawaited(bleDropClient.disconnect(sendStop: false));
    unawaited(wifiDropClient.disconnect(sendStop: false));
    _wifiPollTimer?.cancel();
    _padFlushTimer?.cancel();
    bleTx.disconnect(silent: true);
    super.dispose();
  }
}
