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

  // 原始多指指针状态（零死区、零手势竞技场冲突）
  final Map<int, Offset> _padPointers = {};
  DateTime? _padDownAt;
  double _padTravel = 0;
  int _padMaxPointers = 0;
  double _twoFingerScrollAcc = 0;

  // 右侧滚轮条原始指针状态
  int? _scrollPointerId;
  double _scrollLastY = 0;
  double _scrollAcc = 0;

  bool get _padActive => _padPointers.isNotEmpty;
  bool get _scrollActive => _scrollPointerId != null;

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

  void _onPadPointerDown(PointerDownEvent e) {
    final wasEmpty = _padPointers.isEmpty;
    _padPointers[e.pointer] = e.localPosition;
    if (wasEmpty) {
      _padDownAt = DateTime.now();
      _padTravel = 0;
      _padMaxPointers = 1;
      _twoFingerScrollAcc = 0;
    } else if (_padPointers.length > _padMaxPointers) {
      _padMaxPointers = _padPointers.length;
    }
    setState(() {});
  }

  void _onPadPointerMove(PointerMoveEvent e) {
    final prev = _padPointers[e.pointer];
    if (prev == null) return;
    final delta = e.localPosition - prev;
    _padPointers[e.pointer] = e.localPosition;
    _padTravel += delta.distance;

    final c = widget.ctrl;
    if (_padPointers.length == 1 && _padMaxPointers == 1) {
      // 单指零延迟即刻跟手移动
      c.queueMouseMove(delta.dx * c.padSensitivity, delta.dy * c.padSensitivity);
    } else if (_padPointers.length >= 2) {
      // 双指上下滑动直接触发滚轮
      _twoFingerScrollAcc += -delta.dy;
      if (_twoFingerScrollAcc.abs() >= 20) {
        c.queueMouseMove(0, 0, wheel: _twoFingerScrollAcc > 0 ? 1 : -1);
        _twoFingerScrollAcc = 0;
      }
    }
  }

  void _onPadPointerEnd(int pointerId) {
    _padPointers.remove(pointerId);
    if (_padPointers.isEmpty) {
      final elapsedMs = _padDownAt != null
          ? DateTime.now().difference(_padDownAt!).inMilliseconds
          : 9999;
      if (_padTravel < 12 && elapsedMs < 280) {
        if (_padMaxPointers >= 2) {
          widget.ctrl.sendMouseAction('click', button: 'right');
        } else {
          widget.ctrl.sendMouseAction('click', button: 'left');
        }
      }
      _padDownAt = null;
      _padTravel = 0;
      _padMaxPointers = 0;
      _twoFingerScrollAcc = 0;
    }
    setState(() {});
  }

  void _onScrollPointerDown(PointerDownEvent e) {
    _scrollPointerId = e.pointer;
    _scrollLastY = e.localPosition.dy;
    _scrollAcc = 0;
    setState(() {});
  }

  void _onScrollPointerMove(PointerMoveEvent e) {
    if (e.pointer != _scrollPointerId) return;
    final dy = _scrollLastY - e.localPosition.dy;
    _scrollLastY = e.localPosition.dy;
    _scrollAcc += dy;
    if (_scrollAcc.abs() >= 14) {
      widget.ctrl.queueMouseMove(0, 0, wheel: _scrollAcc > 0 ? 1 : -1);
      _scrollAcc = 0;
    }
  }

  void _onScrollPointerEnd(int pointerId) {
    if (pointerId == _scrollPointerId) {
      _scrollPointerId = null;
      _scrollAcc = 0;
      setState(() {});
    }
  }

  @override
  Widget build(BuildContext context) {
    final c = widget.ctrl;
    final cs = Theme.of(context).colorScheme;
    final isDark = Theme.of(context).brightness == Brightness.dark;
    final keyboardOpen = MediaQuery.of(context).viewInsets.bottom > 80;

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

    // 固定非滚动 Column 布局：触控板永远不会被外层 ListView 抢走纵向手势！
    return Padding(
      padding: const EdgeInsets.fromLTRB(12, 10, 12, 10),
      child: Column(
        children: [
          // 顶部紧凑灵敏度 + 震动条
          Card(
            child: Padding(
              padding: const EdgeInsets.symmetric(horizontal: 12, vertical: 4),
              child: Row(
                children: [
                  Text(
                    '灵敏度 ${c.padSensitivity.toStringAsFixed(1)}x',
                    style: const TextStyle(fontSize: 12, fontWeight: FontWeight.w700),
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
                    visualDensity: VisualDensity.compact,
                    tooltip: c.hapticEnabled ? '触感震动已开' : '触感震动已关',
                    onPressed: () => c.setHapticEnabled(!c.hapticEnabled),
                    icon: Icon(
                      c.hapticEnabled ? Icons.vibration : Icons.smartphone,
                      size: 20,
                      color: c.hapticEnabled ? cs.primary : cs.onSurface.withValues(alpha: 0.45),
                    ),
                  ),
                ],
              ),
            ),
          ),
          const SizedBox(height: 8),

          // 触控板 + 侧边滚轮条（Expanded 占满主体空间，原生 Listener 零延迟直接响应）
          Expanded(
            child: Row(
              children: [
                Expanded(
                  child: Listener(
                    behavior: HitTestBehavior.opaque,
                    onPointerDown: _onPadPointerDown,
                    onPointerMove: _onPadPointerMove,
                    onPointerUp: (e) => _onPadPointerEnd(e.pointer),
                    onPointerCancel: (e) => _onPadPointerEnd(e.pointer),
                    child: AnimatedContainer(
                      duration: const Duration(milliseconds: 100),
                      decoration: BoxDecoration(
                        borderRadius: BorderRadius.circular(20),
                        gradient: LinearGradient(
                          begin: Alignment.topLeft,
                          end: Alignment.bottomRight,
                          colors: isDark
                              ? [const Color(0xFF0E1B35), const Color(0xFF081022)]
                              : [const Color(0xFFEAF2FF), const Color(0xFFF6F9FF)],
                        ),
                        border: Border.all(
                          color: _padActive ? cs.primary : cs.primary.withValues(alpha: 0.34),
                          width: _padActive ? 2.2 : 1.2,
                        ),
                        boxShadow: _padActive
                            ? [BoxShadow(color: cs.primary.withValues(alpha: 0.25), blurRadius: 18)]
                            : null,
                      ),
                      child: Center(
                        child: Padding(
                          padding: const EdgeInsets.symmetric(horizontal: 16),
                          child: Column(
                            mainAxisSize: MainAxisSize.min,
                            children: [
                              Icon(
                                _padPointers.length >= 2
                                    ? Icons.swap_vert_rounded
                                    : Icons.mouse_outlined,
                                size: keyboardOpen ? 24 : 38,
                                color: cs.primary.withValues(alpha: _padActive ? 1.0 : 0.6),
                              ),
                              if (!keyboardOpen) ...[
                                const SizedBox(height: 10),
                                Text(
                                  c.canSendNow
                                      ? (_padPointers.length >= 2
                                          ? '双指滚动中'
                                          : (_padActive ? '光标跟手中...' : '直接放上手指即可滑动光标'))
                                      : '请先在「连接」页连上 SG-DUCK',
                                  textAlign: TextAlign.center,
                                  style: TextStyle(
                                    fontSize: 15,
                                    fontWeight: FontWeight.w700,
                                    color: cs.onSurface.withValues(alpha: 0.9),
                                  ),
                                ),
                                const SizedBox(height: 6),
                                Text(
                                  '单指滑动=移动 · 轻点=左键 · 双指滑=滚轮 · 双指轻点=右键',
                                  textAlign: TextAlign.center,
                                  style: TextStyle(
                                    fontSize: 11,
                                    color: cs.onSurface.withValues(alpha: 0.58),
                                  ),
                                ),
                              ],
                            ],
                          ),
                        ),
                      ),
                    ),
                  ),
                ),
                const SizedBox(width: 8),
                // 右侧独立滚轮条（同样原生 Listener 零冲突）
                Listener(
                  behavior: HitTestBehavior.opaque,
                  onPointerDown: _onScrollPointerDown,
                  onPointerMove: _onScrollPointerMove,
                  onPointerUp: (e) => _onScrollPointerEnd(e.pointer),
                  onPointerCancel: (e) => _onScrollPointerEnd(e.pointer),
                  child: AnimatedContainer(
                    duration: const Duration(milliseconds: 100),
                    width: 52,
                    decoration: BoxDecoration(
                      borderRadius: BorderRadius.circular(18),
                      color: isDark ? const Color(0xFF101D36) : const Color(0xFFE9EFFA),
                      border: Border.all(
                        color: _scrollActive ? cs.primary : cs.primary.withValues(alpha: 0.28),
                        width: _scrollActive ? 2.0 : 1.2,
                      ),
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
                              color: cs.onSurface.withValues(alpha: 0.78),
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
          const SizedBox(height: 8),

          // 左键 / 双击 / 右键
          Row(
            children: [
              Expanded(
                child: FilledButton.tonal(
                  onPressed: c.canSendNow ? () => c.sendMouseAction('click', button: 'left') : null,
                  style: FilledButton.styleFrom(padding: const EdgeInsets.symmetric(vertical: 12)),
                  child: const Text('左键', style: TextStyle(fontWeight: FontWeight.w700)),
                ),
              ),
              const SizedBox(width: 8),
              Expanded(
                child: FilledButton.tonal(
                  onPressed: c.canSendNow ? () => c.sendMouseAction('dblclick', button: 'left') : null,
                  style: FilledButton.styleFrom(padding: const EdgeInsets.symmetric(vertical: 12)),
                  child: const Text('双击', style: TextStyle(fontWeight: FontWeight.w700)),
                ),
              ),
              const SizedBox(width: 8),
              Expanded(
                child: FilledButton.tonal(
                  onPressed: c.canSendNow ? () => c.sendMouseAction('click', button: 'right') : null,
                  style: FilledButton.styleFrom(padding: const EdgeInsets.symmetric(vertical: 12)),
                  child: const Text('右键', style: TextStyle(fontWeight: FontWeight.w700)),
                ),
              ),
            ],
          ),
          const SizedBox(height: 8),

          // 底部紧凑实时直发 + 横向滑动快捷键栏
          Card(
            child: Padding(
              padding: const EdgeInsets.fromLTRB(10, 8, 10, 8),
              child: Column(
                mainAxisSize: MainAxisSize.min,
                children: [
                  Row(
                    children: [
                      Expanded(
                        child: TextField(
                          controller: _quickTextCtrl,
                          textInputAction: TextInputAction.send,
                          onSubmitted: (_) => _sendQuickText(),
                          decoration: const InputDecoration(
                            hintText: '实时键盘直发（回车直达目标机）...',
                            contentPadding: EdgeInsets.symmetric(horizontal: 10, vertical: 8),
                          ),
                        ),
                      ),
                      const SizedBox(width: 8),
                      FilledButton(
                        onPressed: c.canSendNow ? _sendQuickText : null,
                        style: FilledButton.styleFrom(
                          padding: const EdgeInsets.symmetric(horizontal: 14, vertical: 10),
                        ),
                        child: const Text('直发'),
                      ),
                    ],
                  ),
                  const SizedBox(height: 8),
                  SizedBox(
                    height: 36,
                    child: ListView.separated(
                      scrollDirection: Axis.horizontal,
                      itemCount: quickKeys.length,
                      separatorBuilder: (_, __) => const SizedBox(width: 6),
                      itemBuilder: (_, idx) {
                        final pair = quickKeys[idx];
                        return ActionChip(
                          visualDensity: VisualDensity.compact,
                          label: Text(pair.$1, style: const TextStyle(fontSize: 12)),
                          onPressed: c.canSendNow ? () => c.sendKeyCombo(pair.$2) : null,
                        );
                      },
                    ),
                  ),
                ],
              ),
            ),
          ),
        ],
      ),
    );
  }
}
