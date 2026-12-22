// SPDX-License-Identifier: BSD-2-Clause-Patent
package org.unixnu.opdlink.ble

import android.annotation.SuppressLint
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothGatt
import android.bluetooth.BluetoothGattCharacteristic
import android.bluetooth.BluetoothGattDescriptor
import android.bluetooth.BluetoothGattServer
import android.bluetooth.BluetoothGattServerCallback
import android.bluetooth.BluetoothGattService
import android.bluetooth.BluetoothManager
import android.bluetooth.BluetoothProfile
import android.bluetooth.le.AdvertiseCallback
import android.bluetooth.le.AdvertiseData
import android.bluetooth.le.AdvertiseSettings
import android.content.BroadcastReceiver
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.os.BatteryManager
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.ParcelUuid
import android.telephony.TelephonyManager
import org.json.JSONObject
import org.unixnu.opdlink.crypto.OpdKeyStore
import org.unixnu.opdlink.crypto.OpdLinkCipherSession
import org.unixnu.opdlink.crypto.OpdLinkCrypto
import org.unixnu.opdlink.net.HotspotController
import org.unixnu.opdlink.net.TetherCapabilityDetector
import org.unixnu.opdlink.notif.OpdNotificationListener
import org.unixnu.opdlink.protocol.BleFragmentCodec
import org.unixnu.opdlink.protocol.BleFragmentReassembler
import org.unixnu.opdlink.protocol.OpdLinkConstants
import org.unixnu.opdlink.protocol.OpdMsgType
import org.unixnu.opdlink.protocol.PhoneTelemetry
import org.unixnu.opdlink.protocol.base64UrlDecode
import java.io.ByteArrayOutputStream
import java.util.ArrayDeque
import java.util.UUID
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicInteger

/**
 * Android 14+ FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE service hosting the OPDLink v1
 * BLE GATT Server (TELEMETRY / CONTROL / EVENT_STREAM) + HotspotController (docs/38 PL2.3).
 *
 * Key reliability guarantees:
 *   - Default ATT MTU starts at 23 until onMtuChanged fires (zero silent truncation)
 *   - Supports ATT Prepare-Write + Execute-Write for CoreBluetooth long writes
 *   - Strictly serializes encrypt() + multi-fragment notifyCharacteristicChanged() via onNotificationSent()
 *   - Sends encrypted HELLO ACK upon session establishment
 *   - Restarts BLE advertising on disconnect & Bluetooth adapter state toggle
 */
class OpdLinkForegroundService : Service() {
    companion object {
        private const val CHANNEL_ID = "opdlink_connected_device"
        private const val NOTIF_ID = 2515
        private const val TELEMETRY_PERIOD_MS = 60_000L
        private const val NOTIFY_WATCHDOG_MS = 1_500L
        private val CCCD_UUID: UUID = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb")

        @Volatile
        var instance: OpdLinkForegroundService? = null
            private set
    }

    private data class QueuedNotify(
        val device: BluetoothDevice,
        val characteristic: BluetoothGattCharacteristic,
        val payload: ByteArray
    )

    private val mainHandler = Handler(Looper.getMainLooper())
    private val bgExec = Executors.newSingleThreadExecutor()

    private lateinit var keyStore: OpdKeyStore
    private lateinit var hotspot: HotspotController
    private var gattServer: BluetoothGattServer? = null
    @Volatile
    private var connectedPad: BluetoothDevice? = null
    @Volatile
    private var negotiatedMtu: Int = 23 // BLE default until onMtuChanged negotiates higher MTU
    @Volatile
    private var cachedSupportsL3: Boolean = false
    @Volatile
    private var cipher: OpdLinkCipherSession? = null

    private val reassembler = BleFragmentReassembler()
    private val msgIdGen = AtomicInteger(1)
    private val cccdState = ConcurrentHashMap<UUID, ByteArray>()
    private val preparedWrites = HashMap<String, ByteArrayOutputStream>()

    private val notifyLock = Any()
    private val notifyQueue = ArrayDeque<QueuedNotify>()
    private var notifyInFlight = false
    private var notifyWatchdog: Runnable? = null

    private var telemetryChar: BluetoothGattCharacteristic? = null
    private var controlChar: BluetoothGattCharacteristic? = null
    private var eventChar: BluetoothGattCharacteristic? = null
    private var btReceiverRegistered = false

