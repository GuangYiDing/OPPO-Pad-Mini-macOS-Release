// SPDX-License-Identifier: BSD-2-Clause-Patent
package org.unixnu.opdlink.protocol

import java.io.ByteArrayOutputStream
import java.net.URLDecoder
import java.util.Base64
import java.util.UUID

object OpdLinkConstants {
    const val PROTOCOL_VERSION: Byte = 1
    val SERVICE_UUID: UUID = UUID.fromString("8A3E0001-4F9C-4E12-9B31-0D2515000001")
    val TELEMETRY_CHAR_UUID: UUID = UUID.fromString("8A3E0002-4F9C-4E12-9B31-0D2515000001")
    val CONTROL_CHAR_UUID: UUID = UUID.fromString("8A3E0003-4F9C-4E12-9B31-0D2515000001")
    val EVENT_STREAM_CHAR_UUID: UUID = UUID.fromString("8A3E0004-4F9C-4E12-9B31-0D2515000001")

    const val FRAG_HEADER_SIZE = 8
    const val MAX_FRAGMENTS = 32
    const val DEFAULT_SOCKS_PORT = 10808
    const val DEFAULT_HTTP_PORT = 10809
    const val DEFAULT_TLS_PORT = 10810

    const val CAP_BLE_TELEMETRY = 1 shl 0
    const val CAP_LOCAL_ONLY_HOTSPOT = 1 shl 1
    const val CAP_NATIVE_L3_TETHER = 1 shl 2
    const val CAP_NOTIF_SYNC = 1 shl 3
    const val CAP_NOTIF_DISMISS = 1 shl 4
    const val CAP_CLIPBOARD_SYNC = 1 shl 5
    const val CAP_LOCAL_TLS = 1 shl 6
}

enum class OpdMsgType(val code: Byte) {
    HELLO(0x01),
    CTRL_REQ(0x02),
    CTRL_RSP(0x03),
    OTP(0x10),
    NOTIF(0x11),
    NOTIF_DISMISS(0x12),
    CLIPBOARD(0x13);

    companion object {
        fun fromCode(b: Byte): OpdMsgType? = entries.firstOrNull { it.code == b }
    }
}

data class PairingUri(
    val version: Int,
    val padIdHex: String,
    val padPublicKey: ByteArray,
    val salt: ByteArray,
    val tcpPort: Int,
    val hostHint: String? = null
) {
    companion object {
        fun parse(uri: String): PairingUri? {
            if (!uri.startsWith("opdlink://pair?")) return null
            val query = uri.substringAfter("?")
            val params = mutableMapOf<String, String>()
            for (part in query.split("&")) {
                val eq = part.indexOf('=')
                if (eq > 0) {
                    val k = part.substring(0, eq)
                    val v = URLDecoder.decode(part.substring(eq + 1), "UTF-8")
                    params[k] = v
                }
            }
            val ver = params["v"]?.toIntOrNull() ?: return null
            if (ver != OpdLinkConstants.PROTOCOL_VERSION.toInt()) return null
            val id = params["id"]?.lowercase() ?: return null
            if (id.length != 12 || !id.all { it in '0'..'9' || it in 'a'..'f' }) return null
            val pk = base64UrlDecode(params["pk"] ?: return null) ?: return null
            val salt = base64UrlDecode(params["salt"] ?: return null) ?: return null
            val port = params["port"]?.toIntOrNull() ?: return null
            if (pk.size != 32 || salt.size != 16 || port !in 1..65535) return null
            return PairingUri(ver, id, pk, salt, port, params["host"])
        }
    }
}

fun base64UrlEncode(bytes: ByteArray): String =
    Base64.getUrlEncoder().withoutPadding().encodeToString(bytes)

fun base64UrlDecode(text: String): ByteArray? = try {
    Base64.getUrlDecoder().decode(text)
} catch (_: IllegalArgumentException) {
    null
}

// 8-byte BLE fragment codec matching OPDPhoneLinkCore.swift 1:1
object BleFragmentCodec {
    fun encode(msgType: OpdMsgType, msgId: Int, payload: ByteArray, maxPacketSize: Int = 244): List<ByteArray> {
        require(maxPacketSize > OpdLinkConstants.FRAG_HEADER_SIZE) { "MTU too small" }
        val maxSlice = maxPacketSize - OpdLinkConstants.FRAG_HEADER_SIZE
        val fragCnt = maxOf(1, (payload.size + maxSlice - 1) / maxSlice)
        require(fragCnt <= OpdLinkConstants.MAX_FRAGMENTS) { "Payload exceeds 32 fragments" }

        val out = ArrayList<ByteArray>(fragCnt)
        for (idx in 0 until fragCnt) {
            val start = idx * maxSlice
            val end = minOf(payload.size, start + maxSlice)
            val sliceLen = maxOf(0, end - start)
            val pkt = ByteArray(OpdLinkConstants.FRAG_HEADER_SIZE + sliceLen)
            pkt[0] = OpdLinkConstants.PROTOCOL_VERSION
            pkt[1] = msgType.code
            pkt[2] = (msgId and 0xFF).toByte()
            pkt[3] = ((msgId ushr 8) and 0xFF).toByte()
            pkt[4] = idx.toByte()
            pkt[5] = fragCnt.toByte()
            pkt[6] = (sliceLen and 0xFF).toByte()
            pkt[7] = ((sliceLen ushr 8) and 0xFF).toByte()
            if (sliceLen > 0) {
                System.arraycopy(payload, start, pkt, OpdLinkConstants.FRAG_HEADER_SIZE, sliceLen)
            }
            out.add(pkt)
        }
        return out
    }
}

