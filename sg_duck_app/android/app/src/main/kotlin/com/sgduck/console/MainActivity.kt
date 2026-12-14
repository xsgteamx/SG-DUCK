package com.sgduck.console

import android.content.ContentValues
import android.content.Intent
import android.net.Uri
import android.os.Build
import android.os.Environment
import android.provider.MediaStore
import io.flutter.embedding.android.FlutterActivity
import io.flutter.embedding.engine.FlutterEngine
import io.flutter.plugin.common.MethodChannel
import java.io.File

class MainActivity : FlutterActivity() {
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
                        val bytes = call.argument<ByteArray>("bytes")
                        val mimeType = call.argument<String>("mimeType") ?: "application/octet-stream"
                        if (bytes == null) {
                            result.error("INVALID_BYTES", "File bytes missing", null)
                            return@setMethodCallHandler
                        }
                        val safeName = rawName
                            .replace(Regex("[\\\\/:*?\"<>|\\x00-\\x1f]"), "_")
                            .trim()
                            .ifEmpty { "sg_file.bin" }
                        try {
                            val savedPath = saveBytesToDownloads(safeName, bytes, mimeType)
                            result.success(savedPath)
                        } catch (e: Exception) {
                            result.error("SAVE_FAILED", e.message ?: "Save failed", null)
                        }
                    }

                    else -> result.notImplemented()
                }
            }
    }

    private fun saveBytesToDownloads(filename: String, bytes: ByteArray, mimeType: String): String {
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
            resolver.openOutputStream(uri)?.use { out ->
                out.write(bytes)
                out.flush()
            } ?: throw IllegalStateException("Unable to open output stream")
            values.clear()
            values.put(MediaStore.Downloads.IS_PENDING, 0)
            resolver.update(uri, values, null, null)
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
        target.writeBytes(bytes)
        return target.absolutePath
    }
}
