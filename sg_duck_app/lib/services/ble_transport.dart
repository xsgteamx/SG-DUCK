import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'dart:math' as math;
import 'dart:typed_data';
import 'package:flutter_blue_plus/flutter_blue_plus.dart';
import 'package:permission_handler/permission_handler.dart';
import 'json_framer.dart';

class BleScanEntry {
  final BluetoothDevice device;
  final String name;
  final int rssi;
  final bool isSgDuck;

  const BleScanEntry({
    required this.device,
    required this.name,
    required this.rssi,
    required this.isSgDuck,
  });
}

abstract class SgBridgeTransport {
  bool get connected;
  bool get hasBridgeChars;
  int get bridgeGeneration;
  bool get isBridgeWriteBusy;
  Future<Map<String, dynamic>> send(Map<String, dynamic> obj);
  Future<StreamSubscription<List<int>>> subscribeBridge(
    void Function(Uint8List data) onData,
  );
  Future<void> unsubscribeBridge();
  Future<void> writeBridgeRaw(Uint8List bytes, {int? generation});
}

class _StringSink implements Sink<String> {
  final void Function(String chunk) _onChunk;
  _StringSink(this._onChunk);

  @override
  void add(String data) {
    if (data.isNotEmpty) _onChunk(data);
  }

  @override
  void close() {}
}

class BleTransport implements SgBridgeTransport {
  static final Guid serviceUuid = Guid('6e400001-b5a3-f393-e0a9-e50e24dcca9e');
  static final Guid rxCharUuid = Guid('6e400002-b5a3-f393-e0a9-e50e24dcca9e');
  static final Guid txCharUuid = Guid('6e400003-b5a3-f393-e0a9-e50e24dcca9e');
  static final Guid bridgeRxCharUuid = Guid('6e400004-b5a3-f393-e0a9-e50e24dcca9e');
  static final Guid bridgeTxCharUuid = Guid('6e400005-b5a3-f393-e0a9-e50e24dcca9e');
  static const int _maxBridgePendingWrites = 16;

  final void Function(Map<String, dynamic> obj) onMessage;
  final void Function(bool connected) onStateChange;
  final void Function(String msg) onLog;
  final String Function() getToken;

  final ResponseQueue _queue = ResponseQueue();
  late final JsonStreamFramer _framer;
  ByteConversionSink? _utf8Sink;

  BluetoothDevice? _device;
  BluetoothCharacteristic? _rxChar;
  BluetoothCharacteristic? _bridgeRxChar;
  BluetoothCharacteristic? _bridgeTxChar;
  StreamSubscription<List<int>>? _notifySub;
  StreamSubscription<BluetoothConnectionState>? _connSub;
  Future<void> _writeChain = Future<void>.value();
  Future<void> _bridgeWriteChain = Future<void>.value();

  bool _connected = false;
  int _mtu = 23;
  String _deviceName = '';
  int _bridgeGen = 0;
  int _bridgePendingWrites = 0;

  @override
  bool get connected => _connected && _rxChar != null;
  @override
  bool get hasBridgeChars => connected && _bridgeRxChar != null && _bridgeTxChar != null;
  @override
  int get bridgeGeneration => _bridgeGen;
  @override
  bool get isBridgeWriteBusy => _bridgePendingWrites > 0;
  int get mtu => _mtu;
  String get deviceName => _deviceName;
  String get deviceId => _device?.remoteId.str ?? '';

  BleTransport({
    required this.onMessage,
    required this.onStateChange,
    required this.onLog,
    required this.getToken,
  }) {
    _framer = JsonStreamFramer(
      onJson: (obj) {
        _queue.resolve(obj);
        onMessage(obj);
      },
      onLog: onLog,
    );
  }

  Future<bool> ensurePermissions() async {
    if (!Platform.isAndroid) return true;
    try {
      final statuses = await [
        Permission.bluetoothScan,
        Permission.bluetoothConnect,
        Permission.locationWhenInUse,
      ].request();
      final scanOk = statuses[Permission.bluetoothScan]?.isGranted == true ||
          statuses[Permission.locationWhenInUse]?.isGranted == true;
      final connOk = statuses[Permission.bluetoothConnect]?.isGranted != false;
      if (!scanOk || !connOk) {
        onLog('请授予蓝牙扫描与连接权限后再试');
        return false;
      }
      return true;
    } catch (e) {
      onLog('蓝牙权限检查异常: $e');
      return true;
    }
  }

