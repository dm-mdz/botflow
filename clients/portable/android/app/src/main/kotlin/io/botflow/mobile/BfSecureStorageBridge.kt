package io.botflow.mobile

import android.content.Context
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import android.util.Log
import io.flutter.plugin.common.MethodCall
import io.flutter.plugin.common.MethodChannel
import java.io.File
import java.io.FileOutputStream
import java.security.KeyStore
import java.security.MessageDigest
import java.util.Arrays
import java.util.concurrent.Executors
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

/**
 * Hardware-backed AndroidKeyStore AES-256-GCM secret storage for `botflow.native/secure_storage`.
 * - StrongBox preferred with transparent TEE fallback across OEM Keymaster quirks (`BF-373`).
 * - Offloads KeyStore crypto & fsync off the main UI thread via a dedicated single-thread executor.
 * - Hardware-generated 12B GCM IV (`setRandomizedEncryptionRequired(true)`).
 * - Atomic tmp + fsync + rename persistence under `noBackupFilesDir/bf_sec/`.
 * - Deterministically zeroes secret byte buffers after cryptographic operations.
 */
class BfSecureStorageBridge(private val context: Context) {
    private val keyAlias = "io.botflow.mobile.p3.secure_storage.aes256gcm"
    private val storeDir = File(context.noBackupFilesDir, "bf_sec")
    private val lock = Any()
    private val ioExecutor = Executors.newSingleThreadExecutor()
    private val mainHandler = Handler(Looper.getMainLooper())

    fun handle(call: MethodCall, result: MethodChannel.Result) {
        when (call.method) {
            "put" -> {
                val key = call.argument<String>("key")?.trim().orEmpty()
                val rawValue = call.argument<ByteArray>("value")
                if (key.isEmpty() || rawValue == null) {
                    result.error("ERR_INVALID_ARG", "key and value are required", null)
                    return
                }
                val copy = rawValue.copyOf()
                Arrays.fill(rawValue, 0.toByte())
                ioExecutor.execute {
                    try {
                        synchronized(lock) {
                            if (!storeDir.exists()) {
                                storeDir.mkdirs()
                            }
                            writeAtomicEncrypted(fileForKey(key), copy)
                        }
                        mainHandler.post { result.success(null) }
                    } catch (e: Exception) {
                        Log.e(TAG, "put failed (${e.javaClass.simpleName}): ${e.message}")
                        mainHandler.post {
                            result.error("ERR_KEYSTORE_PUT", e.message ?: "put failed", null)
                        }
                    } finally {
                        Arrays.fill(copy, 0.toByte())
                    }
                }
            }
            "get" -> {
                val key = call.argument<String>("key")?.trim().orEmpty()
                if (key.isEmpty()) {
                    result.success(null)
                    return
                }
                ioExecutor.execute {
                    try {
                        val plain = synchronized(lock) { readEncrypted(fileForKey(key)) }
                        mainHandler.post { result.success(plain) }
                    } catch (e: Exception) {
                        Log.e(TAG, "get failed (${e.javaClass.simpleName}): ${e.message}")
                        mainHandler.post {
                            result.error("ERR_KEYSTORE_GET", e.message ?: "get failed", null)
                        }
                    }
                }
            }
            "delete" -> {
                val key = call.argument<String>("key")?.trim().orEmpty()
                ioExecutor.execute {
                    if (key.isNotEmpty()) {
                        synchronized(lock) {
                            runCatching { fileForKey(key).delete() }
                        }
                    }
                    mainHandler.post { result.success(null) }
                }
            }
            "contains" -> {
                val key = call.argument<String>("key")?.trim().orEmpty()
                ioExecutor.execute {
                    val exists = key.isNotEmpty() && synchronized(lock) { fileForKey(key).isFile }
                    mainHandler.post { result.success(exists) }
                }
            }
            else -> result.notImplemented()
        }
    }

    fun shutdown() {
        ioExecutor.shutdown()
    }

    private fun fileForKey(key: String): File {
        val digest = MessageDigest.getInstance("SHA-256").digest(key.toByteArray(Charsets.UTF_8))
        val hex = buildString(digest.size * 2) {
            for (b in digest) {
                append(String.format("%02x", b.toInt() and 0xFF))
            }
        }
        return File(storeDir, "$hex.enc")
    }

