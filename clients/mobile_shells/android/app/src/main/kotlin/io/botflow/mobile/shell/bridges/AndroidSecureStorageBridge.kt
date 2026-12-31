package io.botflow.mobile.shell.bridges

import android.content.Context
import android.content.SharedPreferences
import androidx.security.crypto.EncryptedSharedPreferences
import androidx.security.crypto.MasterKey
import io.botflow.mobile.shell.BotFlowBridgeContract

/**
 * Android Keystore-backed `EncryptedSharedPreferences` bridge with strict 3-key whitelist.
 */
class AndroidSecureStorageBridge(context: Context) {
    companion object {
        private const val PREFS_NAME = "bf_mobile_secure_storage_v1"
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
        if (!BotFlowBridgeContract.isAllowedSecureKey(key)) return null
        return runCatching { prefs.getString(key, null) }.getOrNull()
    }

    fun writeString(key: String, value: String): Boolean {
        if (!BotFlowBridgeContract.isAllowedSecureKey(key)) return false
        return runCatching {
            prefs.edit().putString(key, value).apply()
            true
        }.getOrDefault(false)
    }
}
