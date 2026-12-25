package dev.botflow.tabletshell.bridges

import android.content.Context
import android.content.SharedPreferences
import androidx.security.crypto.EncryptedSharedPreferences
import androidx.security.crypto.MasterKey

/**
 * Android Keystore-backed `EncryptedSharedPreferences` bridge with strict 3-key whitelist.
 * Never persists auth tokens to WebView localStorage or unencrypted SharedPreferences.
 */
class TabletSecureStorageBridge(context: Context) {
  companion object {
    private const val PREFS_NAME = "bf_tablet_secure_storage_v1"
    private val ALLOWED_KEYS = setOf(
      "bf_paired_primary_v1",
      "bf_tablet_device_id",
      "bf_auth_token",
    )
  }

  private val prefs: SharedPreferences by lazy {
    val masterKey = MasterKey.Builder(context)
      .setKeyScheme(MasterKey.KeyScheme.AES256_GCM)
      .build()
    EncryptedSharedPreferences.create(
      context,
      PREFS_NAME,
      masterKey,
      EncryptedSharedPreferences.PrefKeyEncryptionScheme.AES256_SIV,
      EncryptedSharedPreferences.PrefValueEncryptionScheme.AES256_GCM,
    )
  }

  fun readString(key: String): String? {
    if (!ALLOWED_KEYS.contains(key)) return null
    return runCatching { prefs.getString(key, null) }.getOrNull()
  }

  fun writeString(key: String, value: String): Boolean {
    if (!ALLOWED_KEYS.contains(key)) return false
    return runCatching {
      prefs.edit().putString(key, value).apply()
      true
    }.getOrDefault(false)
  }
}
