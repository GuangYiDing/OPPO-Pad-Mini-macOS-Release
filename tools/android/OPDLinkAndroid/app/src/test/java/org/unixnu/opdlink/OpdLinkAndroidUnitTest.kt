// SPDX-License-Identifier: BSD-2-Clause-Patent
package org.unixnu.opdlink

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.unixnu.opdlink.crypto.OpdLinkCipherSession
import org.unixnu.opdlink.crypto.OpdLinkCrypto
import org.unixnu.opdlink.crypto.X25519
import org.unixnu.opdlink.net.LocalProxyServer
import org.unixnu.opdlink.otp.OpdOtpExtractor
import org.unixnu.opdlink.protocol.BleFragmentCodec
import org.unixnu.opdlink.protocol.BleFragmentReassembler
import org.unixnu.opdlink.protocol.OpdMsgType
import org.unixnu.opdlink.protocol.PairingUri
import org.unixnu.opdlink.protocol.PhoneTelemetry
import org.unixnu.opdlink.protocol.base64UrlEncode
import java.io.DataInputStream
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import kotlin.concurrent.thread

class OpdLinkAndroidUnitTest {

    private fun hexToBytes(hex: String): ByteArray =
        ByteArray(hex.length / 2) { i -> hex.substring(i * 2, i * 2 + 2).toInt(16).toByte() }

    private fun bytesToHex(b: ByteArray): String = b.joinToString("") { "%02x".format(it) }

    @Test
    fun testRfc7748X25519TestVector() {
        // RFC 7748 §6.1 official Alice/Bob test vector
        val alicePriv = hexToBytes("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a")
        val alicePubExp = "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a"
        val bobPriv = hexToBytes("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb")
        val bobPubExp = "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f"
        val sharedExp = "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742"

        val alicePub = X25519.publicKeyFromPrivate(alicePriv)
        val bobPub = X25519.publicKeyFromPrivate(bobPriv)
        assertEquals(alicePubExp, bytesToHex(alicePub))
        assertEquals(bobPubExp, bytesToHex(bobPub))
        assertEquals(sharedExp, bytesToHex(X25519.scalarMult(alicePriv, bobPub)))
        assertEquals(sharedExp, bytesToHex(X25519.scalarMult(bobPriv, alicePub)))
    }

    @Test
    fun testHkdfSasAndAesGcmAntiReplay() {
        val padPriv = X25519.generatePrivateKey()
        val padPub = X25519.publicKeyFromPrivate(padPriv)
        val phonePriv = X25519.generatePrivateKey()
        val phonePub = X25519.publicKeyFromPrivate(phonePriv)
        val salt = OpdLinkCrypto.randomBytes(16)

        val uri = "opdlink://pair?v=1&id=001122334455&pk=${base64UrlEncode(padPub)}&salt=${base64UrlEncode(salt)}&port=18615&host=192.0.2.11"
        val parsed = PairingUri.parse(uri)
        assertNotNull(parsed)
        assertEquals("001122334455", parsed!!.padIdHex)
        assertArrayEquals(padPub, parsed.padPublicKey)

        val kPad = OpdLinkCrypto.deriveMasterKey(padPriv, phonePub, salt)
        val kPhone = OpdLinkCrypto.deriveMasterKey(phonePriv, padPub, salt)
        assertArrayEquals(kPad, kPhone)

        val sas1 = OpdLinkCrypto.computeSasCode(kPad, padPub, phonePub)
        val sas2 = OpdLinkCrypto.computeSasCode(kPhone, padPub, phonePub)
        assertEquals(sas1, sas2)
        assertEquals(6, sas1.length)

        val nonce = OpdLinkCrypto.randomBytes(16)
        val padSess = OpdLinkCipherSession(kPad, nonce, isPadRole = true)
        val phoneSess = OpdLinkCipherSession(kPhone, nonce, isPadRole = false)

        val msg = """{"cmd":"CMD_START_NET","prefer":"auto"}""".toByteArray()
        val wire = padSess.encrypt(msg)
        assertArrayEquals(msg, phoneSess.decrypt(wire))

        // Replay must throw SecurityException
        var replayed = false
        try {
            phoneSess.decrypt(wire)
        } catch (_: SecurityException) {
            replayed = true
        }
        assertTrue("replay must be rejected", replayed)
    }