    private fun getOrCreateWrapKey(forceTeeFallback: Boolean = false): SecretKey {
        val ks = KeyStore.getInstance("AndroidKeyStore").apply { load(null) }
        if (!forceTeeFallback) {
            val existing = runCatching { ks.getKey(keyAlias, null) as? SecretKey }.getOrNull()
            if (existing != null) {
                return existing
            }
        } else {
            runCatching { ks.deleteEntry(keyAlias) }
        }
        if (!forceTeeFallback && Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            try {
                return generateWrapKey(useStrongBox = true)
            } catch (e: Exception) {
                Log.w(TAG, "StrongBox keygen fallback to TEE: ${e.javaClass.simpleName}")
                runCatching { ks.deleteEntry(keyAlias) }
            }
        }
        return generateWrapKey(useStrongBox = false)
    }

    private fun generateWrapKey(useStrongBox: Boolean): SecretKey {
        val gen = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, "AndroidKeyStore")
        val builder = KeyGenParameterSpec.Builder(
            keyAlias,
            KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT
        )
            .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
            .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
            .setKeySize(256)
            .setUserAuthenticationRequired(false)
            .setRandomizedEncryptionRequired(true)
        if (useStrongBox && Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            builder.setIsStrongBoxBacked(true)
        }
        gen.init(builder.build())
        return gen.generateKey()
    }

    private fun encryptWithTeeFallback(plainBytes: ByteArray): Pair<ByteArray, ByteArray> {
        return try {
            val cipher = Cipher.getInstance("AES/GCM/NoPadding")
            cipher.init(Cipher.ENCRYPT_MODE, getOrCreateWrapKey(forceTeeFallback = false))
            val iv = cipher.iv
            require(iv != null && iv.size == 12) { "Unexpected GCM IV length: ${iv?.size}" }
            Pair(iv, cipher.doFinal(plainBytes))
        } catch (e: Exception) {
            // Some Android OEMs succeed on StrongBox keygen/init but fail on doFinal();
            // regenerate cleanly in standard TEE keystore and retry once (`BF-373`).
            Log.w(TAG, "Encrypt failed (${e.javaClass.simpleName}), retrying with TEE key")
            val retry = Cipher.getInstance("AES/GCM/NoPadding")
            retry.init(Cipher.ENCRYPT_MODE, getOrCreateWrapKey(forceTeeFallback = true))
            val iv = retry.iv
            require(iv != null && iv.size == 12) { "Unexpected GCM IV length: ${iv?.size}" }
            Pair(iv, retry.doFinal(plainBytes))
        }
    }

    private fun writeAtomicEncrypted(target: File, plainBytes: ByteArray) {
        val (iv, ciphertext) = encryptWithTeeFallback(plainBytes)

        val tmp = File(target.parentFile, "${target.name}.tmp")
        FileOutputStream(tmp).use { fos ->
            fos.write(iv)
            fos.write(ciphertext)
            fos.fd.sync()
        }
        if (!tmp.renameTo(target)) {
            if (target.exists()) {
                target.delete()
            }
            if (!tmp.renameTo(target)) {
                tmp.delete()
                throw IllegalStateException("Atomic rename failed for ${target.name}")
            }
        }
        // Read-back verification guarantees persisted ciphertext is immediately decryptable
        // on OEM KeyStore implementations instead of failing silently on next cold start.
        val verified = readEncrypted(target)
        try {
            if (verified == null || verified.size != plainBytes.size) {
                throw IllegalStateException("Read-back verification mismatch for ${target.name}")
            }
        } finally {
            if (verified != null) {
                Arrays.fill(verified, 0.toByte())
            }
        }
    }

    private fun readEncrypted(target: File): ByteArray? {
        if (!target.isFile) return null
        val raw = target.readBytes()
        if (raw.size <= 12) return null
        val iv = raw.copyOfRange(0, 12)
        val ciphertext = raw.copyOfRange(12, raw.size)
        val cipher = Cipher.getInstance("AES/GCM/NoPadding")
        cipher.init(Cipher.DECRYPT_MODE, getOrCreateWrapKey(), GCMParameterSpec(128, iv))
        return cipher.doFinal(ciphertext)
    }

    companion object {
        private const val TAG = "BfSecureStorage"
        const val CHANNEL_NAME = "botflow.native/secure_storage"
    }
}
