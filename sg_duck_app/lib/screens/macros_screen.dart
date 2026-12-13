import 'package:flutter/material.dart';
import '../models/sg_models.dart';
import '../services/sg_controller.dart';

class MacrosScreen extends StatefulWidget {
  final SgController ctrl;
  const MacrosScreen({super.key, required this.ctrl});

  @override
  State<MacrosScreen> createState() => _MacrosScreenState();
}

class _MacrosScreenState extends State<MacrosScreen> {
  final TextEditingController _customComboCtrl = TextEditingController();

  @override
  void dispose() {
    _customComboCtrl.dispose();
    super.dispose();
  }

  void _openMacroEditor({MacroItem? existing}) {
    final nameCtrl = TextEditingController(text: existing?.name ?? '');
    final descCtrl = TextEditingController(text: existing?.desc ?? '');
    final contentCtrl = TextEditingController(text: existing?.content ?? '');
    String kind = existing?.kind ?? 'macro';

    showModalBottomSheet(
      context: context,
      isScrollControlled: true,
      showDragHandle: true,
      builder: (ctx) {
        return StatefulBuilder(
          builder: (ctx, setModalState) {
            return Padding(
              padding: EdgeInsets.only(
                left: 16,
                right: 16,
                top: 8,
                bottom: MediaQuery.of(ctx).viewInsets.bottom + 20,
              ),
              child: SingleChildScrollView(
                child: Column(
                  mainAxisSize: MainAxisSize.min,
                  crossAxisAlignment: CrossAxisAlignment.stretch,
                  children: [
                    Text(
                      existing == null ? '新建快捷宏' : '编辑宏: ${existing.name}',
                      style: const TextStyle(fontSize: 17, fontWeight: FontWeight.w800),
                    ),
                    const SizedBox(height: 12),
                    TextField(
                      controller: nameCtrl,
                      decoration: const InputDecoration(labelText: '宏名称（如：打开终端）'),
                    ),
                    const SizedBox(height: 10),
                    DropdownButtonFormField<String>(
                      value: kind,
                      decoration: const InputDecoration(labelText: '类型'),
                      items: const [
                        DropdownMenuItem(value: 'macro', child: Text('DuckyScript 宏脚本')),
                        DropdownMenuItem(value: 'key', child: Text('单次组合键')),
                        DropdownMenuItem(value: 'text', child: Text('纯文本片段')),
                      ],
                      onChanged: (v) {
                        if (v != null) setModalState(() => kind = v);
                      },
                    ),
                    const SizedBox(height: 10),
                    TextField(
                      controller: descCtrl,
                      decoration: const InputDecoration(labelText: '备注说明（可选）'),
                    ),
                    const SizedBox(height: 10),
                    TextField(
                      controller: contentCtrl,
                      maxLines: 6,
                      style: const TextStyle(fontFamily: 'monospace', fontSize: 13),
                      decoration: const InputDecoration(
                        labelText: '脚本 / 组合键内容',
                        hintText: 'KEY WIN+R\nDELAY 400\nSTRINGLN powershell',
                      ),
                    ),
                    const SizedBox(height: 6),
                    Text(
                      '支持: KEY WIN+R · DELAY 500 · STRING / STRINGLN · MOUSE CLICK/MOVE/SCROLL · REM',
                      style: TextStyle(
                        fontSize: 11,
                        color: Theme.of(ctx).colorScheme.onSurface.withValues(alpha: 0.62),
                      ),
                    ),
                    const SizedBox(height: 14),
                    FilledButton.icon(
                      onPressed: () async {
                        final n = nameCtrl.text.trim();
                        final body = contentCtrl.text;
                        if (n.isEmpty || body.trim().isEmpty) return;
                        final item = MacroItem(
                          id: existing?.id ?? 'm_${DateTime.now().millisecondsSinceEpoch.toRadixString(36)}',
                          name: n,
                          kind: kind,
                          desc: descCtrl.text.trim(),
                          content: body,
                        );
                        Navigator.pop(ctx);
                        try {
                          await widget.ctrl.upsertMacro(item);
                        } catch (e) {
                          if (mounted) {
                            ScaffoldMessenger.of(context).showSnackBar(
                              SnackBar(content: Text('同步到开发板失败: $e')),
                            );
                          }
                        }
                      },
                      icon: const Icon(Icons.save_outlined),
                      label: const Text('保存并同步到板载 LittleFS'),
                    ),
                  ],
                ),
              ),
            );
          },
        );
      },
    );
  }