  Future<List<BleScanEntry>> scan({
    Duration timeout = const Duration(seconds: 5),
    void Function(List<BleScanEntry>)? onUpdate,
  }) async {
    final permOk = await ensurePermissions();
    if (!permOk) return [];

    final adapterState = await FlutterBluePlus.adapterState.first;
    if (adapterState != BluetoothAdapterState.on) {
      if (Platform.isAndroid) {
        try {
          await FlutterBluePlus.turnOn();
        } catch (_) {}
      }
      final after = await FlutterBluePlus.adapterState.first;
      if (after != BluetoothAdapterState.on) {
        throw StateError('请先开启手机蓝牙');
      }
    }

    final Map<String, BleScanEntry> found = {};
    final sub = FlutterBluePlus.scanResults.listen((results) {
      for (final r in results) {
        final advName = r.advertisementData.advName.isNotEmpty
            ? r.advertisementData.advName
            : r.device.platformName;
        final hasNus = r.advertisementData.serviceUuids.any(
          (u) => u == serviceUuid,
        );
        final isDuck = advName.toLowerCase().contains('sg_duck') ||
            advName.toLowerCase().contains('sg-duck') ||
            hasNus;
        if (advName.isEmpty && !hasNus) continue;
        final id = r.device.remoteId.str;
        found[id] = BleScanEntry(
          device: r.device,
          name: advName.isEmpty ? 'SG_Duck ($id)' : advName,
          rssi: r.rssi,
          isSgDuck: isDuck,
        );
      }
      final list = _sortScanEntries(found.values.toList());
      onUpdate?.call(list);
    });

    try {
      await FlutterBluePlus.startScan(timeout: timeout);
      await Future.delayed(timeout + const Duration(milliseconds: 200));
    } finally {
      try {
        await FlutterBluePlus.stopScan();
      } catch (_) {}
      await sub.cancel();
    }

    return _sortScanEntries(found.values.toList());
  }

  List<BleScanEntry> _sortScanEntries(List<BleScanEntry> list) {
    list.sort((a, b) {
      if (a.isSgDuck != b.isSgDuck) return a.isSgDuck ? -1 : 1;
      return b.rssi.compareTo(a.rssi);
    });
    return list;
  }

  /// 启动时按上次保存的地址直连一次：不弹权限框、不自动开蓝牙，条件不满足直接抛错。
  Future<void> reconnect(String remoteId, {String? displayName}) async {
    if (Platform.isAndroid && !await Permission.bluetoothConnect.isGranted) {
      throw StateError('未授予蓝牙连接权限');
    }
    final state = await FlutterBluePlus.adapterState
        .where((s) => s != BluetoothAdapterState.unknown)
        .first
        .timeout(const Duration(seconds: 3));
    if (state != BluetoothAdapterState.on) {
      throw StateError('手机蓝牙未开启');
    }
    await connect(
      BluetoothDevice.fromId(remoteId),
      displayName: displayName,
      timeout: const Duration(seconds: 8),
    );
  }

  Future<void> connect(
    BluetoothDevice device, {
    String? displayName,
    Duration timeout = const Duration(seconds: 15),
  }) async {
    await disconnect(silent: true);
    _device = device;
    _deviceName = displayName ?? (device.platformName.isNotEmpty ? device.platformName : 'SG_Duck');
    onLog('正在连接 BLE 5.0: $_deviceName ...');
    try {
      await _connectAndSetup(device, timeout);
    } catch (_) {
      // 只清理本次尝试；若期间用户已连上别的设备则不动它
      if (_device == device) await disconnect(silent: true);
      rethrow;
    }
  }

  Future<void> _connectAndSetup(BluetoothDevice device, Duration timeout) async {
    await device.connect(timeout: timeout, autoConnect: false);

    _connSub = device.connectionState.listen((state) {
      if (state == BluetoothConnectionState.disconnected && _connected) {
        onLog('BLE 5.0 连接已断开');
        _cleanup(notifyUi: true);
      }
    });

    if (Platform.isAndroid) {
      try {
        _mtu = await device.requestMtu(512);
        onLog('BLE MTU 协商完成: $_mtu');
      } catch (e) {
        _mtu = 23;
        onLog('BLE MTU 协商跳过: $e');
      }
    }

    final services = await device.discoverServices();
    BluetoothCharacteristic? foundRx;
    BluetoothCharacteristic? foundTx;
    BluetoothCharacteristic? foundBridgeRx;
    BluetoothCharacteristic? foundBridgeTx;

    for (final svc in services) {
      if (svc.uuid == serviceUuid) {
        for (final ch in svc.characteristics) {
          if (ch.uuid == rxCharUuid) foundRx = ch;
          if (ch.uuid == txCharUuid) foundTx = ch;
          if (ch.uuid == bridgeRxCharUuid) foundBridgeRx = ch;
          if (ch.uuid == bridgeTxCharUuid) foundBridgeTx = ch;
        }
      }
    }

    if (foundRx == null || foundTx == null) {
      throw StateError('未发现 SG-DUCK NUS GATT 服务，请确认设备为 V10+ 固件');
    }

    _rxChar = foundRx;
    _bridgeRxChar = foundBridgeRx;
    _bridgeTxChar = foundBridgeTx;
    _framer.reset();
    _utf8Sink = const Utf8Decoder(allowMalformed: true).startChunkedConversion(
      _StringSink(_framer.push),
    );

    await foundTx.setNotifyValue(true);
    _notifySub = foundTx.onValueReceived.listen((bytes) {
      if (bytes.isEmpty) return;
      _utf8Sink?.add(bytes);
    });

    _connected = true;
    onStateChange(true);
    onLog('BLE 5.0 已连接: $_deviceName (MTU=$_mtu)');
  }

