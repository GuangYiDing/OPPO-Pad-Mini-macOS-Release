// SPDX-License-Identifier: BSD-2-Clause-Patent
package org.unixnu.opdlink.net

import android.annotation.SuppressLint
import android.content.Context
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkRequest
import android.net.wifi.SoftApConfiguration
import android.net.wifi.WifiManager
import android.os.Handler
import android.os.Looper
import org.unixnu.opdlink.protocol.OpdLinkConstants
import java.io.File
import java.net.Inet4Address
import java.net.InetAddress
import java.net.NetworkInterface
import javax.net.SocketFactory

data class HotspotReadyInfo(
    val mode: String, // "local_proxy" | "native_l3"
    val ssid: String,
    val psk: String,
    val gatewayIp: String,
    val socksPort: Int,
    val httpPort: Int,
    val tlsPort: Int
)

/**
 * Mode A-2 capability detector (docs/38 PL3.2): detects Root availability
 * without crashing or requiring privileged permissions on standard rootless phones.
 */
object TetherCapabilityDetector {
    fun hasRoot(): Boolean {
        val paths = listOf("/system/bin/su", "/system/xbin/su", "/sbin/su", "/su/bin/su")
        if (paths.none { File(it).canExecute() }) return false
        return try {
            val p = Runtime.getRuntime().exec(arrayOf("su", "-c", "id"))
            p.waitFor() == 0
        } catch (_: Exception) {
            false
        }
    }

    fun supportsNativeL3(@Suppress("UNUSED_PARAMETER") context: Context): Boolean = hasRoot()
}

/**
 * Unified Hotspot Controller:
 *   - Mode A-2 (PL3.2): If Root available & prefer != "local_proxy", upgrades to native L3 Wi-Fi tether.
 *   - Mode A-1 (PL2.3): Default rootless WifiManager.startLocalOnlyHotspot (5 GHz) + LocalProxyServer
 *     bound strictly to the SoftAP gateway IP and routing DNS + sockets over cellular Network.
 */
class HotspotController(private val context: Context) {
    private val wifiManager = context.applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager
    private val connManager = context.applicationContext.getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
    private val mainHandler = Handler(Looper.getMainLooper())

    private var reservation: WifiManager.LocalOnlyHotspotReservation? = null
    private var proxyServer: LocalProxyServer? = null
    private var cellularNetwork: Network? = null
    private var cellularCallback: ConnectivityManager.NetworkCallback? = null
    private var nativeL3Active = false
    private var idleTimeoutSec: Int = 600
    private var idleRunnable: Runnable? = null
    @Volatile
    private var lastActivityTouchMs: Long = 0L

    var onStateChanged: (() -> Unit)? = null

    val isActive: Boolean get() = reservation != null || nativeL3Active
    val activeModeCode: Int get() = when {
        nativeL3Active -> 2
        reservation != null -> 1
        else -> 0
    }

