import 'package:flutter/services.dart';

/// 敏感口令安全存储抽象（Android 端使用 AndroidKeyStore AES-256-GCM 加密持久化）。
abstract class SecureTokenStore {
  Future<String?> read(String key);
  Future<bool> write(String key, String value);
  Future<void> delete(String key);
}

class PlatformSecureTokenStore implements SecureTokenStore {
  static const MethodChannel _channel =
      MethodChannel('com.sgduck.console/secure_storage');

  const PlatformSecureTokenStore();

  @override
  Future<String?> read(String key) async {
    try {
      return await _channel.invokeMethod<String>('read', {'key': key});
    } on MissingPluginException {
      return null;
    } on PlatformException {
      return null;
    }
  }

  @override
  Future<bool> write(String key, String value) async {
    try {
      final res = await _channel.invokeMethod<bool>('write', {
        'key': key,
        'value': value,
      });
      return res == true;
    } on MissingPluginException {
      return false;
    } on PlatformException {
      return false;
    }
  }

  @override
  Future<void> delete(String key) async {
    try {
      await _channel.invokeMethod<bool>('delete', {'key': key});
    } on MissingPluginException {
      // 测试或非 Android 宿主无原生插件时忽略
    } on PlatformException {
      // 忽略清理异常
    }
  }
}
