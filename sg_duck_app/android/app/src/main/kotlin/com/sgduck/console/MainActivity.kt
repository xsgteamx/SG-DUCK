package com.sgduck.console

import android.content.ContentValues
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.Build
import android.os.Environment
import android.provider.MediaStore
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import android.util.Base64
import io.flutter.embedding.android.FlutterActivity
import io.flutter.embedding.engine.FlutterEngine
import io.flutter.plugin.common.MethodChannel
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.io.OutputStream
import java.nio.charset.StandardCharsets
import java.security.KeyStore
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

class MainActivity : FlutterActivity() {
    companion object {
        private const val KEYSTORE_PROVIDER = "AndroidKeyStore"
        private const val KEY_ALIAS = "sg_duck_token_aes_gcm_v1"
        private const val SECURE_PREFS_NAME = "sg_duck_secure_prefs"
        private const val GCM_IV_LEN = 12
        private const val GCM_TAG_BITS = 128
    }

    private val ioExecutor: ExecutorService = Executors.newSingleThreadExecutor()

    override fun onDestroy() {
        ioExecutor.shutdown()
        super.onDestroy()
    }

    override fun configureFlutterEngine(flutterEngine: FlutterEngine) {
        super.configureFlutterEngine(flutterEngine)
        MethodChannel(flutterEngine.dartExecutor.binaryMessenger, "com.sgduck.console/browser")
            .setMethodCallHandler { call, result ->
                when (call.method) {
                    "openUrl" -> {
                        val url = call.argument<String>("url")
                        if (!url.isNullOrBlank()) {
                            try {
                                val intent = Intent(Intent.ACTION_VIEW, Uri.parse(url))
                                intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                                startActivity(intent)
                                result.success(true)
                            } catch (e: Exception) {
                                result.error("OPEN_FAILED", e.message, null)
                            }
                        } else {
                            result.error("INVALID_URL", "URL is empty", null)
                        }
                    }

                    "saveDownload" -> {
                        val rawName = call.argument<String>("filename") ?: "sg_file.bin"
                        val filePath = call.argument<String>("filePath")
                        val bytes = call.argument<ByteArray>("bytes")
                        val mimeType = call.argument<String>("mimeType") ?: "application/octet-stream"
                        if (filePath.isNullOrBlank() && bytes == null) {
                            result.error("INVALID_INPUT", "File path and bytes are both missing", null)
                            return@setMethodCallHandler
                        }
                        val safeName = rawName
                            .replace(Regex("[\\\\/:*?\"<>|\\x00-\\x1f]"), "_")
                            .trim()
                            .ifEmpty { "sg_file.bin" }
                        ioExecutor.execute {
                            try {
                                val savedPath = if (!filePath.isNullOrBlank()) {
                                    val srcFile = File(filePath)
                                    if (!srcFile.exists() || !srcFile.isFile) {
                                        throw IllegalStateException("Source file not found: $filePath")
                                    }
                                    saveToDownloads(safeName, mimeType) { out ->
                                        FileInputStream(srcFile).use { input ->
                                            input.copyTo(out, bufferSize = 64 * 1024)
                                        }
                                    }
                                } else {
                                    val data = bytes!!
                                    saveToDownloads(safeName, mimeType) { out ->
                                        out.write(data)
                                    }
                                }
                                runOnUiThread { result.success(savedPath) }
                            } catch (e: Exception) {
                                runOnUiThread {
                                    result.error("SAVE_FAILED", e.message ?: "Save failed", null)
                                }
                            }
                        }
                    }

                    else -> result.notImplemented()
                }
            }

        MethodChannel(flutterEngine.dartExecutor.binaryMessenger, "com.sgduck.console/secure_storage")
            .setMethodCallHandler { call, result ->
                when (call.method) {
                    "read" -> {
                        val key = call.argument<String>("key")?.trim()
                        if (key.isNullOrEmpty()) {
                            result.error("INVALID_KEY", "Key is empty", null)
                            return@setMethodCallHandler
                        }
                        try {
                            result.success(readSecureValue(key))
                        } catch (e: Exception) {
                            result.error("SECURE_READ_FAILED", e.message, null)
                        }
                    }

                    "write" -> {
                        val key = call.argument<String>("key")?.trim()
                        val value = call.argument<String>("value")
                        if (key.isNullOrEmpty()) {
                            result.error("INVALID_KEY", "Key is empty", null)
                            return@setMethodCallHandler
                        }
                        try {
                            writeSecureValue(key, value)
                            result.success(true)
                        } catch (e: Exception) {
                            result.error("SECURE_WRITE_FAILED", e.message, null)
                        }
                    }

                    "delete" -> {
                        val key = call.argument<String>("key")?.trim()
                        if (key.isNullOrEmpty()) {
                            result.error("INVALID_KEY", "Key is empty", null)
                            return@setMethodCallHandler
                        }
                        getSecurePrefs().edit().remove(key).apply()
                        result.success(true)
                    }

                    else -> result.notImplemented()
                }
            }
    }

