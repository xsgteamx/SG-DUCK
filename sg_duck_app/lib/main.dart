import 'package:flutter/material.dart';
import 'models/sg_models.dart';
import 'services/external_links.dart';
import 'services/sg_controller.dart';
import 'screens/workspace_screen.dart';
import 'screens/live_screen.dart';
import 'screens/drop_screen.dart';
import 'screens/macros_screen.dart';
import 'screens/network_screen.dart';
import 'screens/device_screen.dart';

void main() {
  WidgetsFlutterBinding.ensureInitialized();
  runApp(const SgDuckApp());
}

class SgDuckApp extends StatefulWidget {
  const SgDuckApp({super.key});

  @override
  State<SgDuckApp> createState() => _SgDuckAppState();
}

class _SgDuckAppState extends State<SgDuckApp> {
  final SgController _ctrl = SgController();

  @override
  void initState() {
    super.initState();
    _ctrl.init();
  }

  @override
  void dispose() {
    _ctrl.dispose();
    super.dispose();
  }

  ThemeData _buildDarkTheme() {
    const bg = Color(0xFF080D1A);
    const surface = Color(0xFF10192D);
    const cyan = Color(0xFF00E5FF);
    const blue = Color(0xFF2563EB);
    return ThemeData(
      useMaterial3: true,
      brightness: Brightness.dark,
      scaffoldBackgroundColor: bg,
      colorScheme: const ColorScheme.dark(
        primary: cyan,
        onPrimary: Color(0xFF04121F),
        secondary: blue,
        onSecondary: Colors.white,
        surface: surface,
        onSurface: Color(0xFFE6F0FF),
        error: Color(0xFFEF4444),
      ),
      cardTheme: CardTheme(
        color: surface,
        elevation: 0,
        margin: EdgeInsets.zero,
        shape: RoundedRectangleBorder(
          borderRadius: BorderRadius.circular(16),
          side: const BorderSide(color: Color(0xFF1E2E4A)),
        ),
      ),
      inputDecorationTheme: InputDecorationTheme(
        filled: true,
        fillColor: const Color(0xFF0A1222),
        isDense: true,
        contentPadding: const EdgeInsets.symmetric(horizontal: 12, vertical: 11),
        border: OutlineInputBorder(
          borderRadius: BorderRadius.circular(12),
          borderSide: const BorderSide(color: Color(0xFF243759)),
        ),
        enabledBorder: OutlineInputBorder(
          borderRadius: BorderRadius.circular(12),
          borderSide: const BorderSide(color: Color(0xFF243759)),
        ),
        focusedBorder: OutlineInputBorder(
          borderRadius: BorderRadius.circular(12),
          borderSide: const BorderSide(color: cyan, width: 1.5),
        ),
      ),
      appBarTheme: const AppBarTheme(
        backgroundColor: Color(0xFF0B1325),
        surfaceTintColor: Colors.transparent,
        elevation: 0,
      ),
      navigationBarTheme: NavigationBarThemeData(
        backgroundColor: const Color(0xFF0B1325),
        indicatorColor: cyan.withValues(alpha: 0.16),
        iconTheme: WidgetStateProperty.resolveWith((states) {
          final sel = states.contains(WidgetState.selected);
          return IconThemeData(color: sel ? cyan : const Color(0xFF7D92B3));
        }),
        labelTextStyle: WidgetStateProperty.resolveWith((states) {
          final sel = states.contains(WidgetState.selected);
          return TextStyle(
            fontSize: 11,
            fontWeight: sel ? FontWeight.w700 : FontWeight.w500,
            color: sel ? cyan : const Color(0xFF7D92B3),
          );
        }),
      ),
    );
  }

  ThemeData _buildLightTheme() {
    const blue = Color(0xFF2563EB);
    return ThemeData(
      useMaterial3: true,
      brightness: Brightness.light,
      scaffoldBackgroundColor: const Color(0xFFF3F6FC),
      colorScheme: ColorScheme.fromSeed(
        seedColor: blue,
        brightness: Brightness.light,
      ),
      cardTheme: CardTheme(
        color: Colors.white,
        elevation: 0,
        margin: EdgeInsets.zero,
        shape: RoundedRectangleBorder(
          borderRadius: BorderRadius.circular(16),
          side: const BorderSide(color: Color(0xFFDDE5F2)),
        ),
      ),
      inputDecorationTheme: InputDecorationTheme(
        filled: true,
        fillColor: const Color(0xFFF8FAFE),
        isDense: true,
        contentPadding: const EdgeInsets.symmetric(horizontal: 12, vertical: 11),
        border: OutlineInputBorder(
          borderRadius: BorderRadius.circular(12),
          borderSide: const BorderSide(color: Color(0xFFCBD5E1)),
        ),
      ),
    );
  }

  @override
  Widget build(BuildContext context) {
    return ListenableBuilder(
      listenable: _ctrl,
      builder: (context, _) {
        return MaterialApp(
          title: 'SG-DUCK',
          debugShowCheckedModeBanner: false,
          themeMode: _ctrl.themeMode,
          theme: _buildLightTheme(),
          darkTheme: _buildDarkTheme(),
          home: MainShell(ctrl: _ctrl),
        );
      },
    );
  }
}

