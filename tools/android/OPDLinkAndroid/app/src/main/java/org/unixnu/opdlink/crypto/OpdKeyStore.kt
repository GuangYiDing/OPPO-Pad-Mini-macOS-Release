// SPDX-License-Identifier: BSD-2-Clause-Patent
package org.unixnu.opdlink.crypto

import android.content.Context
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import org.unixnu.opdlink.protocol.base64UrlDecode
import org.unixnu.opdlink.protocol.base64UrlEncode
import java.security.KeyStore
import java.util.Locale
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

/**
 * Hardware-backed Android Keystore wrapper for OPDLink paired master keys (docs/38 §3.1).
 */
class OpdKeyStore(context: Context) {
    private val prefs = context.getSharedPreferences("opdlink_secure_v1", Context.MODE_PRIVATE)
    private val keyAlias = "opdlink_wrap_key_v1"

    private fun getOrCreateWrapKey(): SecretKey {
        val ks = KeyStore.getInstance("AndroidKeyStore").apply { load(null) }
        (ks.getKey(keyAlias, null) as? SecretKey)?.let { return it }
        val gen = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, "AndroidKeyStore")
        val spec = KeyGenParameterSpec.Builder(
            keyAlias,
            KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT
        )
            .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
            .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
            .setKeySize(256)
            .build()
        gen.init(spec)
        return gen.generateKey()
    }

    fun saveMasterKey(padIdHex: String, masterKey: ByteArray, padHost: String?, padPort: Int, sas: String) {
        val cipher = Cipher.getInstance("AES/GCM/NoPadding")
        cipher.init(Cipher.ENCRYPT_MODE, getOrCreateWrapKey())
        val ct = cipher.doFinal(masterKey)
        val iv = cipher.iv
        prefs.edit()
            .putString("pad_id", padIdHex)
            .putString("mk_iv", base64UrlEncode(iv))
            .putString("mk_ct", base64UrlEncode(ct))
            .putString("pad_host", padHost ?: "")
            .putInt("pad_port", padPort)
            .putString("sas", sas)
            .apply()
    }

    fun loadMasterKey(): ByteArray? {
        val ivStr = prefs.getString("mk_iv", null) ?: return null
        val ctStr = prefs.getString("mk_ct", null) ?: return null
        val iv = base64UrlDecode(ivStr) ?: return null
        val ct = base64UrlDecode(ctStr) ?: return null
        return try {
            val cipher = Cipher.getInstance("AES/GCM/NoPadding")
            cipher.init(Cipher.DECRYPT_MODE, getOrCreateWrapKey(), GCMParameterSpec(128, iv))
            cipher.doFinal(ct)
        } catch (_: Exception) {
            null
        }
    }

    fun getOrCreateDeviceId(): String {
        prefs.getString("device_id", null)?.let { if (it.isNotEmpty()) return it }
        val fresh = OpdLinkCrypto.randomBytes(6).joinToString("") { String.format(Locale.US, "%02x", it.toInt() and 0xFF) }
        prefs.edit().putString("device_id", fresh).apply()
        return fresh
    }

    fun pairedPadId(): String? = prefs.getString("pad_id", null)
    fun pairedPadHost(): String? = prefs.getString("pad_host", null)?.takeIf { it.isNotEmpty() }
    fun pairedPadPort(): Int = prefs.getInt("pad_port", 18615)
    fun pairedSas(): String? = prefs.getString("sas", null)

    fun clearPairing() {
        prefs.edit().remove("pad_id").remove("mk_iv").remove("mk_ct").remove("sas").apply()
    }
}
