import 'package:flutter/material.dart';
import 'package:flutter/services.dart';

class SgLinks {
  static const String repoUrl = 'https://github.com/xsgteamx/SG-DUCK';
  static const String releasesUrl = 'https://github.com/xsgteamx/SG-DUCK/releases';
  static const String latestApkUrl =
      'https://github.com/xsgteamx/SG-DUCK/releases/download/app-latest/SG-DUCK-latest.apk';
  static const String onlineConsoleUrl = 'https://xsgteamx.github.io/SG-DUCK/';

  static const MethodChannel _channel = MethodChannel('com.sgduck.console/browser');

  static Future<void> openUrl(BuildContext context, String url) async {
    try {
      await _channel.invokeMethod('openUrl', {'url': url});
    } catch (_) {
      await Clipboard.setData(ClipboardData(text: url));
      if (context.mounted) {
        ScaffoldMessenger.of(context).showSnackBar(
          SnackBar(content: Text('已复制链接到剪贴板: $url')),
        );
      }
    }
  }

  static Future<void> copyUrl(BuildContext context, String url) async {
    await Clipboard.setData(ClipboardData(text: url));
    if (context.mounted) {
      ScaffoldMessenger.of(context).showSnackBar(
        SnackBar(content: Text('已复制: $url')),
      );
    }
  }
}
