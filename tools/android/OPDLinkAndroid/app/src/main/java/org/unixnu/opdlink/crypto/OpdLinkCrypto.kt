// SPDX-License-Identifier: BSD-2-Clause-Patent
package org.unixnu.opdlink.crypto

import java.math.BigInteger
import java.nio.ByteBuffer
import java.security.MessageDigest
import java.security.SecureRandom
import java.util.Locale
import javax.crypto.Cipher
import javax.crypto.Mac
import javax.crypto.spec.GCMParameterSpec
import javax.crypto.spec.SecretKeySpec

/**
 * Pure RFC 7748 X25519 + RFC 5869 HKDF-SHA256 + 6-digit SAS + AES-256-GCM directional
 * anti-replay session cipher, bit-for-bit interoperable with Apple CryptoKit in OPDPhoneLinkCrypto.swift.
 */
object X25519 {
    private val P: BigInteger = BigInteger.ONE.shiftLeft(255).subtract(BigInteger.valueOf(19))
    private val A24: BigInteger = BigInteger.valueOf(121665)
    private val BASE_POINT = ByteArray(32).apply { this[0] = 9 }
    private val rng = SecureRandom()

    fun generatePrivateKey(): ByteArray {
        val k = ByteArray(32)
        rng.nextBytes(k)
        k[0] = (k[0].toInt() and 248).toByte()
        k[31] = (k[31].toInt() and 127).toByte()
        k[31] = (k[31].toInt() or 64).toByte()
        return k
    }

    fun publicKeyFromPrivate(privateKey: ByteArray): ByteArray = scalarMult(privateKey, BASE_POINT)

    fun scalarMult(scalar: ByteArray, uBytes: ByteArray): ByteArray {
        require(scalar.size == 32 && uBytes.size == 32) { "X25519 keys must be 32 bytes" }
        val k = decodeScalar25519(scalar)
        val u = decodeUCoordinate(uBytes)
        var x2 = BigInteger.ONE
        var z2 = BigInteger.ZERO
        var x3 = u
        var z3 = BigInteger.ONE
        var swap = 0

        for (t in 254 downTo 0) {
            val kt = if (k.testBit(t)) 1 else 0
            swap = swap xor kt
            if (swap != 0) {
                val tx = x2; x2 = x3; x3 = tx
                val tz = z2; z2 = z3; z3 = tz
            }
            swap = kt

            val a = x2.add(z2).mod(P)
            val aa = a.multiply(a).mod(P)
            val b = x2.subtract(z2).mod(P)
            val bb = b.multiply(b).mod(P)
            val e = aa.subtract(bb).mod(P)
            val c = x3.add(z3).mod(P)
            val d = x3.subtract(z3).mod(P)
            val da = d.multiply(a).mod(P)
            val cb = c.multiply(b).mod(P)
            x3 = da.add(cb).mod(P).let { it.multiply(it).mod(P) }
            z3 = u.multiply(da.subtract(cb).mod(P).let { it.multiply(it).mod(P) }).mod(P)
            x2 = aa.multiply(bb).mod(P)
            z2 = e.multiply(aa.add(A24.multiply(e)).mod(P)).mod(P)
        }
        if (swap != 0) {
            val tx = x2; x2 = x3; x3 = tx
            val tz = z2; z2 = z3; z3 = tz
        }
        val res = x2.multiply(z2.modPow(P.subtract(BigInteger.TWO), P)).mod(P)
        return encodeUCoordinate(res)
    }

    private fun decodeScalar25519(k: ByteArray): BigInteger {
        val c = k.copyOf()
        c[0] = (c[0].toInt() and 248).toByte()
        c[31] = (c[31].toInt() and 127).toByte()
        c[31] = (c[31].toInt() or 64).toByte()
        return littleEndianToBigInt(c)
    }

    private fun decodeUCoordinate(u: ByteArray): BigInteger {
        val c = u.copyOf()
        c[31] = (c[31].toInt() and 127).toByte()
        return littleEndianToBigInt(c).mod(P)
    }

    private fun littleEndianToBigInt(b: ByteArray): BigInteger {
        val rev = ByteArray(b.size)
        for (i in b.indices) rev[i] = b[b.size - 1 - i]
        return BigInteger(1, rev)
    }

    private fun encodeUCoordinate(v: BigInteger): ByteArray {
        val out = ByteArray(32)
        val be = v.mod(P).toByteArray()
        for (i in 0 until 32) {
            val beIdx = be.size - 1 - i
            out[i] = if (beIdx >= 0) be[beIdx] else 0
        }
        return out
    }
}

object OpdLinkCrypto {
    private val MASTER_INFO = "OPDLink-v1-master".toByteArray(Charsets.UTF_8)
    private val PAD_TO_PHONE_INFO = "OPDLink-v1-pad-to-phone".toByteArray(Charsets.UTF_8)
    private val PHONE_TO_PAD_INFO = "OPDLink-v1-phone-to-pad".toByteArray(Charsets.UTF_8)
    val DIR_PAD_TO_PHONE = "PAD>".toByteArray(Charsets.UTF_8)
    val DIR_PHONE_TO_PAD = "PHN>".toByteArray(Charsets.UTF_8)
    private val rng = SecureRandom()