    private fun getSecurePrefs() =
        applicationContext.getSharedPreferences(SECURE_PREFS_NAME, Context.MODE_PRIVATE)

    private fun getOrCreateAesKey(): SecretKey {
        val ks = KeyStore.getInstance(KEYSTORE_PROVIDER).apply { load(null) }
        val existing = ks.getKey(KEY_ALIAS, null) as? SecretKey
        if (existing != null) return existing
        val keyGen = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, KEYSTORE_PROVIDER)
        val spec = KeyGenParameterSpec.Builder(
            KEY_ALIAS,
            KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT
        )
            .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
            .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
            .setKeySize(256)
            .build()
        keyGen.init(spec)
        return keyGen.generateKey()
    }

    private fun writeSecureValue(key: String, value: String?) {
        val prefs = getSecurePrefs()
        if (value.isNullOrEmpty()) {
            prefs.edit().remove(key).apply()
            return
        }
        val cipher = Cipher.getInstance("AES/GCM/NoPadding")
        cipher.init(Cipher.ENCRYPT_MODE, getOrCreateAesKey())
        val iv = cipher.iv
        val ct = cipher.doFinal(value.toByteArray(StandardCharsets.UTF_8))
        val packed = ByteArray(iv.size + ct.size)
        System.arraycopy(iv, 0, packed, 0, iv.size)
        System.arraycopy(ct, 0, packed, iv.size, ct.size)
        prefs.edit().putString(key, Base64.encodeToString(packed, Base64.NO_WRAP)).apply()
    }

    private fun readSecureValue(key: String): String? {
        val prefs = getSecurePrefs()
        val encoded = prefs.getString(key, null) ?: return null
        return try {
            val packed = Base64.decode(encoded, Base64.DEFAULT)
            if (packed.size <= GCM_IV_LEN) {
                prefs.edit().remove(key).apply()
                return null
            }
            val iv = packed.copyOfRange(0, GCM_IV_LEN)
            val ct = packed.copyOfRange(GCM_IV_LEN, packed.size)
            val cipher = Cipher.getInstance("AES/GCM/NoPadding")
            cipher.init(Cipher.DECRYPT_MODE, getOrCreateAesKey(), GCMParameterSpec(GCM_TAG_BITS, iv))
            String(cipher.doFinal(ct), StandardCharsets.UTF_8)
        } catch (_: Exception) {
            prefs.edit().remove(key).apply()
            null
        }
    }

    private fun saveToDownloads(
        filename: String,
        mimeType: String,
        writePayload: (OutputStream) -> Unit
    ): String {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            val resolver = applicationContext.contentResolver
            val values = ContentValues().apply {
                put(MediaStore.Downloads.DISPLAY_NAME, filename)
                put(MediaStore.Downloads.MIME_TYPE, mimeType)
                put(MediaStore.Downloads.RELATIVE_PATH, "${Environment.DIRECTORY_DOWNLOADS}/SG-Drop")
                put(MediaStore.Downloads.IS_PENDING, 1)
            }
            val uri = resolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values)
                ?: throw IllegalStateException("MediaStore insert failed")
            try {
                resolver.openOutputStream(uri)?.use { out ->
                    writePayload(out)
                    out.flush()
                } ?: throw IllegalStateException("Unable to open output stream")
                values.clear()
                values.put(MediaStore.Downloads.IS_PENDING, 0)
                resolver.update(uri, values, null, null)
            } catch (e: Exception) {
                try {
                    resolver.delete(uri, null, null)
                } catch (_: Exception) {
                }
                throw e
            }
            return "Download/SG-Drop/$filename"
        }

        val dir = File(
            getExternalFilesDir(Environment.DIRECTORY_DOWNLOADS) ?: filesDir,
            "SG-Drop"
        )
        if (!dir.exists()) dir.mkdirs()
        var target = File(dir, filename)
        if (target.exists()) {
            val dot = filename.lastIndexOf('.')
            val stem = if (dot > 0) filename.substring(0, dot) else filename
            val ext = if (dot > 0) filename.substring(dot) else ""
            var idx = 1
            while (target.exists() && idx < 1000) {
                target = File(dir, "${stem}_$idx$ext")
                idx++
            }
        }
        try {
            FileOutputStream(target).use { out ->
                writePayload(out)
                out.flush()
            }
        } catch (e: Exception) {
            try {
                target.delete()
            } catch (_: Exception) {
            }
            throw e
        }
        return target.absolutePath
    }
}