    @Test
    fun testBleFragmentationAndTelemetry() {
        val payload = ByteArray(700) { (it * 17 + 3).toByte() }
        val pkts = BleFragmentCodec.encode(OpdMsgType.NOTIF, 99, payload, maxPacketSize = 100)
        assertEquals(8, pkts.size)
        val re = BleFragmentReassembler()
        var out = re.ingest(pkts.last())
        assertNull(out)
        for (i in 0 until pkts.size - 1) {
            out = re.ingest(pkts[i])
        }
        assertNotNull(out)
        assertEquals(OpdMsgType.NOTIF, out!!.msgType)
        assertArrayEquals(payload, out.payload)

        val tel = PhoneTelemetry(85, true, 2, 4, 1, 0x3B).encodeBinary()
        assertEquals(8, tel.size)
        assertEquals(1.toByte(), tel[0])
        assertEquals(85.toByte(), tel[1])
    }

    @Test
    fun testOtpExtractor() {
        val m1 = OpdOtpExtractor.extract("【中国移动】您的验证码是482910，5分钟内有效。")
        assertEquals("482910", m1?.code)
        assertEquals("中国移动", m1?.sender)

        val m2 = OpdOtpExtractor.extract("Your Apple Account verification code is: 604-819.")
        assertEquals("604819", m2?.code)

        assertNull(OpdOtpExtractor.extract("【招商银行】您尾号4829的银行卡消费人民币1280.00元，余额9500元。"))
        assertNull(OpdOtpExtractor.extract("【顺丰速运】您的快递运单号 88392019 已派送，电话 13812345678。"))
        // Parity checks with Swift OPDOtpExtractor: YYYYMMDD date, HH:MM time, 扣款/分钟 exclusions
        assertNull(OpdOtpExtractor.extract("您的验证码有效期截至 20261221，请于 14:30 前处理扣款 1999 元。"))
        val m3 = OpdOtpExtractor.extract("【支付宝】20261221 14:30 登录校验码：519204，5分钟内有效，请勿泄露。")
        assertEquals("519204", m3?.code)
    }

    @Test
    fun testLocaleSafetyAndIpv6ProxyParser() {
        val prevLocale = java.util.Locale.getDefault()
        try {
            java.util.Locale.setDefault(java.util.Locale("ar", "EG"))
            val mk = ByteArray(32) { it.toByte() }
            val pk1 = ByteArray(32) { (it + 1).toByte() }
            val pk2 = ByteArray(32) { (it + 2).toByte() }
            val sas = OpdLinkCrypto.computeSasCode(mk, pk1, pk2)
            assertTrue("SAS must use ASCII digits under Arabic locale, got $sas", sas.matches(Regex("^[0-9]{6}$")))
            val h = OpdLinkCrypto.sha256HexPrefix("hello")
            assertTrue("hex prefix must be ASCII hex, got $h", h.matches(Regex("^[0-9a-f]{16}$")))
        } finally {
            java.util.Locale.setDefault(prevLocale)
        }

        assertEquals(Pair("::1", 443), LocalProxyServer.parseHostPort("[::1]:443"))
        assertEquals(Pair("2001:db8::1", 8443), LocalProxyServer.parseHostPort("[2001:db8::1]:8443"))
        assertEquals(Pair("example.com", 443), LocalProxyServer.parseHostPort("example.com:443"))
        assertEquals(Pair("example.com", 443), LocalProxyServer.parseHostPort("example.com", 443))
        assertNull(LocalProxyServer.parseHostPort("[bad-ipv6"))

        // MTU=23 default BLE fragmentation round-trip (12B payload per chunk)
        val payload = ByteArray(95) { (it * 7 + 1).toByte() }
        val pkts = BleFragmentCodec.encode(OpdMsgType.HELLO, 7, payload, maxPacketSize = 20)
        assertTrue(pkts.all { it.size <= 20 })
        val re = BleFragmentReassembler()
        var out = re.ingest(pkts.first())
        for (i in 1 until pkts.size) out = re.ingest(pkts[i])
        assertNotNull(out)
        assertArrayEquals(payload, out!!.payload)
    }

