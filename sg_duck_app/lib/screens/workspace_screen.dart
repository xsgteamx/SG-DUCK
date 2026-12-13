import 'dart:io';
import 'package:file_picker/file_picker.dart';
import 'package:flutter/material.dart';
import '../models/sg_models.dart';
import '../services/sg_controller.dart';

class WorkspaceScreen extends StatefulWidget {
  final SgController ctrl;
  const WorkspaceScreen({super.key, required this.ctrl});

  @override
  State<WorkspaceScreen> createState() => _WorkspaceScreenState();
}

class _WorkspaceScreenState extends State<WorkspaceScreen> {
  late final TextEditingController _textCtrl;
  late final TextEditingController _targetFileCtrl;

  @override
  void initState() {
    super.initState();
    _textCtrl = TextEditingController(text: widget.ctrl.draftText);
    _targetFileCtrl = TextEditingController(text: widget.ctrl.b64TargetFile);
    widget.ctrl.addListener(_syncExternalChanges);
  }

  void _syncExternalChanges() {
    if (_textCtrl.text != widget.ctrl.draftText) {
      _textCtrl.value = TextEditingValue(
        text: widget.ctrl.draftText,
        selection: TextSelection.collapsed(offset: widget.ctrl.draftText.length),
      );
    }
    if (_targetFileCtrl.text != widget.ctrl.b64TargetFile) {
      _targetFileCtrl.text = widget.ctrl.b64TargetFile;
    }
  }

  @override
  void dispose() {
    widget.ctrl.removeListener(_syncExternalChanges);
    _textCtrl.dispose();
    _targetFileCtrl.dispose();
    super.dispose();
  }

  Future<void> _pickFileForBase64() async {
    final result = await FilePicker.platform.pickFiles(withData: true);
    if (result == null || result.files.isEmpty) return;
    final picked = result.files.first;
    final bytes = picked.bytes ??
        (picked.path != null ? await File(picked.path!).readAsBytes() : null);
    if (bytes == null) return;
    widget.ctrl.loadLocalFileForBase64(picked.name, bytes);
  }

  void _showPreviewDialog() {
    final out = widget.ctrl.getProcessedPayload();
    final preview = out.length > 4000
        ? '${out.substring(0, 4000)}\n... (共 ${out.length} 字符，已截断预览)'
        : (out.isEmpty ? '(空)' : out);
    showDialog(
      context: context,
      builder: (_) => AlertDialog(
        title: const Text('实际发送内容预览'),
        content: SingleChildScrollView(
          child: SelectableText(
            preview,
            style: const TextStyle(fontFamily: 'monospace', fontSize: 12),
          ),
        ),
        actions: [
          TextButton(onPressed: () => Navigator.pop(context), child: const Text('关闭')),
        ],
      ),
    );
  }