    @SuppressLint("MissingPermission")
    fun start(
        prefer: String = "auto",
        idleTimeoutSec: Int = 600,
        onReady: (HotspotReadyInfo) -> Unit,
        onError: (String) -> Unit
    ) {
        stop()
        this.idleTimeoutSec = idleTimeoutSec
        val priorWlan0Ip = detectWlan0StaIp()

        // 1. Try Mode A-2 native L3 tether if Root available and requested/auto
        if (prefer != "local_proxy" && TetherCapabilityDetector.hasRoot()) {
            val l3 = tryStartRootNativeTether(excludeStaIp = priorWlan0Ip)
            if (l3 != null) {
                nativeL3Active = true
                scheduleIdleTimeout(idleTimeoutSec)
                onReady(l3)
                return
            }
        }

        // 2. Mode A-1 default rootless 5 GHz LocalOnlyHotspot + cellular-bound SOCKS5/HTTP proxy
        requestCellularUpstream { cellNet ->
            val cellFactory = cellNet?.socketFactory ?: SocketFactory.getDefault()
            val cellDns: (String) -> InetAddress = { host ->
                cellNet?.getByName(host) ?: InetAddress.getByName(host)
            }
            try {
                wifiManager.startLocalOnlyHotspot(object : WifiManager.LocalOnlyHotspotCallback() {
                    override fun onStarted(res: WifiManager.LocalOnlyHotspotReservation) {
                        reservation = res
                        val cfg: SoftApConfiguration? = res.softApConfiguration
                        val ssid = cfg?.ssid ?: "OPDLinkHotspot"
                        val psk = cfg?.passphrase ?: ""

                        // Poll briefly on a worker thread until Android assigns the SoftAP interface IP.
                        Thread {
                            val gw = waitForHotspotGatewayIp(excludeStaIp = priorWlan0Ip, timeoutMs = 3000L)
                                ?: "192.168.43.1" // pr-hygiene: allow (Android SoftAP default gw)
                            val bindAddr = try { InetAddress.getByName(gw) } catch (_: Exception) { null }
                            val srv = LocalProxyServer(
                                socksPort = OpdLinkConstants.DEFAULT_SOCKS_PORT,
                                httpPort = OpdLinkConstants.DEFAULT_HTTP_PORT,
                                bindAddress = bindAddr,
                                upstreamSocketFactory = cellFactory,
                                dnsResolver = cellDns,
                                onActivity = { touchIdleTimeout() }
                            )
                            try {
                                srv.start()
                            } catch (e: Exception) {
                                mainHandler.post {
                                    stop()
                                    onError("proxy_start_failed:${e.message}")
                                }
                                return@Thread
                            }
                            mainHandler.post {
                                if (reservation == null) {
                                    srv.stop()
                                    return@post
                                }
                                proxyServer = srv
                                scheduleIdleTimeout(idleTimeoutSec)
                                onReady(
                                    HotspotReadyInfo(
                                        mode = "local_proxy",
                                        ssid = ssid,
                                        psk = psk,
                                        gatewayIp = gw,
                                        socksPort = srv.actualSocksPort,
                                        httpPort = srv.actualHttpPort,
                                        tlsPort = 0
                                    )
                                )
                            }
                        }.start()
                    }

                    override fun onStopped() {
                        stop()
                    }

                    override fun onFailed(reason: Int) {
                        stop()
                        onError("local_hotspot_failed:$reason")
                    }
                }, mainHandler)
            } catch (e: SecurityException) {
                onError("missing_wifi_permission:${e.message}")
            } catch (e: Exception) {
                onError("hotspot_exception:${e.message}")
            }
        }
    }

    fun stop() {
        val wasActive = isActive
        idleRunnable?.let { mainHandler.removeCallbacks(it) }
        idleRunnable = null
        proxyServer?.stop()
        proxyServer = null
        reservation?.close()
        reservation = null
        if (nativeL3Active) {
            nativeL3Active = false
            try {
                Runtime.getRuntime().exec(arrayOf("su", "-c", "cmd wifi stop-softap"))
            } catch (_: Exception) {
            }
        }
        cellularCallback?.let {
            try { connManager.unregisterNetworkCallback(it) } catch (_: Exception) {}
        }
        cellularCallback = null
        cellularNetwork = null
        if (wasActive) {
            onStateChanged?.invoke()
        }
    }

    private fun touchIdleTimeout() {
        val now = System.currentTimeMillis()
        if (now - lastActivityTouchMs < 10_000L) return
        lastActivityTouchMs = now
        val sec = idleTimeoutSec
        if (sec > 0) {
            mainHandler.post { scheduleIdleTimeout(sec) }
        }
    }

    private fun scheduleIdleTimeout(seconds: Int) {
        idleRunnable?.let { mainHandler.removeCallbacks(it) }
        idleRunnable = null
        if (seconds <= 0) return
        val r = Runnable { stop() }
        idleRunnable = r
        mainHandler.postDelayed(r, seconds * 1000L)
    }

