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
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.BatteryManager
import android.os.IBinder
import android.os.ParcelUuid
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
import java.util.UUID
import java.util.concurrent.atomic.AtomicInteger

/**
 * Android 14+ FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE service hosting the OPDLink v1
 * BLE GATT Server (TELEMETRY / CONTROL / EVENT_STREAM) + HotspotController (docs/38 PL2.3).
 */
class OpdLinkForegroundService : Service() {
    companion object {
        private const val CHANNEL_ID = "opdlink_connected_device"
        private const val NOTIF_ID = 2515
        private val CCCD_UUID: UUID = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb")

        @Volatile
        var instance: OpdLinkForegroundService? = null
            private set
    }

    private lateinit var keyStore: OpdKeyStore
    private lateinit var hotspot: HotspotController
    private var gattServer: BluetoothGattServer? = null
    private var connectedPad: BluetoothDevice? = null
    private var negotiatedMtu: Int = 247
    private var cipher: OpdLinkCipherSession? = null
    private val reassembler = BleFragmentReassembler()
    private val msgIdGen = AtomicInteger(1)

    private var telemetryChar: BluetoothGattCharacteristic? = null
    private var controlChar: BluetoothGattCharacteristic? = null
    private var eventChar: BluetoothGattCharacteristic? = null

    override fun onCreate() {
        super.onCreate()
        instance = this
        keyStore = OpdKeyStore(this)
        hotspot = HotspotController(this)
        startForegroundNotification()
        startBleGattServer()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        return START_STICKY
    }

    override fun onDestroy() {
        instance = null
        hotspot.stop()
        stopBleGattServer()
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
        val bm = getSystemService(BluetoothManager::class.java) ?: return
        val adapter: BluetoothAdapter = bm.adapter ?: return
        if (!adapter.isEnabled) return

        val server = bm.openGattServer(this, gattCallback) ?: return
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

        val adv = adapter.bluetoothLeAdvertiser ?: return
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
        adv.startAdvertising(settings, data, advCallback)
    }

    @SuppressLint("MissingPermission")
    private fun stopBleGattServer() {
        try {
            val bm = getSystemService(BluetoothManager::class.java)
            bm?.adapter?.bluetoothLeAdvertiser?.stopAdvertising(advCallback)
            gattServer?.close()
        } catch (_: Exception) {
        }
        gattServer = null
        connectedPad = null
        cipher = null
    }

    private val advCallback = object : AdvertiseCallback() {}

    @SuppressLint("MissingPermission")
    private val gattCallback = object : BluetoothGattServerCallback() {
        override fun onConnectionStateChange(device: BluetoothDevice, status: Int, newState: Int) {
            if (newState == BluetoothProfile.STATE_CONNECTED) {
                connectedPad = device
                reassembler.reset()
            } else if (newState == BluetoothProfile.STATE_DISCONNECTED) {
                if (connectedPad?.address == device.address) {
                    connectedPad = null
                    cipher = null
                    reassembler.reset()
                    hotspot.stop()
                }
            }
        }

        override fun onMtuChanged(device: BluetoothDevice, mtu: Int) {
            negotiatedMtu = mtu.coerceIn(23, 512)
        }

        override fun onCharacteristicReadRequest(
            device: BluetoothDevice,
            requestId: Int,
            offset: Int,
            characteristic: BluetoothGattCharacteristic
        ) {
            if (characteristic.uuid == OpdLinkConstants.TELEMETRY_CHAR_UUID) {
                val data = buildCurrentTelemetry().encodeBinary()
                gattServer?.sendResponse(device, requestId, BluetoothGatt.GATT_SUCCESS, offset, data)
            } else {
                gattServer?.sendResponse(device, requestId, BluetoothGatt.GATT_FAILURE, 0, null)
            }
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
            if (responseNeeded) {
                gattServer?.sendResponse(device, requestId, BluetoothGatt.GATT_SUCCESS, 0, null)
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
                gattServer?.sendResponse(device, requestId, BluetoothGatt.GATT_SUCCESS, 0, null)
            }
            if (characteristic.uuid != OpdLinkConstants.CONTROL_CHAR_UUID || value == null) return
            val assembled = reassembler.ingest(value) ?: return
            handleInboundControl(device, assembled.msgType, assembled.payload)
        }
    }

