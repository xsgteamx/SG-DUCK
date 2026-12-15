import 'dart:io';
import 'package:file_picker/file_picker.dart';
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import '../models/sg_models.dart';
import '../services/external_links.dart';
import '../services/sg_controller.dart';

class DropScreen extends StatefulWidget {
  final SgController ctrl;
  const DropScreen({super.key, required this.ctrl});

  @override
  State<DropScreen> createState() => _DropScreenState();
}

class _DropScreenState extends State<DropScreen> {
  int _modeTab = 0; // 0 = SG-Drop (BLE 双向互传), 1 = 4MB 虚拟 U 盘
  final TextEditingController _textCtrl = TextEditingController();
  bool _mscBusy = false;
  double _mscProgress = 0;
  String _mscStatusMsg = '';

  @override
  void dispose() {
    _textCtrl.dispose();
    super.dispose();
  }

  void _snack(String msg, {bool isErr = false}) {
    if (!mounted) return;
    ScaffoldMessenger.of(context).showSnackBar(
      SnackBar(
        content: Text(msg),
        backgroundColor: isErr ? const Color(0xFFDC2626) : null,
      ),
    );
  }

  Future<({String name, String? path, Uint8List? bytes, int size})?> _pickFile() async {
    final res = await FilePicker.platform.pickFiles(withData: false);
    if (res == null || res.files.isEmpty) return null;
    final f = res.files.first;
    if (f.path == null && f.bytes == null) {
      _snack('无法读取所选文件内容', isErr: true);
      return null;
    }
    return (name: f.name, path: f.path, bytes: f.bytes, size: f.size);
  }

  Future<void> _onToggleDrop({String? preferredChannel}) async {
    final c = widget.ctrl;
    try {
      if (c.isDropConnected && preferredChannel == null) {
        await c.disconnectDropBridge();
        _snack('已断开 SG-Drop 无线互传通道');
      } else {
        await c.connectDropBridge(preferredChannel: preferredChannel);
        _snack('已通过 ${c.dropChannelLabel} 连上 ${c.dropPeerName}，现在可以双向互传');
      }
    } catch (e) {
      _snack('$e', isErr: true);
    }
  }

  Future<void> _onSendDropFile() async {
    final c = widget.ctrl;
    if (!c.isDropConnected) {
      _snack('请先点击上方「开启无线互传」', isErr: true);
      return;
    }
    final picked = await _pickFile();
    if (picked == null) return;
    try {
      if (picked.path != null) {
        await c.sendDropFileFromPath(picked.name, picked.path!, picked.size);
      } else if (picked.bytes != null) {
        await c.sendDropFile(picked.name, picked.bytes!);
      } else {
        _snack('无法读取所选文件内容', isErr: true);
        return;
      }
      _snack('已发送 ${picked.name} 到 ${c.dropPeerName}');
    } catch (e) {
      _snack('发送失败: $e', isErr: true);
    }
  }

  Future<void> _onSendDropText() async {
    final c = widget.ctrl;
    final txt = _textCtrl.text.trim();
    if (txt.isEmpty) return;
    if (!c.isDropConnected) {
      _snack('请先开启无线互传通道', isErr: true);
      return;
    }
    try {
      await c.sendDropText(txt);
      _textCtrl.clear();
      _snack('文字已发送');
    } catch (e) {
      _snack('发送失败: $e', isErr: true);
    }
  }

  Future<void> _onDownloadDropFile(DropItem item) async {
    final c = widget.ctrl;
    File? tempFile;
    try {
      tempFile = await c.downloadDropFile(item);
      final saved = await SgLinks.saveFilePathToDownloads(
        item.filename,
        tempFile.path,
        mimeType: item.mime,
      );
      _snack('已保存至 $saved');
    } catch (e) {
      _snack('接收失败: $e', isErr: true);
    } finally {
      if (tempFile != null) {
        try {
          if (await tempFile.exists()) {
            await tempFile.delete();
          }
        } catch (_) {}
      }
    }
  }