  @override
  Widget build(BuildContext context) {
    final c = widget.ctrl;
    final cs = Theme.of(context).colorScheme;
    final estSec = c.draftText.isEmpty
        ? 0
        : SgCodec.estimateTypingSeconds(c.draftText.length, c.typingConfig);

    return ListView(
      padding: const EdgeInsets.all(12),
      children: [
        if (c.alertLevel != null) ...[
          _AlertBanner(
            level: c.alertLevel!,
            title: c.alertTitle,
            text: c.alertText,
            progress: c.alertProgress,
          ),
          const SizedBox(height: 10),
        ],

        // 模式、中文、速度设置卡
        Card(
          child: Padding(
            padding: const EdgeInsets.all(14),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                Row(
                  children: [
                    Expanded(
                      child: DropdownButtonFormField<String>(
                        value: c.sendContentMode,
                        decoration: const InputDecoration(labelText: '发送模式'),
                        items: const [
                          DropdownMenuItem(value: 'text', child: Text('普通文本')),
                          DropdownMenuItem(value: 'base64', child: Text('Base64 / 文件')),
                        ],
                        onChanged: (v) {
                          if (v != null) c.setSendContentMode(v);
                        },
                      ),
                    ),
                    const SizedBox(width: 10),
                    Expanded(
                      child: DropdownButtonFormField<String>(
                        value: c.speedPresetKey,
                        decoration: const InputDecoration(labelText: '速度档位'),
                        items: SpeedPreset.all
                            .map((p) => DropdownMenuItem(value: p.key, child: Text(p.label)))
                            .toList(),
                        onChanged: (v) {
                          if (v != null) c.setSpeedPreset(v);
                        },
                      ),
                    ),
                  ],
                ),
                const SizedBox(height: 10),
                if (c.sendContentMode == 'text')
                  DropdownButtonFormField<String>(
                    value: c.chineseMode,
                    decoration: const InputDecoration(labelText: '中文处理'),
                    items: const [
                      DropdownMenuItem(value: 'unicode', child: Text('中文转 \\uXXXX (Unicode)')),
                      DropdownMenuItem(value: 'keep', child: Text('保留中文')),
                      DropdownMenuItem(value: 'skip', child: Text('跳过中文')),
                    ],
                    onChanged: (v) {
                      if (v != null) c.setChineseMode(v);
                    },
                  )
                else ...[
                  Row(
                    children: [
                      Expanded(
                        child: DropdownButtonFormField<String>(
                          value: c.b64DecodeTarget,
                          decoration: const InputDecoration(labelText: '目标机解码方式'),
                          items: const [
                            DropdownMenuItem(value: 'ps', child: Text('PowerShell 一键还原')),
                            DropdownMenuItem(value: 'bash', child: Text('Linux/macOS (bash)')),
                            DropdownMenuItem(value: 'transfer_txt', child: Text('TXT 格式 (SHA-256)')),
                            DropdownMenuItem(value: 'raw', child: Text('仅纯 Base64')),
                          ],
                          onChanged: (v) {
                            if (v != null) c.setB64Target(v);
                          },
                        ),
                      ),
                      const SizedBox(width: 10),
                      FilledButton.tonalIcon(
                        onPressed: _pickFileForBase64,
                        icon: const Icon(Icons.upload_file, size: 18),
                        label: const Text('选文件'),
                      ),
                    ],
                  ),
                  const SizedBox(height: 10),
                  Row(
                    children: [
                      Expanded(
                        child: TextField(
                          controller: _targetFileCtrl,
                          decoration: const InputDecoration(labelText: '目标文件名'),
                          onChanged: c.setB64TargetFile,
                        ),
                      ),
                      const SizedBox(width: 10),
                      FilterChip(
                        selected: c.b64AutoGzip,
                        label: const Text('gzip 压缩'),
                        onSelected: c.setB64AutoGzip,
                      ),
                    ],
                  ),
                  const SizedBox(height: 6),
                  Text(
                    c.b64InfoText,
                    style: TextStyle(fontSize: 12, color: cs.onSurface.withValues(alpha: 0.68)),
                  ),
                ],
              ],
            ),
          ),
        ),
        const SizedBox(height: 10),

        // 文本编辑与发送卡
        Card(
          child: Padding(
            padding: const EdgeInsets.all(14),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.stretch,
              children: [
                TextField(
                  controller: _textCtrl,
                  maxLines: 8,
                  minLines: 6,
                  style: const TextStyle(fontFamily: 'monospace', fontSize: 13),
                  decoration: const InputDecoration(
                    hintText: '在此粘贴文本、代码或 Base64，将通过 ESP32-S3 原生 USB 模拟键盘敲入目标机...',
                  ),
                  onChanged: (v) => c.updateDraftText(v),
                ),
                const SizedBox(height: 8),
                Row(
                  mainAxisAlignment: MainAxisAlignment.spaceBetween,
                  children: [
                    Text(
                      '${c.draftText.length} 字符${estSec > 0 ? " · 约 ${SgCodec.formatDuration(estSec)}" : ""}',
                      style: TextStyle(fontSize: 12, color: cs.onSurface.withValues(alpha: 0.68)),
                    ),
                    TextButton.icon(
                      onPressed: _showPreviewDialog,
                      icon: const Icon(Icons.visibility_outlined, size: 16),
                      label: const Text('预览输出'),
                    ),
                  ],
                ),
                const SizedBox(height: 8),
                Row(
                  children: [
                    Expanded(
                      flex: 2,
                      child: FilledButton.icon(
                        onPressed: (c.canSendNow && !c.isDeviceBusy) ? () => c.sendWorkbenchText() : null,
                        icon: const Icon(Icons.send_rounded, size: 18),
                        label: const Text('发送并开始倒计时', style: TextStyle(fontWeight: FontWeight.w700)),
                      ),
                    ),
                    const SizedBox(width: 8),
                    OutlinedButton(
                      onPressed: () => c.updateDraftText(''),
                      child: const Text('清空'),
                    ),
                  ],
                ),
              ],
            ),
          ),
        ),
        const SizedBox(height: 10),