    private fun requestCellularUpstream(onNetwork: (Network?) -> Unit) {
        val req = NetworkRequest.Builder()
            .addTransportType(NetworkCapabilities.TRANSPORT_CELLULAR)
            .addCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
            .build()
        var delivered = false
        val cb = object : ConnectivityManager.NetworkCallback() {
            override fun onAvailable(network: Network) {
                cellularNetwork = network
                if (!delivered) {
                    delivered = true
                    mainHandler.post { onNetwork(network) }
                }
            }
        }
        cellularCallback = cb
        try {
            connManager.requestNetwork(req, cb, 2500)
        } catch (_: Exception) {
            delivered = true
            onNetwork(null)
            return
        }
        mainHandler.postDelayed({
            if (!delivered) {
                delivered = true
                onNetwork(cellularNetwork)
            }
        }, 2600)
    }

    private fun tryStartRootNativeTether(excludeStaIp: String?): HotspotReadyInfo? {
        return try {
            val ssid = "OPDLink5G"
            val psk = "opd${(100000..999999).random()}"
            val cmd = "cmd wifi start-softap $ssid wpa2 $psk -b 5"
            val p = Runtime.getRuntime().exec(arrayOf("su", "-c", cmd))
            if (p.waitFor() != 0) return null
            val gw = waitForHotspotGatewayIp(excludeStaIp = excludeStaIp, timeoutMs = 3000L)
                ?: "192.168.43.1" // pr-hygiene: allow (Android SoftAP default gw)
            HotspotReadyInfo(
                mode = "native_l3",
                ssid = ssid,
                psk = psk,
                gatewayIp = gw,
                socksPort = 0,
                httpPort = 0,
                tlsPort = 0
            )
        } catch (_: Exception) {
            null
        }
    }

    private fun detectWlan0StaIp(): String? {
        val ifaces = NetworkInterface.getNetworkInterfaces() ?: return null
        while (ifaces.hasMoreElements()) {
            val nif = ifaces.nextElement()
            if (nif.name.equals("wlan0", ignoreCase = true)) {
                val addrs = nif.inetAddresses
                while (addrs.hasMoreElements()) {
                    val addr = addrs.nextElement()
                    if (addr is Inet4Address && !addr.isLoopbackAddress) {
                        return addr.hostAddress
                    }
                }
            }
        }
        return null
    }

    private fun waitForHotspotGatewayIp(excludeStaIp: String?, timeoutMs: Long): String? {
        val deadline = System.currentTimeMillis() + timeoutMs
        while (System.currentTimeMillis() < deadline) {
            val ip = detectHotspotGatewayIp(excludeStaIp)
            if (ip != null) return ip
            try { Thread.sleep(150L) } catch (_: InterruptedException) { break }
        }
        return detectHotspotGatewayIp(excludeStaIp)
    }

    private fun detectHotspotGatewayIp(excludeStaIp: String?): String? {
        val ifaces = NetworkInterface.getNetworkInterfaces() ?: return null
        var fallbackWlanIp: String? = null
        while (ifaces.hasMoreElements()) {
            val nif = ifaces.nextElement()
            if (!nif.isUp) continue
            val name = nif.name.lowercase()
            val isDedicatedAp = name.startsWith("ap") || name.startsWith("swlan")
                || name.startsWith("softap") || (name.startsWith("wlan") && name != "wlan0")
            val isWlan0 = (name == "wlan0")
            if (!isDedicatedAp && !isWlan0) continue

            val addrs = nif.inetAddresses
            while (addrs.hasMoreElements()) {
                val addr = addrs.nextElement()
                if (addr is Inet4Address && !addr.isLoopbackAddress) {
                    val ip = addr.hostAddress ?: continue
                    if (excludeStaIp != null && ip == excludeStaIp) continue
                    if (isDedicatedAp && (ip.startsWith("192.168.") || ip.startsWith("10.") || ip.startsWith("172."))) {
                        return ip
                    }
                    if (isWlan0 && ip.startsWith("192.168.") && fallbackWlanIp == null) {
                        fallbackWlanIp = ip
                    }
                }
            }
        }
        return fallbackWlanIp
    }
}