  Future<void> _onUploadMsc() async {
    final picked = await _pickFile();
    if (picked == null) return;
    final fileSize = picked.bytes?.length ??
        (picked.size > 0
            ? picked.size
            : (picked.path != null ? await File(picked.path!).length() : 0));
    if (fileSize > SgController.maxMscFileBytes) {
      _snack(
        '文件超过 4 MB 虚拟 U 盘可用空间 (${SgCodec.formatBytes(fileSize)} / 3.81 MB)',
        isErr: true,
      );
      return;
    }
    if (!widget.ctrl.wifiTx.hasEndpoint && fileSize > 300 * 1024) {
      _snack('纯 BLE 写入虚拟 U 盘建议 ≤ 300 KB；更大文件请连 Wi-Fi 或使用 SG-Drop 互传', isErr: true);
      return;
    }
    Uint8List? bytes = picked.bytes;
    if (bytes == null && picked.path != null) {
      bytes = await File(picked.path!).readAsBytes();
    }
    if (bytes == null) {
      _snack('无法读取所选文件内容', isErr: true);
      return;
    }
    setState(() {
      _mscBusy = true;
      _mscProgress = 0;
      _mscStatusMsg = '正在写入 ${picked.name} ...';
    });
    try {
      await widget.ctrl.uploadMscFile(
        picked.name,
        bytes,
        autoMountReadOnly: true,
        onProgress: (p) {
          if (mounted) {
            setState(() {
              _mscProgress = p;
              _mscStatusMsg = '写入 ${picked.name} · ${(p * 100).round()}%';
            });
          }
        },
      );
      _snack('已写入 4 MB 虚拟 U 盘并自动挂载给目标电脑');
    } catch (e) {
      _snack('$e', isErr: true);
    } finally {
      if (mounted) {
        setState(() {
          _mscBusy = false;
          _mscProgress = 0;
          _mscStatusMsg = '';
        });
      }
    }
  }

  Future<void> _onDownloadMsc(FsFileItem file) async {
    setState(() {
      _mscBusy = true;
      _mscProgress = 0.5;
      _mscStatusMsg = '正在从虚拟 U 盘下载 ${file.name} ...';
    });
    try {
      final bytes = await widget.ctrl.downloadMscFile(file.name);
      final saved = await SgLinks.saveFileToDownloads(file.name, bytes);
      _snack('已保存至 $saved');
    } catch (e) {
      _snack('$e', isErr: true);
    } finally {
      if (mounted) {
        setState(() {
          _mscBusy = false;
          _mscProgress = 0;
          _mscStatusMsg = '';
        });
      }
    }
  }

  @override
  Widget build(BuildContext context) {
    final c = widget.ctrl;
    final cs = Theme.of(context).colorScheme;

    return ListView(
      padding: const EdgeInsets.fromLTRB(14, 12, 14, 28),
      children: [
        SegmentedButton<int>(
          segments: const [
            ButtonSegment<int>(
              value: 0,
              icon: Icon(Icons.swap_horiz_rounded, size: 18),
              label: Text('SG-Drop 互传'),
            ),
            ButtonSegment<int>(
              value: 1,
              icon: Icon(Icons.usb_rounded, size: 18),
              label: Text('4MB 虚拟 U 盘'),
            ),
          ],
          selected: {_modeTab},
          onSelectionChanged: (sel) {
            setState(() => _modeTab = sel.first);
            if (sel.first == 1 && c.canSendNow) {
              c.refreshMscStatus().catchError((_) {});
            }
          },
        ),
        const SizedBox(height: 12),
        if (_modeTab == 0) _buildDropView(c, cs) else _buildMscView(c, cs),
      ],
    );
  }

