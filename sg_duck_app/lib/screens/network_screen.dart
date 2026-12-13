import 'package:flutter/material.dart';
import '../models/sg_models.dart';
import '../services/sg_controller.dart';

class NetworkScreen extends StatefulWidget {
  final SgController ctrl;
  const NetworkScreen({super.key, required this.ctrl});

  @override
  State<NetworkScreen> createState() => _NetworkScreenState();
}

class _NetworkScreenState extends State<NetworkScreen> {
  late final TextEditingController _tokenCtrl;
  late final TextEditingController _ipCtrl;
  late final TextEditingController _ssidCtrl;
  final TextEditingController _passCtrl = TextEditingController();

  int _selectedBaud = 921600;
  bool _bridgeAutoStart = false;
  int _lastSyncedRev = -1;
  bool _testingWifi = false;
  bool _scanningWifi = false;

  @override
  void initState() {
    super.initState();
    _tokenCtrl = TextEditingController(text: widget.ctrl.authToken);
    _ipCtrl = TextEditingController(text: widget.ctrl.wifiIp);
    _ssidCtrl = TextEditingController();
    _selectedBaud = widget.ctrl.status.bridgeBaud;
    _bridgeAutoStart = widget.ctrl.status.bridgeAutoStart;
    _lastSyncedRev = widget.ctrl.statusRevision;
    widget.ctrl.addListener(_syncFromController);
  }

  void _syncFromController() {
    if (_ipCtrl.text != widget.ctrl.wifiIp) {
      _ipCtrl.text = widget.ctrl.wifiIp;
    }
    if (_tokenCtrl.text != widget.ctrl.authToken) {
      _tokenCtrl.text = widget.ctrl.authToken;
    }
    if (_lastSyncedRev != widget.ctrl.statusRevision) {
      _lastSyncedRev = widget.ctrl.statusRevision;
      const validBauds = [115200, 460800, 921600, 1500000, 2000000];
      if (validBauds.contains(widget.ctrl.status.bridgeBaud)) {
        _selectedBaud = widget.ctrl.status.bridgeBaud;
      }
      _bridgeAutoStart = widget.ctrl.status.bridgeAutoStart;
    }
  }

  @override
  void dispose() {
    widget.ctrl.removeListener(_syncFromController);
    _tokenCtrl.dispose();
    _ipCtrl.dispose();
    _ssidCtrl.dispose();
    _passCtrl.dispose();
    super.dispose();
  }

  void _toast(String msg) {
    if (!mounted) return;
    ScaffoldMessenger.of(context).showSnackBar(SnackBar(content: Text(msg)));
  }