    @Test
    fun testCustomDnsResolverAndActivityCallbackInProxy() {
        val echoSrv = ServerSocket(0, 8, InetAddress.getLoopbackAddress())
        val echoPort = echoSrv.localPort
        val echoThread = thread {
            try {
                echoSrv.accept().use { sock ->
                    val data = sock.getInputStream().readBytes() // tests clean half-close EOF!
                    sock.getOutputStream().write("OK:".toByteArray() + data)
                    sock.getOutputStream().flush()
                }
            } catch (_: Exception) {
            }
        }
        var resolvedHost: String? = null
        var activityCount = 0
        val proxy = LocalProxyServer(
            socksPort = 0,
            httpPort = 0,
            bindAddress = InetAddress.getLoopbackAddress(),
            dnsResolver = { host ->
                resolvedHost = host
                InetAddress.getLoopbackAddress()
            },
            onActivity = { activityCount++ }
        )
        proxy.start()
        try {
            Socket("127.0.0.1", proxy.actualHttpPort).use { s ->
                val out = s.getOutputStream()
                val inp = s.getInputStream()
                out.write("CONNECT custom.cell.test:$echoPort HTTP/1.1\r\nHost: custom.cell.test:$echoPort\r\n\r\n".toByteArray())
                out.flush()
                val hdrBuf = ByteArray(128)
                val hn = inp.read(hdrBuf)
                assertTrue(String(hdrBuf, 0, hn).contains("200 Connection Established"))
                out.write("PING".toByteArray())
                out.flush()
                s.shutdownOutput() // half-close client write side, expect full upstream response!
                val resp = inp.readBytes()
                assertEquals("OK:PING", String(resp))
            }
            assertEquals("custom.cell.test", resolvedHost)
            assertTrue("expected onActivity callback to fire", activityCount > 0)
        } finally {
            proxy.stop()
            echoSrv.close()
            echoThread.join(1000)
        }
    }

    @Test
    fun testLocalSocks5AndHttpConnectProxy() {
        // Spin up a local echo server and forward through LocalProxyServer
        val echoSrv = ServerSocket(0, 8, InetAddress.getLoopbackAddress())
        val echoPort = echoSrv.localPort
        val echoThread = thread {
            try {
                while (!echoSrv.isClosed) {
                    val s = echoSrv.accept()
                    thread {
                        s.use { sock ->
                            val buf = ByteArray(64)
                            val n = sock.getInputStream().read(buf)
                            if (n > 0) {
                                sock.getOutputStream().write(buf, 0, n)
                                sock.getOutputStream().flush()
                            }
                        }
                    }
                }
            } catch (_: Exception) {
            }
        }

        val proxy = LocalProxyServer(socksPort = 0, httpPort = 0, bindAddress = InetAddress.getLoopbackAddress())
        proxy.start()
        try {
            // 1. Test SOCKS5 CONNECT -> 127.0.0.1:echoPort
            Socket("127.0.0.1", proxy.actualSocksPort).use { s ->
                val out = s.getOutputStream()
                val inp = DataInputStream(s.getInputStream())
                out.write(byteArrayOf(0x05, 0x01, 0x00))
                out.flush()
                assertEquals(5, inp.readUnsignedByte())
                assertEquals(0, inp.readUnsignedByte())

                out.write(byteArrayOf(
                    0x05, 0x01, 0x00, 0x01,
                    127, 0, 0, 1,
                    ((echoPort ushr 8) and 0xFF).toByte(), (echoPort and 0xFF).toByte()
                ))
                out.flush()
                val rep = ByteArray(10)
                inp.readFully(rep)
                assertEquals(0.toByte(), rep[1])

                out.write("HELLO".toByteArray())
                out.flush()
                val got = ByteArray(5)
                inp.readFully(got)
                assertEquals("HELLO", String(got))
            }

            // 2. Test HTTP CONNECT -> 127.0.0.1:echoPort
            Socket("127.0.0.1", proxy.actualHttpPort).use { s ->
                val out = s.getOutputStream()
                val inp = s.getInputStream()
                out.write("CONNECT 127.0.0.1:$echoPort HTTP/1.1\r\nHost: 127.0.0.1:$echoPort\r\n\r\n".toByteArray())
                out.flush()
                val hdrBuf = ByteArray(128)
                val hn = inp.read(hdrBuf)
                assertTrue(String(hdrBuf, 0, hn).contains("200 Connection Established"))
                out.write("WORLD".toByteArray())
                out.flush()
                val got = ByteArray(5)
                val gn = inp.read(got)
                assertEquals("WORLD", String(got, 0, gn))
            }
        } finally {
            proxy.stop()
            echoSrv.close()
            echoThread.join(1000)
        }
    }
}
