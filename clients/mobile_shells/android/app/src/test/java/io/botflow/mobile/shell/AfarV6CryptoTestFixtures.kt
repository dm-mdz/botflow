package io.botflow.mobile.shell

import io.botflow.mobile.shell.bridges.AfarMobileNativeClient
import java.security.SecureRandom
import java.util.Base64

/**
 * Test-only 32-byte master key generator for Android Afar JNI unit tests.
 */
internal object AfarV6CryptoTestFixtures {
    fun generateRandomMasterKeyBase64(): String {
        val raw = ByteArray(AfarMobileNativeClient.MASTER_KEY_BYTES)
        SecureRandom().nextBytes(raw)
        return try {
            Base64.getEncoder().encodeToString(raw)
        } finally {
            AfarMobileNativeClient.zeroize(raw)
        }
    }
}
