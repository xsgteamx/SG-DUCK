import 'dart:io';
import 'package:file_picker/file_picker.dart';
import 'package:flutter/material.dart';
import '../models/sg_models.dart';
import '../services/external_links.dart';
import '../services/sg_controller.dart';

class DeviceScreen extends StatefulWidget {
  final SgController ctrl;
  const DeviceScreen({super.key, required this.ctrl});

  @override
  State<DeviceScreen> createState() => _DeviceScreenState();
}

class _DeviceScreenState extends State<DeviceScreen> {
  late bool _kaEnabled;
  late TextEditingController _kaIntervalCtrl;
  late String _kaAction;

  late bool _bleEnabled;
  late bool _rgbEnabled;
  late int _rgbPin;
  late double _rgbBrightness;
  int _lastSyncedRev = -1;

  double? _otaProgress;
  String _otaStatus = '待机（需填写开发板 Wi-Fi IP 后无线刷入 .bin）';

  @override
  void initState() {
    super.initState();
    final st = widget.ctrl.status;
    _kaEnabled = st.keepAliveEnabled;
    _kaIntervalCtrl = TextEditingController(text: st.keepAliveInterval.toString());
    _kaAction = st.keepAliveAction;
    _bleEnabled = st.bleEnabled;
    _rgbEnabled = st.rgbEnabled;
    _rgbPin = const [48, 38, 0].contains(st.rgbPin) ? st.rgbPin : 48;
    _rgbBrightness = st.rgbBrightness.toDouble().clamp(0, 255);
    _lastSyncedRev = widget.ctrl.statusRevision;
    widget.ctrl.addListener(_syncFromDevice);
  }

  void _syncFromDevice() {
    if (_lastSyncedRev == widget.ctrl.statusRevision) return;
    _lastSyncedRev = widget.ctrl.statusRevision;
    final st = widget.ctrl.status;
    _kaEnabled = st.keepAliveEnabled;
    _kaIntervalCtrl.text = st.keepAliveInterval.toString();
    _kaAction = st.keepAliveAction;
    _bleEnabled = st.bleEnabled;
    _rgbEnabled = st.rgbEnabled;
    if (const [48, 38, 0].contains(st.rgbPin)) _rgbPin = st.rgbPin;
    _rgbBrightness = st.rgbBrightness.toDouble().clamp(0, 255);
  }

  @override
  void dispose() {
    widget.ctrl.removeListener(_syncFromDevice);
    _kaIntervalCtrl.dispose();
    super.dispose();
  }

  void _toast(String msg) {
    if (!mounted) return;
    ScaffoldMessenger.of(context).showSnackBar(SnackBar(content: Text(msg)));
  }

  Future<void> _pickAndRunOta() async {
    final result = await FilePicker.platform.pickFiles(
      type: FileType.custom,
      allowedExtensions: ['bin'],
      withData: true,
    );
    if (result == null || result.files.isEmpty) return;
    final picked = result.files.first;
    final bytes = picked.bytes ??
        (picked.path != null ? await File(picked.path!).readAsBytes() : null);
    if (bytes == null) return;

    final confirmed = await showDialog<bool>(
      context: context,
      builder: (_) => AlertDialog(
        title: const Text('确认 Web OTA 固件升级？'),
        content: Text('文件: ${picked.name} (${SgCodec.formatBytes(bytes.length)})\n升级完成后开发板将自动重启。'),
        actions: [
          TextButton(onPressed: () => Navigator.pop(context, false), child: const Text('取消')),
          FilledButton(onPressed: () => Navigator.pop(context, true), child: const Text('开始刷写')),
        ],
      ),
    );
    if (confirmed != true) return;

    setState(() {
      _otaProgress = 0;
      _otaStatus = '正在上传并刷写 ${picked.name}...';
    });

    try {
      final res = await widget.ctrl.uploadOtaFirmware(picked.name, bytes, (p) {
        if (mounted) {
          setState(() {
            _otaProgress = p;
            _otaStatus = '上传并刷写中: ${(p * 100).round()}%';
          });
        }
      });
      if (mounted) {
        setState(() {
          _otaProgress = res['ok'] == true ? 1.0 : null;
          _otaStatus = res['ok'] == true
              ? 'OTA 成功！开发板正在重启，3~5 秒后可刷新状态。'
              : 'OTA 失败: ${res['msg'] ?? 'unknown'}';
        });
      }
    } catch (e) {
      if (mounted) {
        setState(() {
          _otaProgress = null;
          _otaStatus = 'OTA 出错: $e';
        });
      }
    }
  }

