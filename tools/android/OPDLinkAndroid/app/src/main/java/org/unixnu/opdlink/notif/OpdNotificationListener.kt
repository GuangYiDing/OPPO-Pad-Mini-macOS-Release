// SPDX-License-Identifier: BSD-2-Clause-Patent
package org.unixnu.opdlink.notif

import android.app.KeyguardManager
import android.app.Notification
import android.service.notification.NotificationListenerService
import android.service.notification.StatusBarNotification
import org.unixnu.opdlink.ble.OpdLinkForegroundService
import org.unixnu.opdlink.otp.OpdOtpExtractor

/**
 * Rootless NotificationListenerService (docs/38 PL2.3 & PL3.3):
 *   - Extracts CN/EN OTP locally and pushes immediately over BLE even without Wi-Fi
 *   - Respects package denylist & lockscreen redaction
 *   - Supports remote cancelNotification(key) from OPPO Pad Mini
 */
class OpdNotificationListener : NotificationListenerService() {
    companion object {
        @Volatile
        private var activeInstance: OpdNotificationListener? = null

        private val defaultDenylist = setOf(
            "android",
            "com.android.systemui",
            "org.unixnu.opdlink"
        )

        fun dismissByKey(key: String) {
            try {
                activeInstance?.cancelNotification(key)
            } catch (_: Exception) {
            }
        }
    }

    override fun onListenerConnected() {
        super.onListenerConnected()
        activeInstance = this
    }

    override fun onListenerDisconnected() {
        if (activeInstance === this) activeInstance = null
        super.onListenerDisconnected()
    }

    override fun onNotificationRemoved(sbn: StatusBarNotification?) {
        val key = sbn?.key ?: return
        if (sbn.packageName in defaultDenylist) return
        OpdLinkForegroundService.instance?.pushNotificationDismissed(key)
    }

    override fun onNotificationPosted(sbn: StatusBarNotification?) {
        sbn ?: return
        val pkg = sbn.packageName ?: return
        if (pkg in defaultDenylist) return
        if (sbn.isOngoing) return

        val extras = sbn.notification?.extras ?: return
        val title = extras.getCharSequence(Notification.EXTRA_TITLE)?.toString().orEmpty()
        val text = extras.getCharSequence(Notification.EXTRA_BIG_TEXT)?.toString()
            ?: extras.getCharSequence(Notification.EXTRA_TEXT)?.toString().orEmpty()
        if (title.isEmpty() && text.isEmpty()) return

        val appLabel = try {
            val ai = packageManager.getApplicationInfo(pkg, 0)
            packageManager.getApplicationLabel(ai).toString()
        } catch (_: Exception) {
            pkg
        }

        val km = getSystemService(KeyguardManager::class.java)
        val isLocked = km?.isKeyguardLocked == true
        val sensitive = isLocked && (sbn.notification.visibility == Notification.VISIBILITY_PRIVATE || sbn.notification.visibility == Notification.VISIBILITY_SECRET)

        val svc = OpdLinkForegroundService.instance ?: return
        val otp = if (!sensitive) OpdOtpExtractor.extract(text, title) else null
        if (otp != null) {
            svc.pushOtpEvent(
                code = otp.code,
                sender = otp.sender ?: title.ifEmpty { appLabel },
                app = appLabel,
                pkg = pkg,
                preview = text
            )
        } else {
            svc.pushNotificationEvent(
                key = sbn.key,
                app = appLabel,
                pkg = pkg,
                title = title,
                body = text,
                sensitive = sensitive,
                hasOtp = false
            )
        }
    }
}
