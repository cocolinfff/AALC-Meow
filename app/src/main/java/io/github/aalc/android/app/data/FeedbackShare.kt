package io.github.aalc.android.app.data

import android.app.Activity
import android.content.ClipData
import android.content.Context
import android.content.Intent
import androidx.core.content.FileProvider
import java.io.File

/** Opens the Android share sheet for a generated feedback zip via FileProvider. */
object FeedbackShare {
    fun share(context: Context, zipFile: File): Boolean = runCatching {
        if (!zipFile.isFile) return@runCatching false
        val uri = FileProvider.getUriForFile(
            context,
            "${context.packageName}.fileprovider",
            zipFile,
        )
        val send = Intent(Intent.ACTION_SEND).apply {
            type = "application/zip"
            putExtra(Intent.EXTRA_STREAM, uri)
            putExtra(Intent.EXTRA_SUBJECT, "AALC-Meow 问题反馈日志")
            putExtra(Intent.EXTRA_TEXT, "AALC-Meow 反馈包：${zipFile.name}")
            clipData = ClipData.newUri(context.contentResolver, zipFile.name, uri)
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        }
        val chooser = Intent.createChooser(send, "分享 AALC 反馈包").apply {
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
            if (context !is Activity) {
                addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
            }
        }
        context.startActivity(chooser)
        true
    }.getOrDefault(false)
}
