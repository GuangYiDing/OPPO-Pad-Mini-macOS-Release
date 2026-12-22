// SPDX-License-Identifier: BSD-2-Clause-Patent
package org.unixnu.opdlink.ui

import android.Manifest
import android.app.Activity
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.PowerManager
import android.provider.Settings
import android.view.ViewGroup
import android.widget.Button
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import org.json.JSONObject
import org.unixnu.opdlink.ble.OpdLinkForegroundService
import org.unixnu.opdlink.crypto.OpdKeyStore
import org.unixnu.opdlink.crypto.OpdLinkCrypto
import org.unixnu.opdlink.crypto.X25519
import org.unixnu.opdlink.net.TetherCapabilityDetector
import org.unixnu.opdlink.protocol.PairingUri
import org.unixnu.opdlink.protocol.base64UrlEncode
import java.net.HttpURLConnection
import java.net.URL
import java.util.concurrent.Executors

/**
 * Lightweight zero-dependency Android Companion UI (docs/38 PL2.3 & PL3.2):
 *   - Paste or scan OPDLink QR URI -> X25519 pairing + 6-digit SAS verification -> Android Keystore
 *   - Guided permissions: Notification Listener, Nearby BLE/Wi-Fi, Battery Optimization exclusion (ColorOS hans)
 *   - Shows live tether capability (Mode A-1 Rootless Proxy vs Mode A-2 Root/Shizuku Native L3)
 */
class MainActivity : Activity() {
    private lateinit var keyStore: OpdKeyStore
    private lateinit var statusView: TextView
    private lateinit var uriInput: EditText
    private val ioExec = Executors.newSingleThreadExecutor()

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        keyStore = OpdKeyStore(this)