    private val telemetryTicker = object : Runnable {
        override fun run() {
            if (connectedPad != null) {
                notifyTelemetry()
            }
            mainHandler.postDelayed(this, TELEMETRY_PERIOD_MS)
        }
    }

    private val btStateReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            if (intent?.action != BluetoothAdapter.ACTION_STATE_CHANGED) return
            val state = intent.getIntExtra(BluetoothAdapter.EXTRA_STATE, BluetoothAdapter.ERROR)
            if (state == BluetoothAdapter.STATE_ON) {
                startBleGattServer()
            } else if (state == BluetoothAdapter.STATE_OFF) {
                stopBleGattServer()
            }
        }
    }

    override fun onCreate() {
        super.onCreate()
        instance = this
        keyStore = OpdKeyStore(this)
        hotspot = HotspotController(this).apply {
            onStateChanged = { notifyTelemetry() }
        }
        startForegroundNotification()
        bgExec.execute {
            cachedSupportsL3 = TetherCapabilityDetector.supportsNativeL3(this)
        }
        try {
            registerReceiver(btStateReceiver, IntentFilter(BluetoothAdapter.ACTION_STATE_CHANGED))
            btReceiverRegistered = true
        } catch (_: Exception) {
        }
        startBleGattServer()
        mainHandler.postDelayed(telemetryTicker, TELEMETRY_PERIOD_MS)
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        // Retry BLE startup if permissions or Bluetooth became ready after onCreate().
        if (gattServer == null) {
            startBleGattServer()
        }
        return START_STICKY
    }

    override fun onDestroy() {
        mainHandler.removeCallbacks(telemetryTicker)
        if (btReceiverRegistered) {
            try { unregisterReceiver(btStateReceiver) } catch (_: Exception) {}
            btReceiverRegistered = false
        }
        instance = null
        hotspot.stop()
        stopBleGattServer()
        bgExec.shutdownNow()
        super.onDestroy()
    }

    override fun onBind(intent: Intent?): IBinder? = null

    private fun startForegroundNotification() {
        val nm = getSystemService(NotificationManager::class.java)
        val ch = NotificationChannel(CHANNEL_ID, "OPDLink 手机互联", NotificationManager.IMPORTANCE_LOW)
        nm.createNotificationChannel(ch)
        val notif = Notification.Builder(this, CHANNEL_ID)
            .setContentTitle("OPDLink 已就绪")
            .setContentText("BLE 静默保活中，等待 OPPO Pad Mini 连接")
            .setSmallIcon(android.R.drawable.stat_sys_data_bluetooth)
            .setOngoing(true)
            .build()
        startForeground(NOTIF_ID, notif)
    }

    @SuppressLint("MissingPermission")
    private fun startBleGattServer() {
        if (gattServer != null) return
        val bm = getSystemService(BluetoothManager::class.java) ?: return
        val adapter: BluetoothAdapter = bm.adapter ?: return
        if (!adapter.isEnabled) return

        val server = try {
            bm.openGattServer(this, gattCallback)
        } catch (_: SecurityException) {
            return
        } ?: return
        gattServer = server

        val service = BluetoothGattService(OpdLinkConstants.SERVICE_UUID, BluetoothGattService.SERVICE_TYPE_PRIMARY)

        val tel = BluetoothGattCharacteristic(
            OpdLinkConstants.TELEMETRY_CHAR_UUID,
            BluetoothGattCharacteristic.PROPERTY_READ or BluetoothGattCharacteristic.PROPERTY_NOTIFY,
            BluetoothGattCharacteristic.PERMISSION_READ
        ).apply {
            addDescriptor(BluetoothGattDescriptor(CCCD_UUID, BluetoothGattDescriptor.PERMISSION_READ or BluetoothGattDescriptor.PERMISSION_WRITE))
        }
        val ctrl = BluetoothGattCharacteristic(
            OpdLinkConstants.CONTROL_CHAR_UUID,
            BluetoothGattCharacteristic.PROPERTY_WRITE or BluetoothGattCharacteristic.PROPERTY_NOTIFY,
            BluetoothGattCharacteristic.PERMISSION_WRITE
        ).apply {
            addDescriptor(BluetoothGattDescriptor(CCCD_UUID, BluetoothGattDescriptor.PERMISSION_READ or BluetoothGattDescriptor.PERMISSION_WRITE))
        }
        val evt = BluetoothGattCharacteristic(
            OpdLinkConstants.EVENT_STREAM_CHAR_UUID,
            BluetoothGattCharacteristic.PROPERTY_NOTIFY,
            BluetoothGattCharacteristic.PERMISSION_READ
        ).apply {
            addDescriptor(BluetoothGattDescriptor(CCCD_UUID, BluetoothGattDescriptor.PERMISSION_READ or BluetoothGattDescriptor.PERMISSION_WRITE))
        }

        telemetryChar = tel
        controlChar = ctrl
        eventChar = evt

        service.addCharacteristic(tel)
        service.addCharacteristic(ctrl)
        service.addCharacteristic(evt)
        server.addService(service)

        startAdvertising(adapter)
    }

    @SuppressLint("MissingPermission")
    private fun startAdvertising(adapter: BluetoothAdapter? = null) {
        val bt = adapter ?: getSystemService(BluetoothManager::class.java)?.adapter ?: return
        if (!bt.isEnabled) return
        val adv = bt.bluetoothLeAdvertiser ?: return
        val settings = AdvertiseSettings.Builder()
            .setAdvertiseMode(AdvertiseSettings.ADVERTISE_MODE_LOW_POWER)
            .setConnectable(true)
            .setTimeout(0)
            .setTxPowerLevel(AdvertiseSettings.ADVERTISE_TX_POWER_LOW)
            .build()
        val data = AdvertiseData.Builder()
            .setIncludeDeviceName(false)
            .addServiceUuid(ParcelUuid(OpdLinkConstants.SERVICE_UUID))
            .build()
        try {
            adv.stopAdvertising(advCallback)
        } catch (_: Exception) {
        }
        try {
            adv.startAdvertising(settings, data, advCallback)
        } catch (_: Exception) {
        }
    }

    @SuppressLint("MissingPermission")
    private fun stopBleGattServer() {
        clearNotifyQueue()
        try {
            val bm = getSystemService(BluetoothManager::class.java)
            bm?.adapter?.bluetoothLeAdvertiser?.stopAdvertising(advCallback)
            gattServer?.close()
        } catch (_: Exception) {
        }
        gattServer = null
        connectedPad = null
        cipher = null
        negotiatedMtu = 23
    }

    private fun clearNotifyQueue() {
        synchronized(notifyLock) {
            notifyQueue.clear()
            notifyInFlight = false
            notifyWatchdog?.let { mainHandler.removeCallbacks(it) }
            notifyWatchdog = null
        }
    }

    @SuppressLint("MissingPermission")
    private fun pumpNextNotifyLocked() {
        if (notifyInFlight) return
        val next = notifyQueue.pollFirst() ?: return
        val srv = gattServer
        if (srv == null || connectedPad?.address != next.device.address) {
            notifyQueue.clear()
            return
        }
        notifyInFlight = true
        val wd = Runnable {
            synchronized(notifyLock) {
                notifyInFlight = false
                notifyWatchdog = null
                pumpNextNotifyLocked()
            }
        }
        notifyWatchdog = wd
        mainHandler.postDelayed(wd, NOTIFY_WATCHDOG_MS)

        val rc = try {
            srv.notifyCharacteristicChanged(next.device, next.characteristic, false, next.payload)
        } catch (_: Exception) {
            BluetoothGatt.GATT_FAILURE
        }
        if (rc != BluetoothGatt.GATT_SUCCESS) {
            // Immediate rejection: clear in-flight flag and continue draining on next tick.
            notifyWatchdog?.let { mainHandler.removeCallbacks(it) }
            notifyWatchdog = null
            notifyInFlight = false
            mainHandler.postDelayed({
                synchronized(notifyLock) { pumpNextNotifyLocked() }
            }, 30L)
        }
    }

    private val advCallback = object : AdvertiseCallback() {}

    @SuppressLint("MissingPermission")
    private val gattCallback = object : BluetoothGattServerCallback() {
        override fun onConnectionStateChange(device: BluetoothDevice, status: Int, newState: Int) {
            if (newState == BluetoothProfile.STATE_CONNECTED) {
                connectedPad = device
                negotiatedMtu = 23
                reassembler.reset()
                preparedWrites.remove(device.address)
            } else if (newState == BluetoothProfile.STATE_DISCONNECTED) {
                if (connectedPad?.address == device.address) {
                    connectedPad = null
                    cipher = null
                    negotiatedMtu = 23
                    reassembler.reset()
                    preparedWrites.remove(device.address)
                    clearNotifyQueue()
                    hotspot.stop()
                    // Re-advertise so the tablet can seamlessly reconnect.
                    mainHandler.postDelayed({ startAdvertising() }, 300L)
                }
            }
        }

        override fun onMtuChanged(device: BluetoothDevice, mtu: Int) {
            negotiatedMtu = mtu.coerceIn(23, 512)
        }

        override fun onNotificationSent(device: BluetoothDevice, status: Int) {
            synchronized(notifyLock) {
                notifyWatchdog?.let { mainHandler.removeCallbacks(it) }
                notifyWatchdog = null
                notifyInFlight = false
                pumpNextNotifyLocked()
            }
        }

        override fun onCharacteristicReadRequest(
            device: BluetoothDevice,
            requestId: Int,
            offset: Int,
            characteristic: BluetoothGattCharacteristic
        ) {
            if (characteristic.uuid == OpdLinkConstants.TELEMETRY_CHAR_UUID) {
                val data = buildCurrentTelemetry().encodeBinary()
                val slice = if (offset in 0..data.size) data.copyOfRange(offset, data.size) else ByteArray(0)
                gattServer?.sendResponse(device, requestId, BluetoothGatt.GATT_SUCCESS, offset, slice)
            } else {
                gattServer?.sendResponse(device, requestId, BluetoothGatt.GATT_FAILURE, 0, null)
            }
        }

        override fun onDescriptorReadRequest(
            device: BluetoothDevice,
            requestId: Int,
            offset: Int,
            descriptor: BluetoothGattDescriptor
        ) {
            val charUuid = descriptor.characteristic?.uuid
            val valBytes = (if (charUuid != null) cccdState[charUuid] else null)
                ?: BluetoothGattDescriptor.DISABLE_NOTIFICATION_VALUE
            gattServer?.sendResponse(device, requestId, BluetoothGatt.GATT_SUCCESS, offset, valBytes)
        }

        override fun onDescriptorWriteRequest(
            device: BluetoothDevice,
            requestId: Int,
            descriptor: BluetoothGattDescriptor,
            preparedWrite: Boolean,
            responseNeeded: Boolean,
            offset: Int,
            value: ByteArray?
        ) {
            val charUuid = descriptor.characteristic?.uuid
            if (charUuid != null && value != null) {
                cccdState[charUuid] = value.copyOf()
            }
            if (responseNeeded) {
                gattServer?.sendResponse(device, requestId, BluetoothGatt.GATT_SUCCESS, offset, value)
            }
        }

        override fun onCharacteristicWriteRequest(
            device: BluetoothDevice,
            requestId: Int,
            characteristic: BluetoothGattCharacteristic,
            preparedWrite: Boolean,
            responseNeeded: Boolean,
            offset: Int,
            value: ByteArray?
        ) {
            if (responseNeeded) {
                gattServer?.sendResponse(device, requestId, BluetoothGatt.GATT_SUCCESS, offset, value)
            }
            if (characteristic.uuid != OpdLinkConstants.CONTROL_CHAR_UUID || value == null) return
            if (preparedWrite) {
                val buf = preparedWrites.getOrPut(device.address) { ByteArrayOutputStream() }
                if (offset == 0) buf.reset()
                buf.write(value)
                return
            }
            ingestControlPacket(device, value)
        }

        override fun onExecuteWrite(device: BluetoothDevice, requestId: Int, execute: Boolean) {
            gattServer?.sendResponse(device, requestId, BluetoothGatt.GATT_SUCCESS, 0, null)
            val buf = preparedWrites.remove(device.address) ?: return
            if (execute && buf.size() > 0) {
                ingestControlPacket(device, buf.toByteArray())
            }
        }
    }

    private fun ingestControlPacket(device: BluetoothDevice, packet: ByteArray) {
        val assembled = reassembler.ingest(packet) ?: return
        handleInboundControl(device, assembled.msgType, assembled.payload)
    }

    private fun handleInboundControl(device: BluetoothDevice, msgType: OpdMsgType, payload: ByteArray) {
        if (msgType == OpdMsgType.HELLO) {
            val mk = keyStore.loadMasterKey() ?: return
            val obj = try {
                JSONObject(String(payload, Charsets.UTF_8))
            } catch (_: Exception) {
                return
            }
            val nonce = base64UrlDecode(obj.optString("session_nonce")) ?: return
            if (nonce.size != 16) return
            synchronized(notifyLock) {
                cipher = OpdLinkCipherSession(mk, nonce, isPadRole = false)
            }
            // Send encrypted HELLO ACK so macOS CBCentralManager confirms key match & GATT readiness.
            val ack = JSONObject().put("ok", true).put("role", "phone")
            sendEncryptedNotify(controlChar, OpdMsgType.HELLO, ack.toString().toByteArray(Charsets.UTF_8))
            notifyTelemetry()
            return
        }

        val session = cipher ?: return
        val plain = try {
            session.decrypt(payload)
        } catch (_: Exception) {
            return
        }
        val json = try {
            JSONObject(String(plain, Charsets.UTF_8))
        } catch (_: Exception) {
            return
        }

        if (msgType == OpdMsgType.CLIPBOARD) {
            val text = json.optString("text")
            if (text.isNotEmpty()) {
                mainHandler.post {
                    try {
                        val cm = getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
                        cm.setPrimaryClip(ClipData.newPlainText("OPDLink", text))
                    } catch (_: Exception) {
                    }
                }
            }
            return
        }

        when (json.optString("cmd")) {
            "CMD_START_NET" -> {
                val prefer = json.optString("prefer", "auto")
                val idleSec = json.optInt("idle_timeout_s", 600)
                hotspot.start(
                    prefer = prefer,
                    idleTimeoutSec = idleSec,
                    onReady = { info ->
                        val rsp = JSONObject()
                            .put("cmd", "RSP_NET_READY")
                            .put("mode", info.mode)
                            .put("ssid", info.ssid)
                            .put("psk", info.psk)
                            .put("gw", info.gatewayIp)
                            .put("socks_port", info.socksPort)
                            .put("http_port", info.httpPort)
                            .put("tls_port", info.tlsPort)
                            .put("ok", true)
                        sendEncryptedNotify(controlChar, OpdMsgType.CTRL_RSP, rsp.toString().toByteArray(Charsets.UTF_8))
                        notifyTelemetry()
                    },
                    onError = { err ->
                        val rsp = JSONObject().put("cmd", "RSP_ERR").put("ok", false).put("error", err)
                        sendEncryptedNotify(controlChar, OpdMsgType.CTRL_RSP, rsp.toString().toByteArray(Charsets.UTF_8))
                    }
                )
            }
            "CMD_STOP_NET" -> {
                hotspot.stop()
                val rsp = JSONObject().put("cmd", "RSP_OK").put("ok", true)
                sendEncryptedNotify(controlChar, OpdMsgType.CTRL_RSP, rsp.toString().toByteArray(Charsets.UTF_8))
                notifyTelemetry()
            }
            "CMD_DISMISS_NOTIF" -> {
                val key = json.optString("key")
                if (key.isNotEmpty()) {
                    OpdNotificationListener.dismissByKey(key)
                }
            }
        }
    }

    fun pushOtpEvent(code: String, sender: String, app: String, pkg: String, preview: String) {
        val obj = JSONObject()
            .put("id", UUID.randomUUID().toString())
            .put("code", code)
            .put("sender", sender)
            .put("app", app)
            .put("pkg", pkg)
            .put("preview", preview.take(160))
            .put("ts", System.currentTimeMillis() / 1000.0)
            .put("ttl_s", 120)
        sendEncryptedNotify(eventChar, OpdMsgType.OTP, obj.toString().toByteArray(Charsets.UTF_8))
    }

    fun pushNotificationEvent(key: String, app: String, pkg: String, title: String, body: String, sensitive: Boolean, hasOtp: Boolean) {
        val obj = JSONObject()
            .put("key", key)
            .put("app", app)
            .put("pkg", pkg)
            .put("title", title)
            .put("body", if (sensitive) "" else body.take(300))
            .put("ts", System.currentTimeMillis() / 1000.0)
            .put("sensitive", sensitive)
            .put("has_otp", hasOtp)
        sendEncryptedNotify(eventChar, OpdMsgType.NOTIF, obj.toString().toByteArray(Charsets.UTF_8))
    }

    fun pushNotificationDismissed(key: String) {
        val obj = JSONObject()
            .put("cmd", "NOTIF_DISMISS")
            .put("key", key)
        sendEncryptedNotify(eventChar, OpdMsgType.NOTIF_DISMISS, obj.toString().toByteArray(Charsets.UTF_8))
    }

    fun pushClipboardText(text: String): Boolean {
        val obj = JSONObject()
            .put("text", text.take(4096))
            .put("ts", System.currentTimeMillis() / 1000.0)
            .put("originDeviceId", keyStore.getOrCreateDeviceId())
            .put("sha256Prefix", OpdLinkCrypto.sha256HexPrefix(text))
        return sendEncryptedNotify(eventChar, OpdMsgType.CLIPBOARD, obj.toString().toByteArray(Charsets.UTF_8))
    }

    fun notifyTelemetry() {
        val dev = connectedPad ?: return
        val ch = telemetryChar ?: return
        val bin = buildCurrentTelemetry().encodeBinary()
        synchronized(notifyLock) {
            notifyQueue.addLast(QueuedNotify(dev, ch, bin))
            pumpNextNotifyLocked()
        }
    }

    private fun sendEncryptedNotify(ch: BluetoothGattCharacteristic?, msgType: OpdMsgType, plaintext: ByteArray): Boolean {
        val dev = connectedPad ?: return false
        val targetCh = ch ?: return false
        // Serialize encrypt() + enqueue atomically so AES-GCM monotonic counters can NEVER reorder.
        synchronized(notifyLock) {
            val session = cipher ?: return false
            val enc = try {
                session.encrypt(plaintext)
            } catch (_: Exception) {
                return false
            }
            val maxPkt = (negotiatedMtu - 3).coerceIn(20, 509)
            val frags = BleFragmentCodec.encode(msgType, msgIdGen.incrementAndGet() and 0xFFFF, enc, maxPkt)
            for (pkt in frags) {
                notifyQueue.addLast(QueuedNotify(dev, targetCh, pkt))
            }
            pumpNextNotifyLocked()
            return true
        }
    }

    private fun detectNetworkTypeAndBars(): Pair<Int, Int> {
        val cm = getSystemService(ConnectivityManager::class.java) ?: return Pair(0, 0)
        val caps = cm.getNetworkCapabilities(cm.activeNetwork)
        if (caps != null) {
            if (caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)) {
                val tm = getSystemService(TelephonyManager::class.java)
                val is5g = try {
                    tm?.dataNetworkType == TelephonyManager.NETWORK_TYPE_NR
                } catch (_: SecurityException) {
                    true
                }
                val bars = try {
                    tm?.signalStrength?.level?.coerceIn(0, 4) ?: 3
                } catch (_: Exception) {
                    3
                }
                return Pair(if (is5g) 2 else 1, bars)
            }
            if (caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) {
                return Pair(3, 4)
            }
        }
        return Pair(0, 0)
    }

    private fun buildCurrentTelemetry(): PhoneTelemetry {
        val batIntent = registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
        val level = batIntent?.getIntExtra(BatteryManager.EXTRA_LEVEL, -1) ?: -1
        val scale = batIntent?.getIntExtra(BatteryManager.EXTRA_SCALE, 100) ?: 100
        val pct = if (level >= 0 && scale > 0) (level * 100) / scale else -1
        val status = batIntent?.getIntExtra(BatteryManager.EXTRA_STATUS, -1) ?: -1
        val charging = status == BatteryManager.BATTERY_STATUS_CHARGING || status == BatteryManager.BATTERY_STATUS_FULL

        val (netTypeCode, signalBars) = detectNetworkTypeAndBars()

        var caps = OpdLinkConstants.CAP_BLE_TELEMETRY or
            OpdLinkConstants.CAP_LOCAL_ONLY_HOTSPOT or
            OpdLinkConstants.CAP_NOTIF_SYNC or
            OpdLinkConstants.CAP_NOTIF_DISMISS or
            OpdLinkConstants.CAP_CLIPBOARD_SYNC
        if (cachedSupportsL3) {
            caps = caps or OpdLinkConstants.CAP_NATIVE_L3_TETHER
        }
        return PhoneTelemetry(
            batteryPct = pct,
            charging = charging,
            netTypeCode = netTypeCode,
            signalBars = signalBars,
            hotspotModeCode = hotspot.activeModeCode,
            capabilities = caps
        )
    }
}
