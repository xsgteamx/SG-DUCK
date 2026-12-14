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

  static Future<String> saveFileToDownloads(
    String filename,
    Uint8List bytes, {
    String mimeType = 'application/octet-stream',
  }) async {
    final res = await _channel.invokeMethod<String>('saveDownload', {
      'filename': filename,
      'bytes': bytes,
      'mimeType': mimeType,
    });
    return res ?? 'Download/SG-Drop/$filename';
  }

  static Future<String> saveFilePathToDownloads(
    String filename,
    String filePath, {
    String mimeType = 'application/octet-stream',
  }) async {
    final res = await _channel.invokeMethod<String>('saveDownload', {
      'filename': filename,
      'filePath': filePath,
      'mimeType': mimeType,
    });
    return res ?? 'Download/SG-Drop/$filename';
  }
}
