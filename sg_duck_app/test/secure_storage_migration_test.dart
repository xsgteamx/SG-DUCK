import 'dart:convert';
import 'dart:typed_data';

import 'package:flutter_test/flutter_test.dart';
import 'package:shared_preferences/shared_preferences.dart';
import 'package:sg_duck_app/services/secure_token_store.dart';
import 'package:sg_duck_app/services/sg_controller.dart';

class _MemorySecureTokenStore implements SecureTokenStore {
  final Map<String, String> _store = <String, String>{};

  @override
  Future<String?> read(String key) async => _store[key];

  @override
  Future<bool> write(String key, String value) async {
    _store[key] = value;
    return true;
  }

  @override
  Future<void> delete(String key) async {
    _store.remove(key);
  }
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('SgController secure storage migration & raw Base64 guard', () {
    test('init() migrates legacy authToken & encPassword to SecureTokenStore and purges SharedPreferences secrets & draftText', () async {
      SharedPreferences.setMockInitialValues({
        'authToken': 'fictional-legacy-token-1234',
        'encPassword': 'fictional-legacy-sgbox-pass',
        'draftText': 'sensitive-legacy-draft',
        'wifiIp': '192.168.4.1',
      });
      final secureStore = _MemorySecureTokenStore();
      final ctrl = SgController(tokenStore: secureStore);
      addTearDown(ctrl.dispose);

      await ctrl.init();

      expect(ctrl.authToken, 'fictional-legacy-token-1234');
      expect(ctrl.encPassword, 'fictional-legacy-sgbox-pass');
      expect(ctrl.draftText, isEmpty);
      expect(await secureStore.read('authToken'), 'fictional-legacy-token-1234');
      expect(await secureStore.read('encPassword'), 'fictional-legacy-sgbox-pass');

      final prefs = await SharedPreferences.getInstance();
      expect(prefs.getString('authToken'), isNull);
      expect(prefs.getString('encPassword'), isNull);
      expect(prefs.getString('draftText'), isNull);
    });

    test('setAuthToken(), setEncPassword() & updateDraftText() never persist secrets or draftText into SharedPreferences', () async {
      SharedPreferences.setMockInitialValues({});
      final secureStore = _MemorySecureTokenStore();
      final ctrl = SgController(tokenStore: secureStore);
      addTearDown(ctrl.dispose);

      await ctrl.init();
      ctrl.setAuthToken('fictional-new-token-5678');
      ctrl.setEncPassword('fictional-new-sgbox-pass');
      ctrl.updateDraftText('secret-runtime-draft');
      await ctrl.flushSecureStorage();

      expect(await secureStore.read('authToken'), 'fictional-new-token-5678');
      expect(await secureStore.read('encPassword'), 'fictional-new-sgbox-pass');
      final prefs = await SharedPreferences.getInstance();
      expect(prefs.getString('authToken'), isNull);
      expect(prefs.getString('encPassword'), isNull);
      expect(prefs.getString('draftText'), isNull);

      ctrl.setAuthToken('');
      ctrl.setEncPassword('');
      await ctrl.flushSecureStorage();
      expect(await secureStore.read('authToken'), isNull);
      expect(await secureStore.read('encPassword'), isNull);
    });

    test('raw Base64 mode does not silently gzip compressible bytes when b64AutoGzip is true', () async {
      SharedPreferences.setMockInitialValues({});
      final secureStore = _MemorySecureTokenStore();
      final ctrl = SgController(tokenStore: secureStore);
      addTearDown(ctrl.dispose);

      await ctrl.init();
      ctrl.setB64AutoGzip(true);
      ctrl.setB64Target('raw');

      final rawBytes = Uint8List.fromList(utf8.encode('SG-DUCK-REPEAT-' * 80));
      ctrl.loadLocalFileForBase64('sample.txt', rawBytes);

      expect(ctrl.b64IsGzipped, isFalse);
      final normalized = ctrl.draftText.replaceAll(RegExp(r'\s+'), '');
      expect(base64Decode(normalized), rawBytes);
    });
  });
}