    private fun handleInboundControl(device: BluetoothDevice, msgType: OpdMsgType, payload: ByteArray) {
        if (msgType == OpdMsgType.HELLO) {
            val mk = keyStore.loadMasterKey() ?: return
            val obj = JSONObject(String(payload, Charsets.UTF_8))
            val nonce = base64UrlDecode(obj.optString("session_nonce")) ?: return
            if (nonce.size != 16) return
            cipher = OpdLinkCipherSession(mk, nonce, isPadRole = false)
            notifyTelemetry()
            return
        }

        val session = cipher ?: return
        val plain = try {
            session.decrypt(payload)
        } catch (_: Exception) {
            return
        }
        val json = JSONObject(String(plain, Charsets.UTF_8))

        if (msgType == OpdMsgType.CLIPBOARD) {
            val text = json.optString("text")
            if (text.isNotEmpty()) {
                val cm = getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
                cm.setPrimaryClip(ClipData.newPlainText("OPDLink", text))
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

    fun pushClipboardText(text: String) {
        val obj = JSONObject()
            .put("text", text.take(4096))
            .put("ts", System.currentTimeMillis() / 1000.0)
            .put("originDeviceId", keyStore.getOrCreateDeviceId())
            .put("sha256Prefix", OpdLinkCrypto.sha256HexPrefix(text))
        sendEncryptedNotify(eventChar, OpdMsgType.CLIPBOARD, obj.toString().toByteArray(Charsets.UTF_8))
    }

    @SuppressLint("MissingPermission")
    fun notifyTelemetry() {
        val dev = connectedPad ?: return
        val ch = telemetryChar ?: return
        val bin = buildCurrentTelemetry().encodeBinary()
        gattServer?.notifyCharacteristicChanged(dev, ch, false, bin)
    }

    @SuppressLint("MissingPermission")
    private fun sendEncryptedNotify(ch: BluetoothGattCharacteristic?, msgType: OpdMsgType, plaintext: ByteArray) {
        val dev = connectedPad ?: return
        val targetCh = ch ?: return
        val session = cipher ?: return
        val enc = try {
            session.encrypt(plaintext)
        } catch (_: Exception) {
            return
        }
        val maxPkt = (negotiatedMtu - 3).coerceIn(20, 509)
        val frags = BleFragmentCodec.encode(msgType, msgIdGen.incrementAndGet() and 0xFFFF, enc, maxPkt)
        for (pkt in frags) {
            gattServer?.notifyCharacteristicChanged(dev, targetCh, false, pkt)
        }
    }

    private fun buildCurrentTelemetry(): PhoneTelemetry {
        val batIntent = registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
        val level = batIntent?.getIntExtra(BatteryManager.EXTRA_LEVEL, -1) ?: -1
        val scale = batIntent?.getIntExtra(BatteryManager.EXTRA_SCALE, 100) ?: 100
        val pct = if (level >= 0 && scale > 0) (level * 100) / scale else -1
        val status = batIntent?.getIntExtra(BatteryManager.EXTRA_STATUS, -1) ?: -1
        val charging = status == BatteryManager.BATTERY_STATUS_CHARGING || status == BatteryManager.BATTERY_STATUS_FULL

        var caps = OpdLinkConstants.CAP_BLE_TELEMETRY or
            OpdLinkConstants.CAP_LOCAL_ONLY_HOTSPOT or
            OpdLinkConstants.CAP_NOTIF_SYNC or
            OpdLinkConstants.CAP_NOTIF_DISMISS or
            OpdLinkConstants.CAP_CLIPBOARD_SYNC
        if (TetherCapabilityDetector.supportsNativeL3(this)) {
            caps = caps or OpdLinkConstants.CAP_NATIVE_L3_TETHER
        }
        return PhoneTelemetry(
            batteryPct = pct,
            charging = charging,
            netTypeCode = 2, // 5G default indicator when cellular active
            signalBars = 4,
            hotspotModeCode = hotspot.activeModeCode,
            capabilities = caps
        )
    }
}