        val root = ScrollView(this)
        val col = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(48, 64, 48, 64)
        }
        root.addView(col, ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))

        val title = TextView(this).apply {
            text = "OPDLink 手机互联（免账号 / 免 Root）"
            textSize = 20f
        }
        col.addView(title)

        statusView = TextView(this).apply {
            setPadding(0, 20, 0, 24)
            textSize = 14f
        }
        col.addView(statusView)

        uriInput = EditText(this).apply {
            hint = "粘贴平板配对二维码 URI（opdlink://pair?...）"
            minLines = 2
        }
        col.addView(uriInput)

        col.addView(Button(this).apply {
            text = "执行本地 X25519 配对"
            setOnClickListener { performPairing(uriInput.text.toString().trim()) }
        })

        col.addView(Button(this).apply {
            text = "1. 授予附近设备 / 蓝牙权限并启动服务"
            setOnClickListener { requestPermissionsAndStartService() }
        })

        col.addView(Button(this).apply {
            text = "2. 开启通知使用权（同步验证码/通知）"
            setOnClickListener {
                startActivity(Intent(Settings.ACTION_NOTIFICATION_LISTENER_SETTINGS))
            }
        })

        col.addView(Button(this).apply {
            text = "3. 关闭电池优化（防 ColorOS 后台休眠断连）"
            setOnClickListener { requestIgnoreBatteryOptimizations() }
        })

        col.addView(Button(this).apply {
            text = "推送手机剪贴板至平板"
            setOnClickListener {
                val cm = getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
                val txt = cm.primaryClip?.getItemAt(0)?.coerceToText(this@MainActivity)?.toString()
                if (!txt.isNullOrEmpty()) {
                    OpdLinkForegroundService.instance?.pushClipboardText(txt)
                    updateStatus("已加密发送剪贴板（${txt.length} 字符）")
                }
            }
        })

        setContentView(root)
        updateStatus()
        handleIncomingPairingIntent(intent)
    }

    override fun onNewIntent(intent: Intent?) {
        super.onNewIntent(intent)
        handleIncomingPairingIntent(intent)
    }

    private fun handleIncomingPairingIntent(intent: Intent?) {
        val data = intent?.data ?: return
        if (data.scheme == "opdlink" && data.host == "pair") {
            val uriText = data.toString()
            uriInput.setText(uriText)
            performPairing(uriText)
        }
    }

    private fun updateStatus(extra: String? = null) {
        val padId = keyStore.pairedPadId()
        val sas = keyStore.pairedSas()
        val l3 = TetherCapabilityDetector.supportsNativeL3(this)
        val mode = if (l3) "Mode A-2（检测到 Root/Shizuku，支持真 L3 热点）" else "Mode A-1（免 Root 5GHz 热点 + 内置 SOCKS5/HTTP 转发）"
        val pairText = if (padId != null) "已配对平板：$padId（SAS $sas）" else "尚未配对平板"
        val svcText = if (OpdLinkForegroundService.instance != null) "BLE 前台服务运行中" else "BLE 服务未启动"
        statusView.text = listOfNotNull(pairText, svcText, mode, extra).joinToString("\n")
    }

    private fun requestPermissionsAndStartService() {
        val perms = mutableListOf(
            Manifest.permission.BLUETOOTH_ADVERTISE,
            Manifest.permission.BLUETOOTH_CONNECT,
            Manifest.permission.BLUETOOTH_SCAN,
            Manifest.permission.NEARBY_WIFI_DEVICES,
            Manifest.permission.POST_NOTIFICATIONS
        )
        requestPermissions(perms.toTypedArray(), 101)
        startForegroundService(Intent(this, OpdLinkForegroundService::class.java))
        updateStatus("已启动 BLE connectedDevice 前台服务")
    }

    private fun requestIgnoreBatteryOptimizations() {
        val pm = getSystemService(PowerManager::class.java)
        if (pm != null && !pm.isIgnoringBatteryOptimizations(packageName)) {
            val intent = Intent(Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS).apply {
                data = Uri.parse("package:$packageName")
            }
            startActivity(intent)
        } else {
            updateStatus("已关闭电池优化（后台保活已就绪）")
        }
    }

    private fun performPairing(uriText: String) {
        val parsed = PairingUri.parse(uriText)
        if (parsed == null) {
            updateStatus("配对 URI 格式无效，请检查 opdlink://pair?v=1&...")
            return
        }
        val host = parsed.hostHint
        if (host.isNullOrEmpty()) {
            updateStatus("URI 缺少平板局域网 IP（host 参数）")
            return
        }
        updateStatus("正在与 $host:${parsed.tcpPort} 执行 X25519 密钥协商…")
        ioExec.execute {
            try {
                val myPriv = X25519.generatePrivateKey()
                val myPub = X25519.publicKeyFromPrivate(myPriv)
                val masterKey = OpdLinkCrypto.deriveMasterKey(myPriv, parsed.padPublicKey, parsed.salt)
                val sas = OpdLinkCrypto.computeSasCode(masterKey, parsed.padPublicKey, myPub)

                val body = JSONObject()
                    .put("device_id", keyStore.getOrCreateDeviceId())
                    .put("name", Build.MODEL ?: "Android Phone")
                    .put("platform", "android")
                    .put("pk", base64UrlEncode(myPub))
                    .toString()

                val conn = (URL("http://$host:${parsed.tcpPort}/v1/pair/hello").openConnection() as HttpURLConnection).apply {
                    requestMethod = "POST"
                    connectTimeout = 5000
                    readTimeout = 5000
                    doOutput = true
                    setRequestProperty("Content-Type", "application/json")
                }
                conn.outputStream.use { it.write(body.toByteArray(Charsets.UTF_8)) }
                val code = conn.responseCode
                val resp = (if (code in 200..299) conn.inputStream else conn.errorStream)
                    ?.bufferedReader()?.readText().orEmpty()
                if (code == 200) {
                    val obj = JSONObject(resp)
                    val remoteSas = obj.optString("sas")
                    if (remoteSas == sas) {
                        keyStore.saveMasterKey(parsed.padIdHex, masterKey, host, parsed.tcpPort, sas)
                        runOnUiThread {
                            updateStatus("配对握手成功！请在平板上确认 6 位安全码：$sas")
                        }
                    } else {
                        runOnUiThread { updateStatus("SAS 校验不匹配（本地 $sas != 对端 $remoteSas）") }
                    }
                } else {
                    runOnUiThread { updateStatus("配对失败 HTTP $code: $resp") }
                }
            } catch (e: Exception) {
                runOnUiThread { updateStatus("配对异常：${e.message}") }
            }
        }
    }
}
