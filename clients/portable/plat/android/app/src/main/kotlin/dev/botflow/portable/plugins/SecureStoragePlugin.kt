package dev.botflow.portable.plugins

import android.content.Context
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import io.flutter.embedding.engine.plugins.FlutterPlugin
import io.flutter.plugin.common.MethodCall
import io.flutter.plugin.common.MethodChannel
import java.io.File
import java.io.FileOutputStream
import java.security.KeyStore
import java.security.MessageDigest
import java.util.Arrays
import java.util.concurrent.locks.ReentrantLock
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec
import kotlin.concurrent.withLock

/**
 * Hardware-backed secure storage channel (`botflow.native/secure_storage`).
 *
 * Wraps every secret value with a non-exportable AES-256-GCM key stored in
 * `AndroidKeyStore`, random 12-byte IV, AAD bound to the logical key name,
 * and 128-bit GCM authentication tag persisted inside app-private files.
 * All temporary plaintext byte arrays are zeroized immediately in `finally`.
 *
 * Aligns with `clients/portable/lib/plat/secure_storage_channel.dart`:
 *   - `put({ key: String, value: ByteArray })`
 *   - `get({ key: String })` -> `ByteArray?`
 *   - `delete({ key: String })`
 *   - `contains({ key: String })` -> `Boolean`
 */
class SecureStoragePlugin : FlutterPlugin, MethodChannel.MethodCallHandler {

    companion object {
        const val CHANNEL_NAME = "botflow.native/secure_storage"

        private const val METHOD_PUT = "put"
        private const val METHOD_GET = "get"
        private const val METHOD_DELETE = "delete"
        private const val METHOD_CONTAINS = "contains"

        private const val ANDROID_KEYSTORE = "AndroidKeyStore"
        private const val KEY_ALIAS = "botflow_master_aes256_gcm_v1"
        private const val CIPHER_TRANSFORMATION = "AES/GCM/NoPadding"
        private const val GCM_TAG_BITS = 128
        private const val EXPECTED_IV_BYTES = 12

        private val FILE_MAGIC = byteArrayOf('B'.code.toByte(), 'F'.code.toByte(), 'S'.code.toByte(), 'S'.code.toByte())
        private const val FORMAT_VERSION: Byte = 0x01
        private const val VAULT_SUBDIR = "bf_secure_vault"

        private const val ERR_INVALID_ARGS = "ERR_INVALID_ARGS"
        private const val ERR_STORAGE_IO = "ERR_STORAGE_IO"
    }

    private val lock = ReentrantLock()
    private var channel: MethodChannel? = null
    private var appContext: Context? = null

    override fun onAttachedToEngine(binding: FlutterPlugin.FlutterPluginBinding) {
        appContext = binding.applicationContext
        channel = MethodChannel(binding.binaryMessenger, CHANNEL_NAME).also {
            it.setMethodCallHandler(this)
        }
    }

    override fun onDetachedFromEngine(binding: FlutterPlugin.FlutterPluginBinding) {
        channel?.setMethodCallHandler(null)
        channel = null
        appContext = null
    }

    override fun onMethodCall(call: MethodCall, result: MethodChannel.Result) {
        when (call.method) {
            METHOD_PUT -> handlePut(call, result)
            METHOD_GET -> handleGet(call, result)
            METHOD_DELETE -> handleDelete(call, result)
            METHOD_CONTAINS -> handleContains(call, result)
            else -> result.notImplemented()
        }
    }

    private fun handlePut(call: MethodCall, result: MethodChannel.Result) {
        val key = call.argument<String>("key")
        val rawValue = call.argument<ByteArray>("value")
        if (key.isNullOrBlank() || rawValue == null) {
            result.error(ERR_INVALID_ARGS, "Invalid key or value", null)
            return
        }

        val plaintextCopy = rawValue.copyOf()
        val aad = key.toByteArray(Charsets.UTF_8)
        try {
            lock.withLock {
                val secretKey = getOrCreateMasterKey()
                val cipher = Cipher.getInstance(CIPHER_TRANSFORMATION)
                cipher.init(Cipher.ENCRYPT_MODE, secretKey)
                cipher.updateAAD(aad)

                val iv = cipher.iv
                if (iv == null || iv.size != EXPECTED_IV_BYTES) {
                    throw IllegalStateException("Unexpected GCM IV length")
                }
                val ciphertextWithTag = cipher.doFinal(plaintextCopy)
                writeEncryptedAtomically(key, iv, ciphertextWithTag)
            }
            result.success(null)
        } catch (e: Exception) {
            result.error(ERR_STORAGE_IO, "Secure storage write failed: ${e.javaClass.simpleName}", null)
        } finally {
            Arrays.fill(plaintextCopy, 0.toByte())
            Arrays.fill(rawValue, 0.toByte())
            Arrays.fill(aad, 0.toByte())
        }
    }