  Future<void> disconnect({bool silent = false}) async {
    final dev = _device;
    _cleanup(notifyUi: !silent);
    if (dev != null) {
      try {
        await dev.disconnect();
      } catch (_) {}
    }
    if (!silent) onLog('BLE 已主动断开');
  }

  void _cleanup({required bool notifyUi}) {
    _connected = false;
    _bridgeGen++;
    _bridgePendingWrites = 0;
    _writeChain = Future<void>.value();
    _bridgeWriteChain = Future<void>.value();
    _queue.clear('BLE 连接已断开');
    _notifySub?.cancel();
    _notifySub = null;
    _connSub?.cancel();
    _connSub = null;
    _rxChar = null;
    _bridgeRxChar = null;
    _bridgeTxChar = null;
    _device = null;
    _utf8Sink = null;
    _framer.reset();
    if (notifyUi) onStateChange(false);
  }

  Future<void> _writeChunked(Uint8List bytes) async {
    final rx = _rxChar;
    if (rx == null || !_connected) {
      throw StateError('BLE 未连接');
    }
    final maxChunk = math.min(200, math.max(20, _mtu - 3));
    final useNoResp = rx.properties.writeWithoutResponse;

    for (int off = 0; off < bytes.length; off += maxChunk) {
      final end = math.min(off + maxChunk, bytes.length);
      final slice = bytes.sublist(off, end);
      await rx.write(slice, withoutResponse: useNoResp);
      if (useNoResp && bytes.length > maxChunk) {
        await Future.delayed(const Duration(milliseconds: 6));
      }
    }
  }

  @override
  Future<Map<String, dynamic>> send(Map<String, dynamic> obj) {
    if (!connected) {
      return Future.error(StateError('请先连接 BLE 5.0 设备'));
    }
    final payload = Map<String, dynamic>.from(obj);
    payload['token'] = getToken();
    final pkt = buildFramedPacket(payload);
    final isSilent = obj['silent'] == true;
    final waitFuture = isSilent
        ? Future<Map<String, dynamic>>.value({'ok': true})
        : _queue.wait(estimateBleTimeoutMs(obj, pkt.length), obj['type']?.toString());
    if (!isSilent) {
      waitFuture.ignore();
    }

    final op = _writeChain.then((_) => _writeChunked(pkt));
    _writeChain = op.catchError((Object err) {
      onLog('BLE 分片写入失败: $err');
    });

    return op.then(
      (_) => waitFuture,
      onError: (Object err, StackTrace st) {
        if (!isSilent) {
          _queue.cancel(waitFuture);
        }
        return Future<Map<String, dynamic>>.error(err, st);
      },
    );
  }

  @override
  Future<StreamSubscription<List<int>>> subscribeBridge(
    void Function(Uint8List data) onData,
  ) async {
    final btx = _bridgeTxChar;
    if (!connected || btx == null) {
      throw StateError('设备不支持 BLE 透传特征值（需 V12+ 固件）');
    }
    await btx.setNotifyValue(true);
    return btx.onValueReceived.listen((bytes) {
      if (bytes.isEmpty) return;
      onData(Uint8List.fromList(bytes));
    });
  }

  @override
  Future<void> unsubscribeBridge() async {
    _bridgeGen++;
    _bridgePendingWrites = 0;
    final btx = _bridgeTxChar;
    if (btx != null && _connected) {
      try {
        await btx.setNotifyValue(false);
      } catch (_) {}
    }
  }

  @override
  Future<void> writeBridgeRaw(Uint8List bytes, {int? generation}) {
    final brx = _bridgeRxChar;
    final expectedGen = generation ?? _bridgeGen;
    if (!connected || brx == null || expectedGen != _bridgeGen) {
      return Future.error(StateError('BLE 透传通道未就绪'));
    }
    if (_bridgePendingWrites >= _maxBridgePendingWrites) {
      return Future<void>.value();
    }
    final maxChunk = math.min(240, math.max(20, _mtu - 3));
    final useNoResp = brx.properties.writeWithoutResponse;

    _bridgePendingWrites++;
    Future<void> doWrite() async {
      try {
        if (!_connected || _bridgeRxChar == null || expectedGen != _bridgeGen) {
          return;
        }
        for (int off = 0; off < bytes.length; off += maxChunk) {
          if (!_connected || _bridgeRxChar == null || expectedGen != _bridgeGen) {
            return;
          }
          final end = math.min(off + maxChunk, bytes.length);
          final slice = bytes.sublist(off, end);
          await brx.write(slice, withoutResponse: useNoResp);
          if (useNoResp && bytes.length > maxChunk) {
            await Future.delayed(const Duration(milliseconds: 5));
          }
        }
      } finally {
        if (expectedGen == _bridgeGen && _bridgePendingWrites > 0) {
          _bridgePendingWrites--;
        }
      }
    }

    final op = _bridgeWriteChain.then((_) => doWrite());
    _bridgeWriteChain = op.catchError((_) {});
    return op;
  }
}
