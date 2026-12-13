import 'package:flutter/material.dart';
import '../services/sg_controller.dart';

class LiveScreen extends StatefulWidget {
  final SgController ctrl;
  const LiveScreen({super.key, required this.ctrl});

  @override
  State<LiveScreen> createState() => _LiveScreenState();
}

class _LiveScreenState extends State<LiveScreen> {
  final TextEditingController _quickTextCtrl = TextEditingController();
  bool _padActive = false;
  double _scrollAccum = 0;

  @override
  void dispose() {
    _quickTextCtrl.dispose();
    super.dispose();
  }

  Future<void> _sendQuickText() async {
    final txt = _quickTextCtrl.text;
    if (txt.isEmpty) return;
    try {
      await widget.ctrl.sendRawQuickText(txt);
      _quickTextCtrl.clear();
    } catch (e) {
      if (mounted) {
        ScaffoldMessenger.of(context).showSnackBar(SnackBar(content: Text('直发失败: $e')));
      }
    }
  }

  @override
  Widget build(BuildContext context) {
    final c = widget.ctrl;
    final cs = Theme.of(context).colorScheme;
    final isDark = Theme.of(context).brightness == Brightness.dark;

    const quickKeys = [
      ('Esc', 'ESC'),
      ('Tab', 'TAB'),
      ('⌫', 'BACKSPACE'),
      ('Enter', 'ENTER'),
      ('↑', 'UP'),
      ('↓', 'DOWN'),
      ('←', 'LEFT'),
      ('→', 'RIGHT'),
      ('Win+L', 'WIN+L'),
      ('Win+D', 'WIN+D'),
      ('Alt+Tab', 'ALT+TAB'),
      ('Ctrl+C', 'CTRL+C'),
      ('Ctrl+V', 'CTRL+V'),
      ('F5', 'F5'),
      ('Del', 'DELETE'),
    ];

    return ListView(
      padding: const EdgeInsets.all(12),
      children: [
        // 灵敏度 & 震动栏
        Card(
          child: Padding(
            padding: const EdgeInsets.symmetric(horizontal: 14, vertical: 10),
            child: Row(
              children: [
                Text(
                  '灵敏度 ${c.padSensitivity.toStringAsFixed(1)}x',
                  style: const TextStyle(fontSize: 13, fontWeight: FontWeight.w600),
                ),
                Expanded(
                  child: Slider(
                    value: c.padSensitivity.clamp(0.6, 4.0),
                    min: 0.6,
                    max: 4.0,
                    divisions: 17,
                    onChanged: c.setPadSensitivity,
                  ),
                ),
                IconButton(
                  tooltip: c.hapticEnabled ? '触感震动已开' : '触感震动已关',
                  onPressed: () => c.setHapticEnabled(!c.hapticEnabled),
                  icon: Icon(
                    c.hapticEnabled ? Icons.vibration : Icons.smartphone,
                    color: c.hapticEnabled ? cs.primary : cs.onSurface.withValues(alpha: 0.45),
                  ),
                ),
              ],
            ),
          ),
        ),
        const SizedBox(height: 10),

        // 触控板 + 侧边滚轮条
        SizedBox(
          height: 290,
          child: Row(
            children: [
              Expanded(
                child: GestureDetector(
                  behavior: HitTestBehavior.opaque,
                  onTap: () => c.sendMouseAction('click', button: 'left'),
                  onDoubleTap: () => c.sendMouseAction('dblclick', button: 'left'),
                  onPanStart: (_) => setState(() => _padActive = true),
                  onPanUpdate: (details) {
                    c.queueMouseMove(
                      details.delta.dx * c.padSensitivity,
                      details.delta.dy * c.padSensitivity,
                    );
                  },
                  onPanEnd: (_) => setState(() => _padActive = false),
                  onPanCancel: () => setState(() => _padActive = false),
                  child: AnimatedContainer(
                    duration: const Duration(milliseconds: 120),
                    decoration: BoxDecoration(
                      borderRadius: BorderRadius.circular(18),
                      gradient: LinearGradient(
                        begin: Alignment.topLeft,
                        end: Alignment.bottomRight,
                        colors: isDark
                            ? [const Color(0xFF0E1B33), const Color(0xFF0A1224)]
                            : [const Color(0xFFEAF2FF), const Color(0xFFF6F9FF)],
                      ),
                      border: Border.all(
                        color: _padActive ? cs.primary : cs.primary.withValues(alpha: 0.32),
                        width: _padActive ? 2.0 : 1.2,
                      ),
                      boxShadow: _padActive
                          ? [BoxShadow(color: cs.primary.withValues(alpha: 0.22), blurRadius: 16)]
                          : null,
                    ),
                    child: Center(
                      child: Column(
                        mainAxisSize: MainAxisSize.min,
                        children: [
                          Icon(
                            Icons.mouse_outlined,
                            size: 36,
                            color: cs.primary.withValues(alpha: _padActive ? 0.95 : 0.55),
                          ),
                          const SizedBox(height: 10),
                          Text(
                            c.canSendNow ? '单指滑动控制鼠标' : '请先在「连接」页连上 SG-DUCK',
                            style: TextStyle(
                              fontSize: 15,
                              fontWeight: FontWeight.w700,
                              color: cs.onSurface.withValues(alpha: 0.88),
                            ),
                          ),
                          const SizedBox(height: 4),
                          Text(
                            '轻点 = 左键 · 双击 = 左键双击 · 35ms 自动合包',
                            style: TextStyle(
                              fontSize: 12,
                              color: cs.onSurface.withValues(alpha: 0.58),
                            ),
                          ),
                        ],
                      ),
                    ),
                  ),
                ),
              ),
              const SizedBox(width: 10),
              // 侧边滚轮条
              GestureDetector(
                behavior: HitTestBehavior.opaque,
                onVerticalDragStart: (_) => _scrollAccum = 0,
                onVerticalDragUpdate: (d) {
                  _scrollAccum += -d.delta.dy;
                  if (_scrollAccum.abs() >= 18) {
                    c.queueMouseMove(0, 0, wheel: _scrollAccum > 0 ? 1 : -1);
                    _scrollAccum = 0;
                  }
                },
                child: Container(
                  width: 52,
                  decoration: BoxDecoration(
                    borderRadius: BorderRadius.circular(16),
                    color: isDark ? const Color(0xFF101D36) : const Color(0xFFE9EFFA),
                    border: Border.all(color: cs.primary.withValues(alpha: 0.28)),
                  ),
                  child: Column(
                    mainAxisAlignment: MainAxisAlignment.spaceEvenly,
                    children: [
                      Icon(Icons.keyboard_arrow_up, color: cs.primary),
                      RotatedBox(
                        quarterTurns: 1,
                        child: Text(
                          '滚轮',
                          style: TextStyle(
                            fontSize: 12,
                            fontWeight: FontWeight.w700,
                            color: cs.onSurface.withValues(alpha: 0.75),
                          ),
                        ),
                      ),
                      Icon(Icons.keyboard_arrow_down, color: cs.primary),
                    ],
                  ),
                ),
              ),
            ],
          ),
        ),
        const SizedBox(height: 10),

        // 左键 / 双击 / 右键
        Row(
          children: [
            Expanded(
              child: FilledButton.tonal(
                onPressed: c.canSendNow ? () => c.sendMouseAction('click', button: 'left') : null,
                style: FilledButton.styleFrom(padding: const EdgeInsets.symmetric(vertical: 14)),
                child: const Text('左键', style: TextStyle(fontWeight: FontWeight.w700)),
              ),
            ),
            const SizedBox(width: 8),
            Expanded(
              child: FilledButton.tonal(
                onPressed: c.canSendNow ? () => c.sendMouseAction('dblclick', button: 'left') : null,
                style: FilledButton.styleFrom(padding: const EdgeInsets.symmetric(vertical: 14)),
                child: const Text('双击', style: TextStyle(fontWeight: FontWeight.w700)),
              ),
            ),
            const SizedBox(width: 8),
            Expanded(
              child: FilledButton.tonal(
                onPressed: c.canSendNow ? () => c.sendMouseAction('click', button: 'right') : null,
                style: FilledButton.styleFrom(padding: const EdgeInsets.symmetric(vertical: 14)),
                child: const Text('右键', style: TextStyle(fontWeight: FontWeight.w700)),
              ),
            ),
          ],
        ),
        const SizedBox(height: 12),

        // 短句实时直发
        Card(
          child: Padding(
            padding: const EdgeInsets.all(14),
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                const Text('实时键盘直发（无倒计时）', style: TextStyle(fontWeight: FontWeight.w700)),
                const SizedBox(height: 8),
                Row(
                  children: [
                    Expanded(
                      child: TextField(
                        controller: _quickTextCtrl,
                        textInputAction: TextInputAction.send,
                        onSubmitted: (_) => _sendQuickText(),
                        decoration: const InputDecoration(hintText: '输入 ASCII 短文本回车直达目标机...'),
                      ),
                    ),
                    const SizedBox(width: 8),
                    FilledButton(
                      onPressed: c.canSendNow ? _sendQuickText : null,
                      child: const Text('直发'),
                    ),
                  ],
                ),
                const SizedBox(height: 12),
                Wrap(
                  spacing: 6,
                  runSpacing: 6,
                  children: quickKeys.map((pair) {
                    return ActionChip(
                      label: Text(pair.$1, style: const TextStyle(fontSize: 12)),
                      onPressed: c.canSendNow ? () => c.sendKeyCombo(pair.$2) : null,
                    );
                  }).toList(),
                ),
              ],
            ),
          ),
        ),
      ],
    );
  }
}
