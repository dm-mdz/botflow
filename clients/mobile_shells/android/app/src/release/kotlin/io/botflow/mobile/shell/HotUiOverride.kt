package io.botflow.mobile.shell

import android.content.Context
import android.webkit.WebResourceResponse

object HotUiOverride {
    fun tryHandle(context: Context, assetPath: String, allowInline: Boolean): WebResourceResponse? = null
}