  @override
  Widget build(BuildContext context) {
    final c = widget.ctrl;
    final cs = Theme.of(context).colorScheme;
    final st = c.status;

    return ListView(
      padding: const EdgeInsets.all(12),
      children: [
        // 通道切换与鉴权 Token
        Card(
          child: Padding(
            padding: const EdgeInsets.all(14),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                const Text('主控通道与鉴权', style: TextStyle(fontWeight: FontWeight.w800)),
                const SizedBox(height: 10),
                SegmentedButton<ControlMode>(
                  segments: const [
                    ButtonSegment(
                      value: ControlMode.ble,
                      icon: Icon(Icons.bluetooth, size: 18),
                      label: Text('BLE 5.0 蓝牙'),
                    ),
                    ButtonSegment(
                      value: ControlMode.wifi,
                      icon: Icon(Icons.wifi, size: 18),
                      label: Text('Wi-Fi 局域网'),
                    ),
                  ],
                  selected: {c.mode},
                  onSelectionChanged: (set) => c.setMode(set.first),
                ),
                const SizedBox(height: 10),
                TextField(
                  controller: _tokenCtrl,
                  obscureText: true,
                  decoration: const InputDecoration(
                    labelText: '鉴权密码 Token（与固件 secrets.h 一致）',
                    hintText: '请输入设备 WEB_PASSWORD',
                    prefixIcon: Icon(Icons.key_outlined, size: 18),
                  ),
                  onChanged: c.setAuthToken,
                ),
              ],
            ),
          ),
        ),
        const SizedBox(height: 10),

        // BLE 5.0 扫描连接卡
        Card(
          child: Padding(
            padding: const EdgeInsets.all(14),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                Row(
                  children: [
                    const Expanded(
                      child: Text('BLE 5.0 蓝牙直连 (NUS)', style: TextStyle(fontWeight: FontWeight.w800)),
                    ),
                    Container(
                      padding: const EdgeInsets.symmetric(horizontal: 8, vertical: 3),
                      decoration: BoxDecoration(
                        color: (c.isBleConnected ? const Color(0xFF10B981) : cs.primary).withValues(alpha: 0.16),
                        borderRadius: BorderRadius.circular(8),
                      ),
                      child: Text(
                        c.isBleConnected
                            ? '已连 MTU ${c.bleTx.mtu}'
                            : (c.isRestoring && c.mode == ControlMode.ble ? '恢复中...' : '未连接'),
                        style: TextStyle(
                          fontSize: 11,
                          fontWeight: FontWeight.w700,
                          color: c.isBleConnected ? const Color(0xFF10B981) : cs.primary,
                        ),
                      ),
                    ),
                  ],
                ),
                const SizedBox(height: 6),
                Text(
                  '免插线、不断手机外网，直接通过低功耗蓝牙连接 SG_Duck。',
                  style: TextStyle(fontSize: 12, color: cs.onSurface.withValues(alpha: 0.68)),
                ),
                const SizedBox(height: 10),
                Row(
                  children: [
                    Expanded(
                      child: FilledButton.icon(
                        onPressed: c.isScanningBle || c.isRestoring
                            ? null
                            : () async {
                                try {
                                  await c.scanBle();
                                } catch (e) {
                                  _toast('$e');
                                }
                              },
                        icon: c.isScanningBle
                            ? const SizedBox(
                                width: 16,
                                height: 16,
                                child: CircularProgressIndicator(strokeWidth: 2),
                              )
                            : const Icon(Icons.bluetooth_searching, size: 18),
                        label: Text(c.isScanningBle ? '正在扫描...' : '扫描附近 SG_Duck'),
                      ),
                    ),
                    if (c.isBleConnected) ...[
                      const SizedBox(width: 8),
                      OutlinedButton(
                        onPressed: () => c.disconnectBle(),
                        child: const Text('断开'),
                      ),
                    ],
                  ],
                ),
                if (c.bleScanList.isNotEmpty) ...[
                  const SizedBox(height: 10),
                  ...c.bleScanList.take(8).map((entry) {
                    return ListTile(
                      dense: true,
                      contentPadding: const EdgeInsets.symmetric(horizontal: 6),
                      leading: Icon(
                        entry.isSgDuck ? Icons.memory : Icons.bluetooth,
                        color: entry.isSgDuck ? cs.primary : cs.onSurface.withValues(alpha: 0.5),
                      ),
                      title: Text(
                        entry.name,
                        style: TextStyle(
                          fontWeight: entry.isSgDuck ? FontWeight.w800 : FontWeight.w500,
                        ),
                      ),
                      subtitle: Text(
                        '${entry.device.remoteId.str} · ${entry.rssi} dBm',
                        style: const TextStyle(fontSize: 11),
                      ),
                      trailing: FilledButton.tonal(
                        onPressed: () async {
                          try {
                            await c.connectBle(entry);
                            _toast('已连接 ${entry.name}');
                          } catch (e) {
                            _toast('连接失败: $e');
                          }
                        },
                        child: const Text('连接'),
                      ),
                    );
                  }),
                ],
              ],
            ),
          ),
        ),
        const SizedBox(height: 10),

        // Wi-Fi 局域网直连卡
        Card(
          child: Padding(
            padding: const EdgeInsets.all(14),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                const Text('Wi-Fi 局域网直连 (HTTP)', style: TextStyle(fontWeight: FontWeight.w800)),
                const SizedBox(height: 6),
                Text(
                  '同一局域网或手机直连板载热点 SG_Duck (192.168.4.1) 即可高速控板与 OTA 升级；BLE 连上后会自动同步 IP。',
                  style: TextStyle(fontSize: 12, color: cs.onSurface.withValues(alpha: 0.68)),
                ),
                const SizedBox(height: 10),
                TextField(
                  controller: _ipCtrl,
                  keyboardType: TextInputType.url,
                  decoration: const InputDecoration(
                    labelText: '开发板 IP',
                    hintText: '例如 192.168.1.123 或 192.168.4.1',
                  ),
                  onChanged: c.setWifiIp,
                ),
                const SizedBox(height: 8),
                Row(
                  children: [
                    Expanded(
                      child: FilledButton.icon(
                        onPressed: _testingWifi
                            ? null
                            : () async {
                                setState(() => _testingWifi = true);
                                try {
                                  await c.testWifiConnection();
                                  _toast('Wi-Fi 连接成功');
                                } catch (e) {
                                  _toast('连接失败: $e');
                                } finally {
                                  if (mounted) setState(() => _testingWifi = false);
                                }
                              },
                        icon: const Icon(Icons.wifi_find, size: 18),
                        label: Text(_testingWifi ? '测试中...' : '测试并切换 Wi-Fi'),
                      ),
                    ),
                    const SizedBox(width: 8),
                    ActionChip(
                      label: const Text('热点 192.168.4.1'),
                      onPressed: () {
                        c.setWifiIp('192.168.4.1');
                        _ipCtrl.text = '192.168.4.1';
                      },
                    ),
                  ],
                ),
              ],
            ),
          ),
        ),
        const SizedBox(height: 10),

        // V11 双机免网卡串口透传监控与控制卡
        Card(
          child: Padding(
            padding: const EdgeInsets.all(14),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                Row(
                  children: [
                    const Expanded(
                      child: Text('V11 双串口透传（CH343 ↔ OTG CDC）', style: TextStyle(fontWeight: FontWeight.w800)),
                    ),
                    Container(
                      padding: const EdgeInsets.symmetric(horizontal: 8, vertical: 3),
                      decoration: BoxDecoration(
                        color: (st.bridgeActive ? const Color(0xFF10B981) : cs.onSurface).withValues(alpha: 0.14),
                        borderRadius: BorderRadius.circular(8),
                      ),
                      child: Text(
                        st.bridgeActive ? '透传中' : '待机',
                        style: TextStyle(
                          fontSize: 11,
                          fontWeight: FontWeight.w700,
                          color: st.bridgeActive ? const Color(0xFF10B981) : cs.onSurface.withValues(alpha: 0.7),
                        ),
                      ),
                    ),
                  ],
                ),
                const SizedBox(height: 6),
                Text(
                  '零新增网卡双机串口桥接；透传期间手机仍可通过 BLE / Wi-Fi 实时监控流量与远程启停。',
                  style: TextStyle(fontSize: 12, color: cs.onSurface.withValues(alpha: 0.68)),
                ),
                const SizedBox(height: 10),
                Row(
                  children: [
                    _BridgeStatBox('OTG CDC', st.usbCdcConnected ? '已打开' : '未打开'),
                    const SizedBox(width: 8),
                    _BridgeStatBox('CH343 → OTG', SgCodec.formatBytes(st.bridgeUartToUsbBytes)),
                    const SizedBox(width: 8),
                    _BridgeStatBox('OTG → CH343', SgCodec.formatBytes(st.bridgeUsbToUartBytes)),
                  ],
                ),
                const SizedBox(height: 10),
                DropdownButtonFormField<int>(
                  value: _selectedBaud,
                  decoration: const InputDecoration(labelText: 'CH343 透传波特率'),
                  items: const [
                    DropdownMenuItem(value: 115200, child: Text('115200 bps（兼容调试）')),
                    DropdownMenuItem(value: 460800, child: Text('460800 bps（稳健中速）')),
                    DropdownMenuItem(value: 921600, child: Text('921600 bps（推荐 ~85 KB/s）')),
                    DropdownMenuItem(value: 1500000, child: Text('1500000 bps（高速）')),
                    DropdownMenuItem(value: 2000000, child: Text('2000000 bps（极限）')),
                  ],
                  onChanged: (v) {
                    if (v != null) setState(() => _selectedBaud = v);
                  },
                ),
                SwitchListTile(
                  contentPadding: EdgeInsets.zero,
                  title: const Text('开机自动进入双串口透传', style: TextStyle(fontSize: 13)),
                  value: _bridgeAutoStart,
                  onChanged: (v) => setState(() => _bridgeAutoStart = v),
                ),
                Wrap(
                  spacing: 8,
                  runSpacing: 8,
                  children: [
                    FilledButton(
                      onPressed: c.canSendNow
                          ? () async {
                              try {
                                await c.startSerialBridge(_selectedBaud);
                                _toast('已开启双串口透传');
                              } catch (e) {
                                _toast('开启失败: $e');
                              }
                            }
                          : null,
                      child: const Text('开启透传'),
                    ),
                    FilledButton.tonal(
                      style: FilledButton.styleFrom(
                        backgroundColor: const Color(0xFFEF4444).withValues(alpha: 0.18),
                        foregroundColor: const Color(0xFFF87171),
                      ),
                      onPressed: c.canSendNow
                          ? () async {
                              try {
                                await c.stopSerialBridge();
                                _toast('已停止透传并恢复控制台');
                              } catch (e) {
                                _toast('停止失败: $e');
                              }
                            }
                          : null,
                      child: const Text('停止并恢复'),
                    ),
                    OutlinedButton(
                      onPressed: c.canSendNow
                          ? () async {
                              try {
                                await c.saveBridgeDefaults(_selectedBaud, _bridgeAutoStart);
                                _toast('透传默认配置已保存');
                              } catch (e) {
                                _toast('保存失败: $e');
                              }
                            }
                          : null,
                      child: const Text('保存配置'),
                    ),
                    IconButton(
                      tooltip: '刷新流量',
                      onPressed: c.canSendNow ? () => c.refreshBridgeStatus() : null,
                      icon: const Icon(Icons.refresh),
                    ),
                  ],
                ),
              ],
            ),
          ),
        ),
        const SizedBox(height: 10),

        // 开发板 2.4GHz Wi-Fi 配网卡
        Card(
          child: Padding(
            padding: const EdgeInsets.all(14),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                const Text('开发板 2.4GHz Wi-Fi 配网', style: TextStyle(fontWeight: FontWeight.w800)),
                const SizedBox(height: 8),
                Wrap(
                  spacing: 8,
                  runSpacing: 8,
                  children: [
                    FilledButton.tonalIcon(
                      onPressed: (_scanningWifi || !c.canSendNow)
                          ? null
                          : () async {
                              setState(() => _scanningWifi = true);
                              try {
                                await c.scanDeviceWifi();
                              } catch (e) {
                                _toast('扫描失败: $e');
                              } finally {
                                if (mounted) setState(() => _scanningWifi = false);
                              }
                            },
                      icon: const Icon(Icons.radar, size: 18),
                      label: Text(_scanningWifi ? '扫描中...' : '扫描附近 Wi-Fi'),
                    ),
                    OutlinedButton(
                      onPressed: c.canSendNow
                          ? () async {
                              try {
                                await c.clearDeviceWifi();
                                _toast('已清空 Wi-Fi 配置');
                              } catch (e) {
                                _toast('清空失败: $e');
                              }
                            }
                          : null,
                      child: const Text('清空配置'),
                    ),
                  ],
                ),
                if (c.wifiNetworks.isNotEmpty) ...[
                  const SizedBox(height: 8),
                  ...c.wifiNetworks.take(8).map((n) {
                    return ListTile(
                      dense: true,
                      contentPadding: const EdgeInsets.symmetric(horizontal: 4),
                      leading: Icon(n.encrypted ? Icons.wifi_lock : Icons.wifi, size: 18),
                      title: Text(n.ssid.isEmpty ? '(隐藏 SSID)' : n.ssid),
                      subtitle: Text('CH ${n.channel} · ${n.rssi} dBm', style: const TextStyle(fontSize: 11)),
                      onTap: () => _ssidCtrl.text = n.ssid,
                    );
                  }),
                ],
                const SizedBox(height: 10),
                TextField(
                  controller: _ssidCtrl,
                  decoration: const InputDecoration(labelText: 'Wi-Fi SSID（仅 2.4GHz）'),
                ),
                const SizedBox(height: 8),
                TextField(
                  controller: _passCtrl,
                  obscureText: true,
                  decoration: const InputDecoration(labelText: 'Wi-Fi 密码'),
                ),
                const SizedBox(height: 10),
                FilledButton(
                  onPressed: c.canSendNow
                      ? () async {
                          if (_ssidCtrl.text.trim().isEmpty) {
                            _toast('请先填写 SSID');
                            return;
                          }
                          try {
                            await c.saveDeviceWifi(_ssidCtrl.text, _passCtrl.text);
                            _toast('已提交配网，等待开发板连网回传 IP...');
                          } catch (e) {
                            _toast('提交失败: $e');
                          }
                        }
                      : null,
                  child: const Text('保存并异步连接 Wi-Fi'),
                ),
              ],
            ),
          ),
        ),
      ],
    );
  }
}

class _BridgeStatBox extends StatelessWidget {
  final String k;
  final String v;
  const _BridgeStatBox(this.k, this.v);

  @override
  Widget build(BuildContext context) {
    final cs = Theme.of(context).colorScheme;
    return Expanded(
      child: Container(
        padding: const EdgeInsets.symmetric(horizontal: 8, vertical: 8),
        decoration: BoxDecoration(
          color: cs.primary.withValues(alpha: 0.08),
          borderRadius: BorderRadius.circular(10),
        ),
        child: Column(
          crossAxisAlignment: CrossAxisAlignment.start,
          children: [
            Text(k, style: TextStyle(fontSize: 10, color: cs.onSurface.withValues(alpha: 0.6))),
            const SizedBox(height: 2),
            Text(v, style: const TextStyle(fontSize: 12, fontWeight: FontWeight.w800)),
          ],
        ),
      ),
    );
  }
}
