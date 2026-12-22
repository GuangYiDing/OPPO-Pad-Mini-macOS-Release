// SPDX-License-Identifier: BSD-2-Clause-Patent
package org.unixnu.opdlink.net

import java.io.BufferedInputStream
import java.io.DataInputStream
import java.io.InputStream
import java.io.OutputStream
import java.net.BindException
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.ServerSocket
import java.net.Socket
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import javax.net.SocketFactory

/**
 * Lightweight zero-dependency SOCKS5 (RFC 1928) + HTTP CONNECT proxy forwarder
 * for Mode A-1 (rootless WifiManager.startLocalOnlyHotspot, docs/38 PL2.3).
 *
 * Accepts BOTH an upstream SocketFactory AND a DNS resolver (e.g. cellularNetwork::getByName)
 * so both DNS lookup and TCP egress bind cleanly to 4G/5G cellular rather than looping back
 * to the local hotspot Wi-Fi interface.
 */
class LocalProxyServer(
    private val socksPort: Int = 10808,
    private val httpPort: Int = 10809,
    private val bindAddress: InetAddress? = null,
    private val upstreamSocketFactory: SocketFactory = SocketFactory.getDefault(),
    private val dnsResolver: (String) -> InetAddress = { InetAddress.getByName(it) },
    private val onActivity: (() -> Unit)? = null
) {
    private val running = AtomicBoolean(false)
    private var socksServer: ServerSocket? = null
    private var httpServer: ServerSocket? = null
    private var pool: ExecutorService? = null

    val actualSocksPort: Int get() = socksServer?.localPort ?: socksPort
    val actualHttpPort: Int get() = httpServer?.localPort ?: httpPort

    private fun openServerSocket(preferredPort: Int): ServerSocket {
        return try {
            ServerSocket(preferredPort, 64, bindAddress)
        } catch (_: BindException) {
            if (preferredPort == 0) throw BindException("ephemeral bind failed")
            ServerSocket(0, 64, bindAddress)
        }
    }

    fun start() {
        if (!running.compareAndSet(false, true)) return
        val exec = Executors.newCachedThreadPool()
        pool = exec

        try {
            socksServer = openServerSocket(socksPort)
            httpServer = openServerSocket(httpPort)
        } catch (e: Exception) {
            stop()
            throw e
        }

        exec.execute { acceptLoop(socksServer!!, isSocks = true) }
        exec.execute { acceptLoop(httpServer!!, isSocks = false) }
    }

    fun stop() {
        if (!running.compareAndSet(true, false)) return
        try { socksServer?.close() } catch (_: Exception) {}
        try { httpServer?.close() } catch (_: Exception) {}
        socksServer = null
        httpServer = null
        pool?.shutdownNow()
        pool = null
    }

    private fun acceptLoop(srv: ServerSocket, isSocks: Boolean) {
        while (running.get()) {
            val client = try {
                srv.accept()
            } catch (_: Exception) {
                break
            }
            pool?.execute {
                client.use { c ->
                    try {
                        c.tcpNoDelay = true
                        c.soTimeout = 300_000 // 5 min idle timeout for SSH/WebSocket/long-poll
                        if (isSocks) handleSocks5(c) else handleHttp(c)
                    } catch (_: Exception) {
                    }
                }
            }
        }
    }

    private fun handleSocks5(client: Socket) {
        val inp = DataInputStream(BufferedInputStream(client.getInputStream()))
        val out = client.getOutputStream()

        val ver = inp.readUnsignedByte()
        if (ver != 5) return
        val nMethods = inp.readUnsignedByte()
        val methods = ByteArray(nMethods)
        inp.readFully(methods)
        // Reply: VER=5, METHOD=0 (No Auth)
        out.write(byteArrayOf(0x05, 0x00))
        out.flush()

        val rVer = inp.readUnsignedByte()
        val cmd = inp.readUnsignedByte()
        inp.readUnsignedByte() // RSV
        val atyp = inp.readUnsignedByte()
        if (rVer != 5 || cmd != 1) {
            out.write(byteArrayOf(0x05, 0x07, 0x00, 0x01, 0, 0, 0, 0, 0, 0))
            out.flush()
            return
        }

        val host = when (atyp) {
            1 -> {
                val ip = ByteArray(4)
                inp.readFully(ip)
                InetAddress.getByAddress(ip).hostAddress ?: return
            }
            3 -> {
                val len = inp.readUnsignedByte()
                val domain = ByteArray(len)
                inp.readFully(domain)
                String(domain, Charsets.UTF_8)
            }
            4 -> {
                val ip = ByteArray(16)
                inp.readFully(ip)
                InetAddress.getByAddress(ip).hostAddress ?: return
            }
            else -> return
        }
        val port = inp.readUnsignedShort()

        val upstream = try {
            connectUpstream(host, port)
        } catch (_: Exception) {
            out.write(byteArrayOf(0x05, 0x05, 0x00, 0x01, 0, 0, 0, 0, 0, 0))
            out.flush()
            return
        }
        out.write(byteArrayOf(0x05, 0x00, 0x00, 0x01, 0, 0, 0, 0, 0, 0))
        out.flush()
        upstream.use { up ->
            relayBidirectional(client, inp, out, up)
        }
    }

    private fun handleHttp(client: Socket) {
        val inp = BufferedInputStream(client.getInputStream())
        val out = client.getOutputStream()

        val reqLine = readAsciiLine(inp) ?: return
        val headers = mutableListOf<String>()
        while (true) {
            val line = readAsciiLine(inp) ?: break
            if (line.isEmpty()) break
            headers.add(line)
        }
        val parts = reqLine.split(" ")
        if (parts.size < 3) return
        val method = parts[0].uppercase()
        val target = parts[1]

        if (method == "CONNECT") {
            val (host, port) = parseHostPort(target, defaultPort = 443) ?: return
            val upstream = try {
                connectUpstream(host, port)
            } catch (_: Exception) {
                out.write("HTTP/1.1 502 Bad Gateway\r\n\r\n".toByteArray())
                out.flush()
                return
            }
            out.write("HTTP/1.1 200 Connection Established\r\n\r\n".toByteArray())
            out.flush()
            upstream.use { up ->
                relayBidirectional(client, inp, out, up)
            }
        } else {
            // Plain HTTP proxy request: http://host[:port]/path
            val uri = java.net.URI(target)
            val host = uri.host ?: return
            val port = if (uri.port > 0) uri.port else 80
            val path = (uri.rawPath ?: "/").ifEmpty { "/" } + (uri.rawQuery?.let { "?$it" } ?: "")
            val upstream = connectUpstream(host, port)
            upstream.use { up ->
                val upOut = up.getOutputStream()
                val sb = StringBuilder()
                sb.append("$method $path ${parts[2]}\r\n")
                for (h in headers) {
                    val lower = h.lowercase()
                    if (!lower.startsWith("proxy-") && !lower.startsWith("connection:")) {
                        sb.append("$h\r\n")
                    }
                }
                sb.append("Connection: close\r\n\r\n")
                upOut.write(sb.toString().toByteArray(Charsets.UTF_8))
                upOut.flush()
                relayBidirectional(client, inp, out, up)
            }
        }
    }

    private fun connectUpstream(host: String, port: Int): Socket {
        // Resolve DNS strictly via injected cellular dnsResolver instead of process-default network!
        val resolved = dnsResolver(host)
        val sock = upstreamSocketFactory.createSocket()
        sock.tcpNoDelay = true
        sock.soTimeout = 300_000
        sock.connect(InetSocketAddress(resolved, port), 8_000)
        return sock
    }

    private fun relayBidirectional(client: Socket, cIn: InputStream, cOut: OutputStream, upstream: Socket) {
        val uIn = upstream.getInputStream()
        val uOut = upstream.getOutputStream()
        val t = pool?.submit {
            try {
                copyStream(uIn, cOut)
            } catch (_: Exception) {
            } finally {
                try { client.shutdownOutput() } catch (_: Exception) {}
            }
        }
        try {
            copyStream(cIn, uOut)
        } catch (_: Exception) {
        } finally {
            try { upstream.shutdownOutput() } catch (_: Exception) {}
            try { t?.get() } catch (_: Exception) {}
        }
    }

    private fun copyStream(src: InputStream, dst: OutputStream) {
        val buf = ByteArray(16384)
        while (true) {
            val n = src.read(buf)
            if (n <= 0) break
            dst.write(buf, 0, n)
            dst.flush()
            onActivity?.invoke()
        }
    }

    private fun readAsciiLine(inp: InputStream): String? {
        val sb = StringBuilder()
        while (sb.length < 8192) {
            val b = inp.read()
            if (b == -1) return if (sb.isEmpty()) null else sb.toString()
            if (b == '\n'.code) {
                if (sb.isNotEmpty() && sb[sb.length - 1] == '\r') sb.setLength(sb.length - 1)
                return sb.toString()
            }
            sb.append(b.toChar())
        }
        return sb.toString()
    }

    companion object {
        /** Bracket-aware host:port parser supporting IPv4, domains, and IPv6 literals ([::1]:443). */
        fun parseHostPort(target: String, defaultPort: Int = 443): Pair<String, Int>? {
            val s = target.trim()
            if (s.isEmpty()) return null
            if (s.startsWith("[")) {
                val close = s.indexOf(']')
                if (close <= 1) return null
                val host = s.substring(1, close)
                val rest = s.substring(close + 1)
                val port = if (rest.startsWith(":")) rest.substring(1).toIntOrNull() ?: return null else defaultPort
                return if (port in 1..65535) Pair(host, port) else null
            }
            val colon = s.lastIndexOf(':')
            return if (colon > 0 && s.indexOf(':') == colon) {
                val host = s.substring(0, colon)
                val port = s.substring(colon + 1).toIntOrNull() ?: return null
                if (host.isNotEmpty() && port in 1..65535) Pair(host, port) else null
            } else {
                Pair(s, defaultPort)
            }
        }
    }
}