    fun randomBytes(count: Int): ByteArray = ByteArray(count).also { rng.nextBytes(it) }

    fun hkdfSha256(ikm: ByteArray, salt: ByteArray, info: ByteArray, length: Int = 32): ByteArray {
        val mac = Mac.getInstance("HmacSHA256")
        val actualSalt = if (salt.isEmpty()) ByteArray(32) else salt
        mac.init(SecretKeySpec(actualSalt, "HmacSHA256"))
        val prk = mac.doFinal(ikm)

        val out = ByteArray(length)
        var t = ByteArray(0)
        var offset = 0
        var counter: Byte = 1
        while (offset < length) {
            mac.init(SecretKeySpec(prk, "HmacSHA256"))
            mac.update(t)
            mac.update(info)
            mac.update(counter)
            t = mac.doFinal()
            val take = minOf(t.size, length - offset)
            System.arraycopy(t, 0, out, offset, take)
            offset += take
            counter++
        }
        return out
    }

    fun deriveMasterKey(myPrivateKey: ByteArray, peerPublicKey: ByteArray, salt: ByteArray): ByteArray {
        val shared = X25519.scalarMult(myPrivateKey, peerPublicKey)
        return hkdfSha256(shared, salt, MASTER_INFO, 32)
    }

    fun computeSasCode(masterKey: ByteArray, padPublicKey: ByteArray, phonePublicKey: ByteArray): String {
        val md = MessageDigest.getInstance("SHA-256")
        md.update(masterKey)
        md.update(padPublicKey)
        md.update(phonePublicKey)
        val d = md.digest()
        val top20 = ((d[0].toInt() and 0xFF) shl 12) or ((d[1].toInt() and 0xFF) shl 4) or ((d[2].toInt() and 0xFF) ushr 4)
        return String.format(Locale.US, "%06d", top20 % 1_000_000)
    }

    fun deriveSessionKeys(masterKey: ByteArray, sessionNonce: ByteArray, isPadRole: Boolean): Pair<ByteArray, ByteArray> {
        require(sessionNonce.size == 16) { "sessionNonce must be 16 bytes" }
        val p2ph = hkdfSha256(masterKey, sessionNonce, PAD_TO_PHONE_INFO, 32)
        val ph2p = hkdfSha256(masterKey, sessionNonce, PHONE_TO_PAD_INFO, 32)
        return if (isPadRole) Pair(p2ph, ph2p) else Pair(ph2p, p2ph)
    }

    fun sha256HexPrefix(text: String, bytes: Int = 8): String {
        val d = MessageDigest.getInstance("SHA-256").digest(text.toByteArray(Charsets.UTF_8))
        val sb = StringBuilder(bytes * 2)
        for (i in 0 until minOf(bytes, d.size)) {
            sb.append(String.format(Locale.US, "%02x", d[i].toInt() and 0xFF))
        }
        return sb.toString()
    }
}

class OpdLinkCipherSession(masterKey: ByteArray, sessionNonce: ByteArray, val isPadRole: Boolean) {
    private val txKey: SecretKeySpec
    private val rxKey: SecretKeySpec
    private var txCounter: Long = 0
    private var lastRxCounter: Long = 0

    init {
        val (tx, rx) = OpdLinkCrypto.deriveSessionKeys(masterKey, sessionNonce, isPadRole)
        txKey = SecretKeySpec(tx, "AES")
        rxKey = SecretKeySpec(rx, "AES")
    }

    private fun makeNonce(dir4: ByteArray, counter: Long): ByteArray {
        val bb = ByteBuffer.allocate(12)
        bb.put(dir4)
        bb.putLong(counter)
        return bb.array()
    }

    @Synchronized
    fun encrypt(plaintext: ByteArray): ByteArray {
        txCounter += 1
        val ctr = txCounter
        val dir = if (isPadRole) OpdLinkCrypto.DIR_PAD_TO_PHONE else OpdLinkCrypto.DIR_PHONE_TO_PAD
        val cipher = Cipher.getInstance("AES/GCM/NoPadding")
        cipher.init(Cipher.ENCRYPT_MODE, txKey, GCMParameterSpec(128, makeNonce(dir, ctr)))
        val sealed = cipher.doFinal(plaintext) // ciphertext || 16B tag
        val out = ByteBuffer.allocate(8 + sealed.size)
        out.putLong(ctr)
        out.put(sealed)
        return out.array()
    }

    @Synchronized
    fun decrypt(wire: ByteArray): ByteArray {
        require(wire.size >= 24) { "truncated ciphertext" }
        val ctr = ByteBuffer.wrap(wire, 0, 8).long
        if (ctr <= lastRxCounter) {
            throw SecurityException("replay detected counter=$ctr last=$lastRxCounter")
        }
        val dir = if (isPadRole) OpdLinkCrypto.DIR_PHONE_TO_PAD else OpdLinkCrypto.DIR_PAD_TO_PHONE
        val cipher = Cipher.getInstance("AES/GCM/NoPadding")
        cipher.init(Cipher.DECRYPT_MODE, rxKey, GCMParameterSpec(128, makeNonce(dir, ctr)))
        val plain = cipher.doFinal(wire, 8, wire.size - 8)
        lastRxCounter = ctr
        return plain
    }
}