  Widget _buildDropView(SgController c, ColorScheme cs) {
    final connected = c.isDropConnected;
    final statusColor = connected ? const Color(0xFF10B981) : const Color(0xFFF59E0B);

    return Column(
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: [
        // 顶部状态卡
        Card(
          child: Padding(
            padding: const EdgeInsets.all(14),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                Row(
                  children: [
                    Container(
                      width: 10,
                      height: 10,
                      decoration: BoxDecoration(color: statusColor, shape: BoxShape.circle),
                    ),
                    const SizedBox(width: 8),
                    Expanded(
                      child: Text(
                        connected
                            ? '已连通 (${c.dropChannelLabel})：${c.dropPeerName} (${c.dropPeerOnline ? "对方在线" : "可离线投递"})'
                            : 'SG-Drop 无线双向互传（未开启）',
                        style: const TextStyle(fontWeight: FontWeight.w700, fontSize: 14),
                      ),
                    ),
                    if (connected)
                      IconButton(
                        tooltip: '手动刷新记录',
                        onPressed: c.dropBusy
                            ? null
                            : () => c.pollDrop(force: true).catchError(
                                  (Object e) => _snack('刷新失败: $e', isErr: true),
                                ),
                        icon: const Icon(Icons.refresh_rounded, size: 20),
                      ),
                  ],
                ),
                const SizedBox(height: 6),
                Text(
                  '支持 BLE 5.0（~20 KB/s）与 Wi-Fi WebSocket（~200+ KB/s，需 FW v12.5+）双通道直连目标机 sg_drop.py，零新增网卡、与控板并发零冲突。',
                  style: TextStyle(fontSize: 12, color: cs.onSurface.withValues(alpha: 0.68)),
                ),
                const SizedBox(height: 12),
                Row(
                  children: [
                    Expanded(
                      child: FilledButton.icon(
                        onPressed: c.dropConnecting ? null : () => _onToggleDrop(),
                        style: connected
                            ? FilledButton.styleFrom(
                                backgroundColor: const Color(0xFFDC2626),
                                foregroundColor: Colors.white,
                              )
                            : null,
                        icon: c.dropConnecting
                            ? const SizedBox(
                                width: 16,
                                height: 16,
                                child: CircularProgressIndicator(strokeWidth: 2),
                              )
                            : Icon(
                                connected
                                    ? Icons.link_off_rounded
                                    : (c.mode == ControlMode.wifi && c.wifiTx.hasEndpoint
                                        ? Icons.wifi_rounded
                                        : Icons.bluetooth_connected),
                              ),
                        label: Text(
                          c.dropConnecting
                              ? '正在握手建立通道...'
                              : (connected
                                  ? '断开 ${c.dropChannelLabel} 互传'
                                  : (c.mode == ControlMode.wifi && c.wifiTx.hasEndpoint
                                      ? '开启 Wi-Fi WS 高速互传'
                                      : '开启 BLE 5.0 无线互传')),
                        ),
                      ),
                    ),
                    if (!connected && c.bleTx.connected && c.wifiTx.hasEndpoint) ...[
                      const SizedBox(width: 8),
                      FilledButton.tonalIcon(
                        onPressed: c.dropConnecting
                            ? null
                            : () => _onToggleDrop(
                                  preferredChannel: c.mode == ControlMode.wifi ? 'ble' : 'ws',
                                ),
                        icon: Icon(
                          c.mode == ControlMode.wifi ? Icons.bluetooth : Icons.wifi_rounded,
                          size: 18,
                        ),
                        label: Text(c.mode == ControlMode.wifi ? '用 BLE' : '用 Wi-Fi'),
                      ),
                    ],
                  ],
                ),
                if (c.dropBusy) ...[
                  const SizedBox(height: 12),
                  LinearProgressIndicator(value: c.dropProgress > 0 ? c.dropProgress : null),
                  const SizedBox(height: 4),
                  Text(
                    c.dropProgressText,
                    style: TextStyle(fontSize: 12, color: cs.primary),
                  ),
                ],
              ],
            ),
          ),
        ),
        const SizedBox(height: 12),

        // 发送区
        Card(
          child: Padding(
            padding: const EdgeInsets.all(14),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.stretch,
              children: [
                const Text('发送给对方', style: TextStyle(fontWeight: FontWeight.w700, fontSize: 15)),
                const SizedBox(height: 10),
                OutlinedButton.icon(
                  onPressed: (!connected || c.dropBusy) ? null : _onSendDropFile,
                  style: OutlinedButton.styleFrom(
                    padding: const EdgeInsets.symmetric(vertical: 14),
                  ),
                  icon: const Icon(Icons.upload_file_rounded),
                  label: const Text('选择手机文件 / 图片发送'),
                ),
                const SizedBox(height: 10),
                TextField(
                  controller: _textCtrl,
                  minLines: 2,
                  maxLines: 4,
                  decoration: const InputDecoration(
                    hintText: '输入或粘贴要发给目标机的文字 / 链接 / 命令...',
                  ),
                ),
                const SizedBox(height: 8),
                Align(
                  alignment: Alignment.centerRight,
                  child: FilledButton.tonalIcon(
                    onPressed: (!connected || c.dropBusy) ? null : _onSendDropText,
                    icon: const Icon(Icons.send_rounded, size: 17),
                    label: const Text('发送文字'),
                  ),
                ),
              ],
            ),
          ),
        ),
        const SizedBox(height: 12),