        // 快速设备摘要条
        Card(
          child: Padding(
            padding: const EdgeInsets.all(14),
            child: Wrap(
              spacing: 12,
              runSpacing: 8,
              children: [
                _MiniStat('固件', c.status.firmware),
                _MiniStat('IP', c.status.ip.isNotEmpty ? c.status.ip : '未连 Wi-Fi'),
                _MiniStat('保活', c.status.keepAliveEnabled ? '运行中 (${c.status.keepAliveInterval}s)' : '关闭'),
                _MiniStat('V11 透传', c.status.bridgeActive ? '透传 ${c.status.bridgeBaud}' : '待机'),
              ],
            ),
          ),
        ),
      ],
    );
  }
}

class _MiniStat extends StatelessWidget {
  final String k;
  final String v;
  const _MiniStat(this.k, this.v);

  @override
  Widget build(BuildContext context) {
    final cs = Theme.of(context).colorScheme;
    return Container(
      padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 6),
      decoration: BoxDecoration(
        color: cs.primary.withValues(alpha: 0.08),
        borderRadius: BorderRadius.circular(10),
      ),
      child: Row(
        mainAxisSize: MainAxisSize.min,
        children: [
          Text('$k: ', style: TextStyle(fontSize: 11, color: cs.onSurface.withValues(alpha: 0.6))),
          Text(v, style: const TextStyle(fontSize: 12, fontWeight: FontWeight.w700)),
        ],
      ),
    );
  }
}

class _AlertBanner extends StatelessWidget {
  final String level;
  final String title;
  final String text;
  final double? progress;

  const _AlertBanner({
    required this.level,
    required this.title,
    required this.text,
    this.progress,
  });

  @override
  Widget build(BuildContext context) {
    final color = level == 'err'
        ? const Color(0xFFEF4444)
        : (level == 'warn' ? const Color(0xFFF59E0B) : const Color(0xFF10B981));
    return Container(
      padding: const EdgeInsets.all(12),
      decoration: BoxDecoration(
        color: color.withValues(alpha: 0.14),
        borderRadius: BorderRadius.circular(14),
        border: Border.all(color: color.withValues(alpha: 0.5)),
      ),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          Text(title, style: TextStyle(fontWeight: FontWeight.w800, color: color)),
          const SizedBox(height: 3),
          Text(text, style: const TextStyle(fontSize: 12)),
          if (progress != null) ...[
            const SizedBox(height: 8),
            ClipRRect(
              borderRadius: BorderRadius.circular(6),
              child: LinearProgressIndicator(
                value: progress!.clamp(0.0, 1.0),
                minHeight: 6,
                color: color,
                backgroundColor: color.withValues(alpha: 0.2),
              ),
            ),
          ],
        ],
      ),
    );
  }
}