class MainShell extends StatefulWidget {
  final SgController ctrl;
  const MainShell({super.key, required this.ctrl});

  @override
  State<MainShell> createState() => _MainShellState();
}

class _MainShellState extends State<MainShell> {
  int _tabIndex = 0;

  @override
  Widget build(BuildContext context) {
    final c = widget.ctrl;
    final cs = Theme.of(context).colorScheme;
    final connected = c.isCurrentConnected;
    final statusColor = c.isDeviceBusy
        ? const Color(0xFFA855F7)
        : (connected ? const Color(0xFF10B981) : const Color(0xFFF59E0B));
    final modeText = c.isRestoring
        ? '恢复连接中'
        : c.mode == ControlMode.ble
        ? (c.isBleConnected ? 'BLE 在线' : 'BLE 未连')
        : (c.wifiReachable ? 'Wi-Fi 在线' : (c.wifiIp.isEmpty ? '未填 IP' : 'Wi-Fi 待测'));

    final pages = [
      WorkspaceScreen(ctrl: c),
      LiveScreen(ctrl: c),
      DropScreen(ctrl: c),
      MacrosScreen(ctrl: c),
      NetworkScreen(ctrl: c),
      DeviceScreen(ctrl: c),
    ];

    return Scaffold(
      appBar: AppBar(
        titleSpacing: 12,
        title: Row(
          children: [
            ClipRRect(
              borderRadius: BorderRadius.circular(8),
              child: Image.asset(
                'assets/icon/sg_duck_icon.png',
                width: 32,
                height: 32,
                fit: BoxFit.cover,
              ),
            ),
            const SizedBox(width: 10),
            Expanded(
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: [
                  const Text(
                    'SG-DUCK',
                    style: TextStyle(fontSize: 16, fontWeight: FontWeight.w800, letterSpacing: 0.4),
                  ),
                  Row(
                    children: [
                      Container(
                        width: 7,
                        height: 7,
                        decoration: BoxDecoration(color: statusColor, shape: BoxShape.circle),
                      ),
                      const SizedBox(width: 5),
                      Flexible(
                        child: Text(
                          c.isDeviceBusy ? '$modeText · 输出中' : modeText,
                          overflow: TextOverflow.ellipsis,
                          style: TextStyle(fontSize: 11, color: cs.onSurface.withValues(alpha: 0.72)),
                        ),
                      ),
                    ],
                  ),
                ],
              ),
            ),
          ],
        ),
        actions: [
          if (c.canSendNow)
            Padding(
              padding: const EdgeInsets.only(right: 4),
              child: FilledButton.tonalIcon(
                onPressed: () => c.stopTyping(),
                style: FilledButton.styleFrom(
                  backgroundColor: c.isDeviceBusy
                      ? const Color(0xFFDC2626)
                      : const Color(0xFFDC2626).withValues(alpha: 0.18),
                  foregroundColor: c.isDeviceBusy ? Colors.white : const Color(0xFFF87171),
                  padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 6),
                  minimumSize: const Size(0, 34),
                ),
                icon: const Icon(Icons.stop_circle_outlined, size: 17),
                label: const Text('急停', style: TextStyle(fontSize: 12, fontWeight: FontWeight.w700)),
              ),
            ),
          IconButton(
            tooltip: 'GitHub 仓库 (xsgteamx/SG-DUCK)',
            onPressed: () => SgLinks.openUrl(context, SgLinks.repoUrl),
            icon: const Icon(Icons.code_rounded, size: 20),
          ),
          IconButton(
            tooltip: '切换深浅主题',
            onPressed: c.toggleTheme,
            icon: Icon(
              c.themeMode == ThemeMode.dark ? Icons.light_mode_outlined : Icons.dark_mode_outlined,
              size: 20,
            ),
          ),
        ],
      ),
      body: IndexedStack(index: _tabIndex, children: pages),
      bottomNavigationBar: NavigationBar(
        selectedIndex: _tabIndex,
        onDestinationSelected: (idx) {
          setState(() => _tabIndex = idx);
          if (idx == 2 && c.canSendNow) {
            c.refreshMscStatus().catchError((_) {});
          } else if (idx == 3 && c.canSendNow && c.macros.isEmpty) {
            c.loadMacros().catchError((_) {});
          } else if (idx == 5 && c.canSendNow) {
            c.queryStatus().catchError((_) => <String, dynamic>{});
            c.refreshFsList().catchError((_) {});
          }
        },
        destinations: const [
          NavigationDestination(icon: Icon(Icons.keyboard_alt_outlined), label: '工作台'),
          NavigationDestination(icon: Icon(Icons.touch_app_outlined), label: '触控板'),
          NavigationDestination(icon: Icon(Icons.swap_horiz_rounded), label: '互传'),
          NavigationDestination(icon: Icon(Icons.bolt_outlined), label: '宏库'),
          NavigationDestination(icon: Icon(Icons.bluetooth_connected), label: '连接'),
          NavigationDestination(icon: Icon(Icons.memory_outlined), label: '设备'),
        ],
      ),
    );
  }
}