        // 记录列表
        Row(
          children: [
            Text(
              '接收与互传记录 (${c.dropItems.length})',
              style: const TextStyle(fontWeight: FontWeight.w700, fontSize: 15),
            ),
            const Spacer(),
            if (connected && c.dropItems.isNotEmpty)
              TextButton(
                onPressed: c.dropBusy
                    ? null
                    : () async {
                        try {
                          await c.clearDropItems();
                          _snack('已清空记录');
                        } catch (e) {
                          _snack('$e', isErr: true);
                        }
                      },
                child: const Text('清空'),
              ),
          ],
        ),
        const SizedBox(height: 6),
        if (c.dropItems.isEmpty)
          Card(
            child: Padding(
              padding: const EdgeInsets.all(24),
              child: Center(
                child: Text(
                  connected
                      ? '暂无互传记录。发个文件或文字试试，目标机网页会实时同步。'
                      : '开启上方 BLE 无线互传后，将自动同步目标机的文件与文字。',
                  textAlign: TextAlign.center,
                  style: TextStyle(fontSize: 13, color: cs.onSurface.withValues(alpha: 0.6)),
                ),
              ),
            ),
          )
        else
          ...c.dropItems.map((it) => _buildDropItemCard(c, cs, it)),
      ],
    );
  }

  Widget _buildDropItemCard(SgController c, ColorScheme cs, DropItem it) {
    final isIn = it.direction == 'in';
    final badgeText = isIn ? '来自 ${it.fromName}' : '发给 ${it.toName}';

    return Padding(
      padding: const EdgeInsets.only(bottom: 10),
      child: Card(
        child: Padding(
          padding: const EdgeInsets.all(12),
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.start,
            children: [
              Row(
                children: [
                  Container(
                    padding: const EdgeInsets.symmetric(horizontal: 8, vertical: 2),
                    decoration: BoxDecoration(
                      color: isIn
                          ? cs.primary.withValues(alpha: 0.16)
                          : cs.onSurface.withValues(alpha: 0.08),
                      borderRadius: BorderRadius.circular(999),
                    ),
                    child: Text(
                      '$badgeText · ${it.kind == "text" ? "文字" : "文件"}',
                      style: TextStyle(
                        fontSize: 11,
                        fontWeight: FontWeight.w700,
                        color: isIn ? cs.primary : cs.onSurface.withValues(alpha: 0.72),
                      ),
                    ),
                  ),
                  const Spacer(),
                  IconButton(
                    tooltip: '移除记录',
                    visualDensity: VisualDensity.compact,
                    onPressed: c.dropBusy
                        ? null
                        : () => c.deleteDropItem(it.id).catchError((_) {}),
                    icon: const Icon(Icons.close_rounded, size: 18),
                  ),
                ],
              ),
              const SizedBox(height: 6),
              if (it.kind == 'text') ...[
                SelectableText(it.text, style: const TextStyle(fontSize: 13.5)),
                const SizedBox(height: 8),
                FilledButton.tonalIcon(
                  onPressed: () async {
                    await Clipboard.setData(ClipboardData(text: it.text));
                    _snack('已复制到手机剪贴板');
                  },
                  icon: const Icon(Icons.copy_rounded, size: 16),
                  label: const Text('复制文字'),
                ),
              ] else ...[
                Text(
                  it.filename,
                  style: const TextStyle(fontWeight: FontWeight.w700, fontSize: 14),
                ),
                const SizedBox(height: 3),
                Text(
                  '${it.sizeText}${it.sha256.isNotEmpty ? " · SHA256:${it.sha256.substring(0, it.sha256.length >= 8 ? 8 : it.sha256.length)}" : ""}',
                  style: TextStyle(fontSize: 12, color: cs.onSurface.withValues(alpha: 0.65)),
                ),
                if (it.savedHint.isNotEmpty) ...[
                  const SizedBox(height: 2),
                  Text(
                    it.savedHint,
                    style: TextStyle(fontSize: 11.5, color: cs.onSurface.withValues(alpha: 0.6)),
                  ),
                ],
                const SizedBox(height: 8),
                FilledButton.icon(
                  onPressed: c.dropBusy ? null : () => _onDownloadDropFile(it),
                  icon: const Icon(Icons.download_rounded, size: 17),
                  label: Text(isIn ? '接收并保存到手机' : '下载副本'),
                ),
              ],
            ],
          ),
        ),
      ),
    );
  }

  Widget _buildMscView(SgController c, ColorScheme cs) {
    final st = c.status;
    final mountLabel = !st.mscMounted
        ? '未挂载（隐身）'
        : (st.mscWritable ? '已可写挂载给电脑' : '已只读挂载给电脑');
    final usedRatio = st.mscTotalKB > 0 ? (st.mscUsedKB / st.mscTotalKB).clamp(0.0, 1.0) : 0.0;

    return Column(
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: [
        Card(
          child: Padding(
            padding: const EdgeInsets.all(14),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                Row(
                  children: [
                    const Icon(Icons.usb_rounded, size: 20),
                    const SizedBox(width: 8),
                    const Expanded(
                      child: Text(
                        '4 MB 虚拟 U 盘（PSRAM FAT16）',
                        style: TextStyle(fontWeight: FontWeight.w700, fontSize: 15),
                      ),
                    ),
                    IconButton(
                      tooltip: '刷新 U 盘状态',
                      onPressed: c.canSendNow
                          ? () => c.refreshMscStatus().catchError((Object e) {
                                _snack('刷新失败: $e', isErr: true);
                              })
                          : null,
                      icon: const Icon(Icons.refresh_rounded, size: 20),
                    ),
                  ],
                ),
                const SizedBox(height: 4),
                Text(
                  '目标机零脚本免驱识别，兼容 Windows / Linux / macOS；断电或点「一键即焚」彻底清零。',
                  style: TextStyle(fontSize: 12, color: cs.onSurface.withValues(alpha: 0.68)),
                ),
                const SizedBox(height: 10),
                Row(
                  mainAxisAlignment: MainAxisAlignment.spaceBetween,
                  children: [
                    Text('状态：$mountLabel', style: const TextStyle(fontSize: 13, fontWeight: FontWeight.w600)),
                    Text('${st.mscUsedKB} / ${st.mscTotalKB} KB', style: const TextStyle(fontSize: 12)),
                  ],
                ),
                const SizedBox(height: 6),
                LinearProgressIndicator(value: usedRatio),
                const SizedBox(height: 12),
                Wrap(
                  spacing: 8,
                  runSpacing: 8,
                  children: [
                    FilledButton.tonalIcon(
                      onPressed: (!c.canSendNow || _mscBusy)
                          ? null
                          : () => c
                              .mountMsc(writable: false)
                              .then((_) => _snack('已只读挂载给目标电脑'))
                              .catchError((Object e) => _snack('$e', isErr: true)),
                      icon: const Icon(Icons.lock_outline_rounded, size: 17),
                      label: const Text('只读挂载'),
                    ),
                    FilledButton.tonalIcon(
                      onPressed: (!c.canSendNow || _mscBusy)
                          ? null
                          : () => c
                              .mountMsc(writable: true)
                              .then((_) => _snack('已可写挂载给目标电脑（电脑可拷文件进来）'))
                              .catchError((Object e) => _snack('$e', isErr: true)),
                      icon: const Icon(Icons.edit_outlined, size: 17),
                      label: const Text('可写挂载'),
                    ),
                    OutlinedButton.icon(
                      onPressed: (!c.canSendNow || _mscBusy)
                          ? null
                          : () => c
                              .ejectMsc()
                              .then((_) => _snack('已弹出虚拟 U 盘'))
                              .catchError((Object e) => _snack('$e', isErr: true)),
                      icon: const Icon(Icons.eject_rounded, size: 17),
                      label: const Text('弹出'),
                    ),
                    OutlinedButton.icon(
                      style: OutlinedButton.styleFrom(foregroundColor: const Color(0xFFEF4444)),
                      onPressed: (!c.canSendNow || _mscBusy)
                          ? null
                          : () => c
                              .wipeMsc()
                              .then((_) => _snack('已弹出并清零 4 MB 内存盘'))
                              .catchError((Object e) => _snack('$e', isErr: true)),
                      icon: const Icon(Icons.local_fire_department_outlined, size: 17),
                      label: const Text('一键即焚'),
                    ),
                  ],
                ),
                const SizedBox(height: 12),
                FilledButton.icon(
                  onPressed: (!c.canSendNow || _mscBusy) ? null : _onUploadMsc,
                  icon: const Icon(Icons.upload_rounded),
                  label: Text(
                    c.wifiTx.hasEndpoint
                        ? '上传文件到 U 盘（Wi-Fi 最高 ~3.9 MB）'
                        : '上传小文件到 U 盘（BLE 模式 ≤ 300 KB）',
                  ),
                ),
                if (_mscBusy) ...[
                  const SizedBox(height: 10),
                  LinearProgressIndicator(value: _mscProgress > 0 ? _mscProgress : null),
                  const SizedBox(height: 4),
                  Text(_mscStatusMsg, style: TextStyle(fontSize: 12, color: cs.primary)),
                ],
              ],
            ),
          ),
        ),
        const SizedBox(height: 12),
        Text(
          '虚拟 U 盘文件列表 (${c.mscFiles.length})',
          style: const TextStyle(fontWeight: FontWeight.w700, fontSize: 15),
        ),
        const SizedBox(height: 6),
        if (c.mscFiles.isEmpty)
          Card(
            child: Padding(
              padding: const EdgeInsets.all(20),
              child: Center(
                child: Text(
                  'U 盘为空。可点上方上传写入，或「可写挂载」让目标电脑拖入文件后再点右上角刷新。',
                  textAlign: TextAlign.center,
                  style: TextStyle(fontSize: 13, color: cs.onSurface.withValues(alpha: 0.6)),
                ),
              ),
            ),
          )
        else
          ...c.mscFiles.map(
            (f) => Padding(
              padding: const EdgeInsets.only(bottom: 8),
              child: Card(
                child: ListTile(
                  leading: const Icon(Icons.insert_drive_file_outlined),
                  title: Text(f.name, style: const TextStyle(fontWeight: FontWeight.w600)),
                  subtitle: Text(SgCodec.formatBytes(f.size)),
                  trailing: Row(
                    mainAxisSize: MainAxisSize.min,
                    children: [
                      IconButton(
                        tooltip: '下载到手机 (Download/SG-Drop)',
                        onPressed: _mscBusy ? null : () => _onDownloadMsc(f),
                        icon: const Icon(Icons.download_rounded),
                      ),
                      IconButton(
                        tooltip: '删除',
                        onPressed: _mscBusy
                            ? null
                            : () => c
                                .deleteMscFile(f.name)
                                .then((_) => _snack('已删除 ${f.name}'))
                                .catchError((Object e) => _snack('$e', isErr: true)),
                        icon: const Icon(Icons.delete_outline_rounded),
                      ),
                    ],
                  ),
                ),
              ),
            ),
          ),
      ],
    );
  }
}