data class AssembledBleMessage(val msgType: OpdMsgType, val msgId: Int, val payload: ByteArray)

class BleFragmentReassembler(private val maxSlots: Int = 16, private val staleMs: Long = 10_000L) {
    private class Slot(val msgType: OpdMsgType, val fragCnt: Int, val createdMs: Long) {
        val parts = HashMap<Int, ByteArray>()
    }

    private val slots = HashMap<Int, Slot>()

    @Synchronized
    fun ingest(packet: ByteArray, nowMs: Long = System.currentTimeMillis()): AssembledBleMessage? {
        prune(nowMs)
        if (packet.size < OpdLinkConstants.FRAG_HEADER_SIZE) return null
        if (packet[0] != OpdLinkConstants.PROTOCOL_VERSION) return null
        val mt = OpdMsgType.fromCode(packet[1]) ?: return null
        val msgId = (packet[2].toInt() and 0xFF) or ((packet[3].toInt() and 0xFF) shl 8)
        val fIdx = packet[4].toInt() and 0xFF
        val fCnt = packet[5].toInt() and 0xFF
        val fLen = (packet[6].toInt() and 0xFF) or ((packet[7].toInt() and 0xFF) shl 8)
        if (fCnt !in 1..OpdLinkConstants.MAX_FRAGMENTS || fIdx >= fCnt) return null
        if (fLen != packet.size - OpdLinkConstants.FRAG_HEADER_SIZE) return null

        val slice = packet.copyOfRange(OpdLinkConstants.FRAG_HEADER_SIZE, packet.size)
        if (fCnt == 1) {
            slots.remove(msgId)
            return AssembledBleMessage(mt, msgId, slice)
        }

        val slot = slots.getOrPut(msgId) {
            if (slots.size >= maxSlots) {
                val oldestKey = slots.entries.minByOrNull { it.value.createdMs }?.key
                if (oldestKey != null) slots.remove(oldestKey)
            }
            Slot(mt, fCnt, nowMs)
        }
        if (slot.msgType != mt || slot.fragCnt != fCnt) {
            slots.remove(msgId)
            return null
        }
        slot.parts[fIdx] = slice
        if (slot.parts.size == fCnt) {
            val baos = ByteArrayOutputStream()
            for (i in 0 until fCnt) {
                val p = slot.parts[i] ?: run {
                    slots.remove(msgId)
                    return null
                }
                baos.write(p)
            }
            slots.remove(msgId)
            return AssembledBleMessage(mt, msgId, baos.toByteArray())
        }
        return null
    }

    @Synchronized
    fun prune(nowMs: Long) {
        val it = slots.entries.iterator()
        while (it.hasNext()) {
            if (nowMs - it.next().value.createdMs > staleMs) {
                it.remove()
            }
        }
    }

    @Synchronized
    fun reset() = slots.clear()
}

// 8-byte compact BLE TELEMETRY payload matching OPDPhoneTelemetry.encodeBinary() 1:1
data class PhoneTelemetry(
    val batteryPct: Int,
    val charging: Boolean,
    val netTypeCode: Int, // 0=none, 1=4G, 2=5G, 3=wifi
    val signalBars: Int,  // 0..4
    val hotspotModeCode: Int, // 0=off, 1=local_proxy, 2=native_l3
    val capabilities: Int
) {
    fun encodeBinary(): ByteArray {
        val out = ByteArray(8)
        out[0] = OpdLinkConstants.PROTOCOL_VERSION
        out[1] = if (batteryPct in 0..100) batteryPct.toByte() else 0xFF.toByte()
        val flags = (if (charging) 1 else 0) or ((netTypeCode and 0x7) shl 1) or ((signalBars.coerceIn(0, 4) and 0x7) shl 4)
        out[2] = flags.toByte()
        out[3] = hotspotModeCode.toByte()
        out[4] = (capabilities and 0xFF).toByte()
        out[5] = ((capabilities ushr 8) and 0xFF).toByte()
        out[6] = ((capabilities ushr 16) and 0xFF).toByte()
        out[7] = ((capabilities ushr 24) and 0xFF).toByte()
        return out
    }
}

// Binary TCP frame codec matching OPDLinkLocalServer ("OP" + ver + msgType + u32_be len + payload)
object TcpFrameCodec {
    fun encode(msgType: OpdMsgType, payload: ByteArray): ByteArray {
        val out = ByteArray(8 + payload.size)
        out[0] = 0x4F // 'O'
        out[1] = 0x50 // 'P'
        out[2] = OpdLinkConstants.PROTOCOL_VERSION
        out[3] = msgType.code
        val len = payload.size
        out[4] = ((len ushr 24) and 0xFF).toByte()
        out[5] = ((len ushr 16) and 0xFF).toByte()
        out[6] = ((len ushr 8) and 0xFF).toByte()
        out[7] = (len and 0xFF).toByte()
        System.arraycopy(payload, 0, out, 8, payload.size)
        return out
    }
}
