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
 * Mode A-2 capability detector (docs/38 PL3.2): detects Shizuku or Root availability
 * without crashing or requiring privileged permissions on standard rootless phones.
 */
object TetherCapabilityDetector {
    fun hasRoot(): Boolean {
        val paths = listOf("/system/bin/su", "/system/xbin/su", "/sbin/su", "/su/bin/su")
        if (paths.none { File(it).canExecute() }) return false
        return try {
            val p = Runtime.getRuntime().exec(arrayOf("su", "-c", "id"))
            val ok = p.waitFor() == 0
            ok
        } catch (_: Exception) {
            false
        }
    }

    fun hasShizuku(context: Context): Boolean {
        return try {
            context.packageManager.getPackageInfo("moe.shizuku.privileged.api", 0) != null
        } catch (_: Exception) {
            false
        }
    }

    fun supportsNativeL3(context: Context): Boolean = hasRoot() || hasShizuku(context)
}

/**
 * Unified Hotspot Controller:
 *   - Mode A-2 (PL3.2): If Root/Shizuku available & prefer != "local_proxy", upgrades to native L3 Wi-Fi tether.
 *   - Mode A-1 (PL2.3): Default rootless WifiManager.startLocalOnlyHotspot (5 GHz) + LocalProxyServer over Cellular.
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
    private var idleRunnable: Runnable? = null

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

        // 1. Try Mode A-2 native L3 tether if Root/Shizuku available and requested/auto
        if (prefer != "local_proxy" && TetherCapabilityDetector.hasRoot()) {
            val l3 = tryStartRootNativeTether()
            if (l3 != null) {
                nativeL3Active = true
                scheduleIdleTimeout(idleTimeoutSec)
                onReady(l3)
                return
            }
        }

        // 2. Mode A-1 default rootless 5 GHz LocalOnlyHotspot + cellular-bound SOCKS5/HTTP proxy
        requestCellularUpstream { cellFactory ->
            try {
                wifiManager.startLocalOnlyHotspot(object : WifiManager.LocalOnlyHotspotCallback() {
                    override fun onStarted(res: WifiManager.LocalOnlyHotspotReservation) {
                        reservation = res
                        val cfg: SoftApConfiguration? = res.softApConfiguration
                        val ssid = cfg?.ssid ?: "OPDLinkHotspot"
                        val psk = cfg?.passphrase ?: ""
                        val gw = detectHotspotGatewayIp() ?: "192.168.43.1" // pr-hygiene: allow (Android SoftAP default gw)

                        val srv = LocalProxyServer(
                            socksPort = OpdLinkConstants.DEFAULT_SOCKS_PORT,
                            httpPort = OpdLinkConstants.DEFAULT_HTTP_PORT,
                            upstreamSocketFactory = cellFactory
                        )
                        try {
                            srv.start()
                        } catch (e: Exception) {
                            stop()
                            onError("proxy_start_failed:${e.message}")
                            return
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
                                tlsPort = OpdLinkConstants.DEFAULT_TLS_PORT
                            )
                        )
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
    }

    private fun scheduleIdleTimeout(seconds: Int) {
        if (seconds <= 0) return
        val r = Runnable { stop() }
        idleRunnable = r
        mainHandler.postDelayed(r, seconds * 1000L)
    }

    private fun requestCellularUpstream(onFactory: (SocketFactory) -> Unit) {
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
                    mainHandler.post { onFactory(network.socketFactory) }
                }
            }
        }
        cellularCallback = cb
        try {
            connManager.requestNetwork(req, cb, 2500)
        } catch (_: Exception) {
            delivered = true
            onFactory(SocketFactory.getDefault())
            return
        }
        mainHandler.postDelayed({
            if (!delivered) {
                delivered = true
                onFactory(cellularNetwork?.socketFactory ?: SocketFactory.getDefault())
            }
        }, 2600)
    }

    private fun tryStartRootNativeTether(): HotspotReadyInfo? {
        return try {
            val ssid = "OPDLink5G"
            val psk = "opd${(100000..999999).random()}"
            val cmd = "cmd wifi start-softap $ssid wpa2 $psk -b 5"
            val p = Runtime.getRuntime().exec(arrayOf("su", "-c", cmd))
            if (p.waitFor() != 0) return null
            val gw = detectHotspotGatewayIp() ?: "192.168.43.1" // pr-hygiene: allow (Android SoftAP default gw)
            HotspotReadyInfo(
                mode = "native_l3",
                ssid = ssid,
                psk = psk,
                gatewayIp = gw,
                socksPort = 0,
                httpPort = 0,
                tlsPort = OpdLinkConstants.DEFAULT_TLS_PORT
            )
        } catch (_: Exception) {
            null
        }
    }

    private fun detectHotspotGatewayIp(): String? {
        val ifaces = NetworkInterface.getNetworkInterfaces() ?: return null
        while (ifaces.hasMoreElements()) {
            val nif = ifaces.nextElement()
            val name = nif.name.lowercase()
            if (name.startsWith("ap") || name.startsWith("swlan") || name.startsWith("wlan")) {
                val addrs = nif.inetAddresses
                while (addrs.hasMoreElements()) {
                    val addr = addrs.nextElement()
                    if (addr is Inet4Address && !addr.isLoopbackAddress) {
                        val ip = addr.hostAddress ?: continue
                        if (ip.startsWith("192.168.")) return ip
                    }
                }
            }
        }
        return null
    }
}