  Future<void> _pickAndUploadFs() async {
    final result = await FilePicker.platform.pickFiles(withData: true);
    if (result == null || result.files.isEmpty) return;
    final picked = result.files.first;
    final bytes = picked.bytes ??
        (picked.path != null ? await File(picked.path!).readAsBytes() : null);
    if (bytes == null) return;
    try {
      final res = await widget.ctrl.uploadFsFile(picked.name, bytes);
      _toast(res['ok'] == true ? '已上传 ${res['path']}' : '上传失败: ${res['msg']}');
    } catch (e) {
      _toast('上传失败（需 Wi-Fi IP）: $e');
    }
  }

  @override
  Widget build(BuildContext context) {
    final c = widget.ctrl;
    final st = c.status;
    final cs = Theme.of(context).colorScheme;

    return ListView(
      padding: const EdgeInsets.all(12),
      children: [
        // 硬件状态仪表盘
        Card(
          child: Padding(
            padding: const EdgeInsets.all(14),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                Row(
                  children: [
                    const Expanded(
                      child: Text('硬件运行遥测', style: TextStyle(fontWeight: FontWeight.w800)),
                    ),
                    TextButton.icon(
                      onPressed: c.canSendNow ? () => c.queryStatus() : null,
                      icon: const Icon(Icons.refresh, size: 17),
                      label: const Text('刷新'),
                    ),
                    TextButton.icon(
                      onPressed: c.canSendNow
                          ? () async {
                              final ok = await showDialog<bool>(
                                context: context,
                                builder: (_) => AlertDialog(
                                  title: const Text('重启开发板'),
                                  content: const Text('确认重启 SG-DUCK？'),
                                  actions: [
                                    TextButton(onPressed: () => Navigator.pop(context, false), child: const Text('取消')),
                                    FilledButton(onPressed: () => Navigator.pop(context, true), child: const Text('重启')),
                                  ],
                                ),
                              );
                              if (ok == true) {
                                await c.rebootDevice();
                                _toast('已下发重启指令');
                              }
                            }
                          : null,
                      icon: const Icon(Icons.restart_alt, size: 17),
                      label: const Text('重启'),
                    ),
                  ],
                ),
                const SizedBox(height: 8),
                GridView.count(
                  crossAxisCount: 2,
                  shrinkWrap: true,
                  physics: const NeverScrollableScrollPhysics(),
                  mainAxisSpacing: 8,
                  crossAxisSpacing: 8,
                  childAspectRatio: 2.8,
                  children: [
                    _TelemetryTile('固件版本', st.firmware),
                    _TelemetryTile('Wi-Fi / IP', st.wifiConnected ? st.ip : (st.setupPortalActive ? '热点 192.168.4.1' : '未连接')),
                    _TelemetryTile('BLE 5.0', st.bleConnected ? '已连 MTU ${st.bleMtu}' : (st.bleEnabled ? '广播待机' : '已关闭')),
                    _TelemetryTile('PSRAM 空闲', '${st.freePsramKB} / ${st.psramSizeKB} KB'),
                    _TelemetryTile('LittleFS', '${st.littleFsUsedKB} / ${st.littleFsTotalKB} KB'),
                    _TelemetryTile('V11 透传', st.bridgeActive ? '${st.bridgeBaud} bps' : '待机'),
                  ],
                ),
              ],
            ),
          ),
        ),
        const SizedBox(height: 10),

        // 防锁屏保活
        Card(
          child: Padding(
            padding: const EdgeInsets.all(14),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                const Text('防锁屏保活', style: TextStyle(fontWeight: FontWeight.w800)),
                SwitchListTile(
                  contentPadding: EdgeInsets.zero,
                  title: const Text('启用保活（也支持短按板载 BOOT 键切换）', style: TextStyle(fontSize: 13)),
                  value: _kaEnabled,
                  onChanged: (v) => setState(() => _kaEnabled = v),
                ),
                Row(
                  children: [
                    Expanded(
                      child: TextField(
                        controller: _kaIntervalCtrl,
                        keyboardType: TextInputType.number,
                        decoration: const InputDecoration(labelText: '间隔（秒）'),
                      ),
                    ),
                    const SizedBox(width: 10),
                    Expanded(
                      flex: 2,
                      child: DropdownButtonFormField<String>(
                        value: const ['shift', 'mouse_move', 'mouse_click', 'f5', 'click_f5', 'click_f5_loop']
                                .contains(_kaAction)
                            ? _kaAction
                            : 'click_f5',
                        decoration: const InputDecoration(labelText: '保活动作'),
                        items: const [
                          DropdownMenuItem(value: 'shift', child: Text('轻按 Shift（推荐）')),
                          DropdownMenuItem(value: 'mouse_move', child: Text('鼠标轻微移动')),
                          DropdownMenuItem(value: 'mouse_click', child: Text('鼠标左键点击')),
                          DropdownMenuItem(value: 'f5', child: Text('按一次 F5')),
                          DropdownMenuItem(value: 'click_f5', child: Text('左键点击 + F5')),
                          DropdownMenuItem(value: 'click_f5_loop', child: Text('点击+F5 循环10次')),
                        ],
                        onChanged: (v) {
                          if (v != null) setState(() => _kaAction = v);
                        },
                      ),
                    ),
                  ],
                ),
                const SizedBox(height: 10),
                FilledButton(
                  onPressed: c.canSendNow
                      ? () async {
                          final sec = int.tryParse(_kaIntervalCtrl.text.trim()) ?? 180;
                          try {
                            await c.saveKeepAliveSettings(
                              enabled: _kaEnabled,
                              interval: sec,
                              action: _kaAction,
                            );
                            _toast('保活设置已保存');
                          } catch (e) {
                            _toast('保存失败: $e');
                          }
                        }
                      : null,
                  child: const Text('保存保活设置'),
                ),
              ],
            ),
          ),
        ),
        const SizedBox(height: 10),

        // 硬件设置：BLE & RGB
        Card(
          child: Padding(
            padding: const EdgeInsets.all(14),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                const Text('硬件控制（BLE 广播 & RGB 状态灯）', style: TextStyle(fontWeight: FontWeight.w800)),
                SwitchListTile(
                  contentPadding: EdgeInsets.zero,
                  title: const Text('启用板载 BLE 5.0 广播 (SG_Duck)', style: TextStyle(fontSize: 13)),
                  value: _bleEnabled,
                  onChanged: (v) => setState(() => _bleEnabled = v),
                ),
                SwitchListTile(
                  contentPadding: EdgeInsets.zero,
                  title: const Text('启用板载 RGB 状态指示灯', style: TextStyle(fontSize: 13)),
                  value: _rgbEnabled,
                  onChanged: (v) => setState(() => _rgbEnabled = v),
                ),
                DropdownButtonFormField<int>(
                  value: _rgbPin,
                  decoration: const InputDecoration(labelText: 'RGB LED 引脚'),
                  items: const [
                    DropdownMenuItem(value: 48, child: Text('GPIO 48 (DevKitC-1 v1.0)')),
                    DropdownMenuItem(value: 38, child: Text('GPIO 38 (DevKitC-1 v1.1)')),
                    DropdownMenuItem(value: 0, child: Text('0 (关闭)')),
                  ],
                  onChanged: (v) {
                    if (v != null) setState(() => _rgbPin = v);
                  },
                ),
                const SizedBox(height: 8),
                Row(
                  children: [
                    Text('亮度 ${_rgbBrightness.round()} / 255', style: const TextStyle(fontSize: 12)),
                    Expanded(
                      child: Slider(
                        value: _rgbBrightness,
                        min: 0,
                        max: 255,
                        onChanged: (v) => setState(() => _rgbBrightness = v),
                      ),
                    ),
                  ],
                ),
                FilledButton(
                  onPressed: c.canSendNow
                      ? () async {
                          try {
                            await c.saveHardwareSettings(
                              bleEnabled: _bleEnabled,
                              rgbEnabled: _rgbEnabled,
                              rgbPin: _rgbPin,
                              rgbBrightness: _rgbBrightness.round(),
                            );
                            _toast('硬件设置已保存');
                          } catch (e) {
                            _toast('保存失败: $e');
                          }
                        }
                      : null,
                  child: const Text('保存硬件设置'),
                ),
              ],
            ),
          ),
        ),
        const SizedBox(height: 10),

        // Web OTA & LittleFS 管理
        Card(
          child: Padding(
            padding: const EdgeInsets.all(14),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                const Text('Web OTA 无线升级 & LittleFS 文件管理', style: TextStyle(fontWeight: FontWeight.w800)),
                const SizedBox(height: 6),
                Text(_otaStatus, style: TextStyle(fontSize: 12, color: cs.onSurface.withValues(alpha: 0.7))),
                if (_otaProgress != null) ...[
                  const SizedBox(height: 8),
                  LinearProgressIndicator(value: _otaProgress),
                ],
                const SizedBox(height: 10),
                Wrap(
                  spacing: 8,
                  runSpacing: 8,
                  children: [
                    FilledButton.icon(
                      onPressed: c.wifiTx.hasEndpoint ? _pickAndRunOta : null,
                      icon: const Icon(Icons.system_update_alt, size: 18),
                      label: const Text('选择 .bin 无线升级'),
                    ),
                    FilledButton.tonalIcon(
                      onPressed: c.wifiTx.hasEndpoint ? _pickAndUploadFs : null,
                      icon: const Icon(Icons.upload_file, size: 18),
                      label: const Text('上传到 LittleFS'),
                    ),
                    OutlinedButton(
                      onPressed: c.canSendNow ? () => c.refreshFsList() : null,
                      child: const Text('刷新文件'),
                    ),
                  ],
                ),
                if (c.fsFiles.isNotEmpty) ...[
                  const SizedBox(height: 10),
                  ...c.fsFiles.map((f) {
                    return ListTile(
                      dense: true,
                      contentPadding: EdgeInsets.zero,
                      leading: const Icon(Icons.description_outlined, size: 18),
                      title: Text(f.name, style: const TextStyle(fontFamily: 'monospace', fontSize: 13)),
                      subtitle: Text(SgCodec.formatBytes(f.size), style: const TextStyle(fontSize: 11)),
                      trailing: f.name == '/index.html'
                          ? const Chip(label: Text('核心页', style: TextStyle(fontSize: 11)))
                          : IconButton(
                              icon: const Icon(Icons.delete_outline, size: 19, color: Color(0xFFEF4444)),
                              onPressed: () => c.deleteFsFile(f.name),
                            ),
                    );
                  }),
                ],
              ],
            ),
          ),
        ),
        const SizedBox(height: 10),

        // 实时日志终端
        Card(
          child: Padding(
            padding: const EdgeInsets.all(14),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                Row(
                  children: [
                    const Expanded(child: Text('实时日志', style: TextStyle(fontWeight: FontWeight.w800))),
                    TextButton(onPressed: c.clearLogs, child: const Text('清空')),
                  ],
                ),
                Container(
                  height: 180,
                  width: double.infinity,
                  padding: const EdgeInsets.all(10),
                  decoration: BoxDecoration(
                    color: Colors.black.withValues(alpha: 0.32),
                    borderRadius: BorderRadius.circular(10),
                  ),
                  child: SingleChildScrollView(
                    reverse: true,
                    child: SelectableText(
                      c.logs.isEmpty ? '暂无日志' : c.logs.join('\n'),
                      style: const TextStyle(fontFamily: 'monospace', fontSize: 11, height: 1.45),
                    ),
                  ),
                ),
              ],
            ),
          ),
        ),
        const SizedBox(height: 10),

        // 开源项目与 GitHub 链接卡
        Card(
          child: Padding(
            padding: const EdgeInsets.all(14),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                const Text('关于 SG-DUCK 开源项目', style: TextStyle(fontWeight: FontWeight.w800)),
                const SizedBox(height: 6),
                InkWell(
                  onTap: () => SgLinks.openUrl(context, SgLinks.repoUrl),
                  child: Text(
                    SgLinks.repoUrl,
                    style: TextStyle(
                      fontSize: 13,
                      color: cs.primary,
                      decoration: TextDecoration.underline,
                    ),
                  ),
                ),
                const SizedBox(height: 10),
                Wrap(
                  spacing: 8,
                  runSpacing: 8,
                  children: [
                    FilledButton.tonalIcon(
                      onPressed: () => SgLinks.openUrl(context, SgLinks.repoUrl),
                      icon: const Icon(Icons.open_in_new, size: 16),
                      label: const Text('打开 GitHub 仓库'),
                    ),
                    OutlinedButton.icon(
                      onPressed: () => SgLinks.openUrl(context, SgLinks.releasesUrl),
                      icon: const Icon(Icons.download_rounded, size: 16),
                      label: const Text('Releases 下载新版 APK'),
                    ),
                    OutlinedButton.icon(
                      onPressed: () => SgLinks.copyUrl(context, SgLinks.repoUrl),
                      icon: const Icon(Icons.copy, size: 16),
                      label: const Text('复制地址'),
                    ),
                  ],
                ),
              ],
            ),
          ),
        ),
      ],
    );
  }
}

class _TelemetryTile extends StatelessWidget {
  final String k;
  final String v;
  const _TelemetryTile(this.k, this.v);

  @override
  Widget build(BuildContext context) {
    final cs = Theme.of(context).colorScheme;
    return Container(
      padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 6),
      decoration: BoxDecoration(
        color: cs.primary.withValues(alpha: 0.08),
        borderRadius: BorderRadius.circular(10),
      ),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        mainAxisAlignment: MainAxisAlignment.center,
        children: [
          Text(k, style: TextStyle(fontSize: 10, color: cs.onSurface.withValues(alpha: 0.6))),
          const SizedBox(height: 2),
          Text(
            v,
            maxLines: 1,
            overflow: TextOverflow.ellipsis,
            style: const TextStyle(fontSize: 12, fontWeight: FontWeight.w700),
          ),
        ],
      ),
    );
  }
}