    private fun handleGet(call: MethodCall, result: MethodChannel.Result) {
        val key = call.argument<String>("key")
        if (key.isNullOrBlank()) {
            result.success(null)
            return
        }

        val aad = key.toByteArray(Charsets.UTF_8)
        var decrypted: ByteArray? = null
        var out: ByteArray? = null
        try {
            lock.withLock {
                val targetFile = resolveEntryFile(key)
                if (!targetFile.isFile) {
                    result.success(null)
                    return
                }
                val blob = targetFile.readBytes()
                val headerSize = FILE_MAGIC.size + 2
                if (blob.size <= headerSize + EXPECTED_IV_BYTES + 16) {
                    result.success(null)
                    return
                }
                for (i in FILE_MAGIC.indices) {
                    if (blob[i] != FILE_MAGIC[i]) {
                        result.success(null)
                        return
                    }
                }
                if (blob[4] != FORMAT_VERSION) {
                    result.success(null)
                    return
                }
                val ivLen = blob[5].toInt() and 0xFF
                if (ivLen != EXPECTED_IV_BYTES || blob.size <= headerSize + ivLen + 16) {
                    result.success(null)
                    return
                }

                val iv = blob.copyOfRange(headerSize, headerSize + ivLen)
                val ciphertext = blob.copyOfRange(headerSize + ivLen, blob.size)
                val secretKey = getOrCreateMasterKey()
                val cipher = Cipher.getInstance(CIPHER_TRANSFORMATION)
                cipher.init(Cipher.DECRYPT_MODE, secretKey, GCMParameterSpec(GCM_TAG_BITS, iv))
                cipher.updateAAD(aad)
                decrypted = cipher.doFinal(ciphertext)
            }
            // StandardMethodCodec synchronously copies `out` into the outgoing reply ByteBuffer;
            // immediately zeroize both `out` and `decrypted` in `finally` to prevent heap residency.
            out = decrypted?.copyOf()
            result.success(out)
        } catch (_: Exception) {
            // Fail closed without exposing cryptographic details.
            result.success(null)
        } finally {
            out?.fill(0)
            decrypted?.let { Arrays.fill(it, 0.toByte()) }
            Arrays.fill(aad, 0.toByte())
        }
    }

    private fun handleDelete(call: MethodCall, result: MethodChannel.Result) {
        val key = call.argument<String>("key")
        if (!key.isNullOrBlank()) {
            lock.withLock {
                val targetFile = resolveEntryFile(key)
                if (targetFile.exists()) {
                    secureDeleteFile(targetFile)
                }
            }
        }
        result.success(null)
    }

    private fun handleContains(call: MethodCall, result: MethodChannel.Result) {
        val key = call.argument<String>("key")
        if (key.isNullOrBlank()) {
            result.success(false)
            return
        }
        val exists = lock.withLock { resolveEntryFile(key).isFile }
        result.success(exists)
    }

    private fun getOrCreateMasterKey(): SecretKey {
        val ks = KeyStore.getInstance(ANDROID_KEYSTORE).apply { load(null) }
        val existing = ks.getEntry(KEY_ALIAS, null) as? KeyStore.SecretKeyEntry
        if (existing != null) {
            return existing.secretKey
        }

        val spec = KeyGenParameterSpec.Builder(
            KEY_ALIAS,
            KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT
        )
            .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
            .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
            .setKeySize(256)
            .setRandomizedEncryptionRequired(true)
            .build()

        val keyGen = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, ANDROID_KEYSTORE)
        keyGen.init(spec)
        return keyGen.generateKey()
    }

    private fun vaultDir(): File {
        val ctx = appContext ?: throw IllegalStateException("Application context unavailable")
        val dir = File(ctx.filesDir, VAULT_SUBDIR)
        if (!dir.exists()) {
            dir.mkdirs()
            dir.setReadable(true, true)
            dir.setWritable(true, true)
            dir.setExecutable(true, true)
        }
        return dir
    }

    private fun resolveEntryFile(key: String): File {
        val digest = MessageDigest.getInstance("SHA-256").digest(key.toByteArray(Charsets.UTF_8))
        val hexName = digest.joinToString("") { "%02x".format(it) }
        return File(vaultDir(), "$hexName.bin")
    }

    private fun writeEncryptedAtomically(key: String, iv: ByteArray, ciphertext: ByteArray) {
        val target = resolveEntryFile(key)
        val tmp = File(target.parentFile, "${target.name}.tmp")
        FileOutputStream(tmp).use { fos ->
            fos.write(FILE_MAGIC)
            fos.write(FORMAT_VERSION.toInt())
            fos.write(iv.size)
            fos.write(iv)
            fos.write(ciphertext)
            fos.fd.sync()
        }
        tmp.setReadable(true, true)
        tmp.setWritable(true, true)
        if (!tmp.renameTo(target)) {
            if (target.exists()) {
                target.delete()
            }
            if (!tmp.renameTo(target)) {
                tmp.delete()
                throw IllegalStateException("Atomic rename failed for secure vault entry")
            }
        }
    }

    private fun secureDeleteFile(file: File) {
        try {
            val len = file.length().coerceAtMost(1024L * 1024L).toInt()
            if (len > 0) {
                val zeros = ByteArray(len)
                FileOutputStream(file).use { fos ->
                    fos.write(zeros)
                    fos.fd.sync()
                }
            }
        } catch (_: Exception) {
            // Best-effort overwrite before unlink.
        } finally {
            file.delete()
        }
    }
}