  @override
  Widget build(BuildContext context) {
    final c = widget.ctrl;
    final cs = Theme.of(context).colorScheme;

    const shortcuts = [
      ('Win+L 锁屏', 'WIN+L'),
      ('Win+D 桌面', 'WIN+D'),
      ('Win+R 运行', 'WIN+R'),
      ('任务管理器', 'CTRL+SHIFT+ESC'),
      ('Alt+Tab', 'ALT+TAB'),
      ('Ctrl+C', 'CTRL+C'),
      ('Ctrl+V', 'CTRL+V'),
      ('Ctrl+A', 'CTRL+A'),
      ('Ctrl+S', 'CTRL+S'),
      ('F5 刷新', 'F5'),
      ('Enter', 'ENTER'),
      ('Esc', 'ESC'),
    ];

    const kindMap = {'macro': '宏脚本', 'key': '组合键', 'text': '文本'};

    return Scaffold(
      backgroundColor: Colors.transparent,
      floatingActionButton: FloatingActionButton.extended(
        onPressed: () => _openMacroEditor(),
        icon: const Icon(Icons.add),
        label: const Text('新建宏'),
      ),
      body: ListView(
        padding: const EdgeInsets.fromLTRB(12, 12, 12, 88),
        children: [
          Card(
            child: Padding(
              padding: const EdgeInsets.all(14),
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: [
                  const Text('常用组合键速发（无倒计时）', style: TextStyle(fontWeight: FontWeight.w700)),
                  const SizedBox(height: 10),
                  Wrap(
                    spacing: 6,
                    runSpacing: 6,
                    children: shortcuts.map((s) {
                      return ActionChip(
                        label: Text(s.$1, style: const TextStyle(fontSize: 12)),
                        onPressed: c.canSendNow ? () => c.sendKeyCombo(s.$2) : null,
                      );
                    }).toList(),
                  ),
                  const SizedBox(height: 10),
                  Row(
                    children: [
                      Expanded(
                        child: TextField(
                          controller: _customComboCtrl,
                          decoration: const InputDecoration(hintText: '自定义组合键，如 CTRL+ALT+DEL'),
                        ),
                      ),
                      const SizedBox(width: 8),
                      FilledButton.tonal(
                        onPressed: c.canSendNow
                            ? () {
                                final v = _customComboCtrl.text.trim();
                                if (v.isNotEmpty) c.sendKeyCombo(v);
                              }
                            : null,
                        child: const Text('发送'),
                      ),
                    ],
                  ),
                ],
              ),
            ),
          ),
          const SizedBox(height: 12),

          Row(
            mainAxisAlignment: MainAxisAlignment.spaceBetween,
            children: [
              const Text('板载快捷宏库 (LittleFS)', style: TextStyle(fontSize: 15, fontWeight: FontWeight.w800)),
              TextButton.icon(
                onPressed: c.canSendNow ? () => c.loadMacros() : null,
                icon: const Icon(Icons.refresh, size: 17),
                label: const Text('从板子刷新'),
              ),
            ],
          ),
          const SizedBox(height: 6),

          if (c.macros.isEmpty)
            Card(
              child: Padding(
                padding: const EdgeInsets.all(24),
                child: Center(
                  child: Text(
                    c.canSendNow ? '板载宏库为空，点击右下角「新建宏」添加' : '连接开发板后将自动同步 LittleFS 宏库',
                    style: TextStyle(color: cs.onSurface.withValues(alpha: 0.6)),
                  ),
                ),
              ),
            )
          else
            ...c.macros.asMap().entries.map((entry) {
              final i = entry.key;
              final m = entry.value;
              return Padding(
                padding: const EdgeInsets.only(bottom: 10),
                child: Card(
                  child: Padding(
                    padding: const EdgeInsets.all(14),
                    child: Column(
                      crossAxisAlignment: CrossAxisAlignment.start,
                      children: [
                        Row(
                          children: [
                            Expanded(
                              child: Text(
                                m.name,
                                style: const TextStyle(fontSize: 15, fontWeight: FontWeight.w700),
                              ),
                            ),
                            Container(
                              padding: const EdgeInsets.symmetric(horizontal: 8, vertical: 3),
                              decoration: BoxDecoration(
                                color: cs.primary.withValues(alpha: 0.14),
                                borderRadius: BorderRadius.circular(8),
                              ),
                              child: Text(
                                kindMap[m.kind] ?? m.kind,
                                style: TextStyle(fontSize: 11, fontWeight: FontWeight.w700, color: cs.primary),
                              ),
                            ),
                          ],
                        ),
                        if (m.desc.isNotEmpty) ...[
                          const SizedBox(height: 4),
                          Text(m.desc, style: TextStyle(fontSize: 12, color: cs.onSurface.withValues(alpha: 0.68))),
                        ],
                        const SizedBox(height: 8),
                        Container(
                          width: double.infinity,
                          padding: const EdgeInsets.all(10),
                          decoration: BoxDecoration(
                            color: Colors.black.withValues(alpha: 0.24),
                            borderRadius: BorderRadius.circular(10),
                          ),
                          child: Text(
                            m.content,
                            maxLines: 4,
                            overflow: TextOverflow.ellipsis,
                            style: const TextStyle(fontFamily: 'monospace', fontSize: 12),
                          ),
                        ),
                        const SizedBox(height: 10),
                        Row(
                          children: [
                            FilledButton.icon(
                              onPressed: c.canSendNow ? () => c.runMacro(m) : null,
                              icon: const Icon(Icons.play_arrow_rounded, size: 18),
                              label: const Text('执行'),
                            ),
                            const SizedBox(width: 8),
                            OutlinedButton(
                              onPressed: () => _openMacroEditor(existing: m),
                              child: const Text('编辑'),
                            ),
                            const Spacer(),
                            IconButton(
                              tooltip: '删除',
                              onPressed: () => c.deleteMacro(i),
                              icon: const Icon(Icons.delete_outline, color: Color(0xFFEF4444)),
                            ),
                          ],
                        ),
                      ],
                    ),
                  ),
                ),
              );
            }),
        ],
      ),
    );
  }
}
