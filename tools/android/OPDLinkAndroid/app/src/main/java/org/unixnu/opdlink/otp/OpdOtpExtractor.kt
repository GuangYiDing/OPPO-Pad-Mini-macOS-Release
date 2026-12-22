// SPDX-License-Identifier: BSD-2-Clause-Patent
package org.unixnu.opdlink.otp

data class OtpMatch(val code: String, val sender: String?)

/**
 * Local CN/EN OTP extractor mirrored 1:1 with macOS OPDOtpExtractor.swift
 * (context keyword required + currency/phone/date/time/order/hotline false-positive exclusion).
 */
object OpdOtpExtractor {
    private val cnKeywords = listOf(
        "验证码", "校验码", "动态码", "动态密码", "登录码", "登陆码",
        "安全码", "确认码", "认证码", "短信码", "一次性密码", "验证口令",
        "随机码", "交易码", "激活码", "身份验证"
    )
    private val enKeywords = listOf(
        "verification code", "security code", "login code", "sign-in code",
        "passcode", "one-time password", "one-time code", "auth code",
        "confirmation code", "confirm code", "2fa code", "otp", "pin code",
        "your code", "use code", "enter code", "code is", "code:"
    )
    private val badPrefixes = listOf(
        "尾号", "卡号", "账号", "订单号", "订单", "运单号", "快递单号", "单号",
        "余额", "消费", "支出", "收入", "转账", "实付", "金额", "扣款", "付款",
        "人民币", "rmb", "cny", "usd", "元", "¥", "￥", "$",
        "电话", "热线", "客服", "致电", "拨打", "order #", "order ", "invoice", "tracking", "ending"
    )
    private val badSuffixes = listOf(
        "元", "块", "万", "年", "月", "日", "号", "分钟", "小时", "天", "分", "秒", "gb", "mb", "kb", "%", "折"
    )
    private val hotlines = setOf("10086", "10010", "10000", "12306", "12315", "12345")
    private val candidateRegex = Regex("""(?<![A-Za-z0-9/.])(?<!\d-)(\d{3}-\d{3}|\d{4,8}|[A-Z0-9]{6})(?![A-Za-z0-9/]|-\d|\.\d)""")
    private val cnSenderRegex = Regex("""【([^【】]{1,24})】""")
    private val enSenderRegex = Regex("""^\[([^\[\]]{1,24})]""")

    fun extract(text: String, title: String = ""): OtpMatch? {
        val combined = if (title.isEmpty()) text else "$title $text"
        val lower = combined.lowercase()

        val kwPositions = mutableListOf<IntRange>()
        for (kw in cnKeywords) {
            var idx = lower.indexOf(kw)
            while (idx >= 0) {
                kwPositions.add(idx until (idx + kw.length))
                idx = lower.indexOf(kw, idx + kw.length)
            }
        }
        for (kw in enKeywords) {
            var idx = lower.indexOf(kw)
            while (idx >= 0) {
                val ok = if (kw == "otp") {
                    val lOk = idx == 0 || !lower[idx - 1].isLetter()
                    val rPos = idx + kw.length
                    val rOk = rPos >= lower.length || !lower[rPos].isLetter()
                    lOk && rOk
                } else true
                if (ok) kwPositions.add(idx until (idx + kw.length))
                idx = lower.indexOf(kw, idx + kw.length)
            }
        }
        if (kwPositions.isEmpty()) return null

        var bestScore = Int.MIN_VALUE
        var bestCode: String? = null

        for (m in candidateRegex.findAll(combined)) {
            val raw = m.groupValues[1]
            val norm = raw.replace("-", "")
            val hasLetter = norm.any { it.isLetter() }
            val hasDigit = norm.any { it.isDigit() }
            if (hasLetter && (!hasDigit || norm.length != 6)) continue
            if (!hasLetter && norm.length !in 4..8) continue
            if (!hasLetter && (norm in hotlines || (norm.length == 5 && (norm.startsWith("95") || norm.startsWith("96"))))) continue

            val start = m.range.first
            val end = m.range.last + 1
            val pre16 = combined.substring(maxOf(0, start - 16), start).lowercase()
            val post10 = combined.substring(end, minOf(combined.length, end + 10)).lowercase().trimStart()

            // Exclude HH:MM timestamps (e.g., 14:30)
            if (start > 0 && combined[start - 1] == ':' && start >= 2 && combined[start - 2].isDigit()) continue
            if (end < combined.length && combined[end] == ':' && end + 1 < combined.length && combined[end + 1].isDigit()) continue

            // Exclude 4-digit years (1990..2099) unless directly preceded by OTP delimiter
            if (!hasLetter && norm.length == 4) {
                val yr = norm.toIntOrNull()
                if (yr != null && yr in 1990..2099) {
                    val tight = pre16.takeLast(4)
                    if (!tight.contains(":") && !tight.contains("：") && !tight.endsWith("为") && !tight.endsWith("是")) continue
                }
            }
            // Exclude 8-digit YYYYMMDD dates (e.g. 20261221)
            if (!hasLetter && norm.length == 8) {
                val yr = norm.substring(0, 4).toIntOrNull()
                val mo = norm.substring(4, 6).toIntOrNull()
                val dy = norm.substring(6, 8).toIntOrNull()
                if (yr != null && yr in 1990..2099 && mo != null && mo in 1..12 && dy != null && dy in 1..31) continue
            }

            if (pre16.trimEnd().let { it.endsWith("¥") || it.endsWith("￥") || it.endsWith("$") }) continue
            if (badSuffixes.any { post10.startsWith(it) }) continue

            val clauseTail = pre16.substringAfterLast('，').substringAfterLast(',').substringAfterLast('。').substringAfterLast('.')
            val clauseHasKw = cnKeywords.any { clauseTail.contains(it) } || enKeywords.any { clauseTail.contains(it) }
            if (!clauseHasKw && badPrefixes.any { clauseTail.contains(it) }) continue

            for (kr in kwPositions) {
                val distAfter = start - (kr.last + 1)
                val distBefore = kr.first - end
                if (hasLetter && distAfter !in 0..18) continue
                var score = when {
                    distAfter in 0..36 -> 1000 - distAfter * 12
                    distBefore in 0..28 -> 880 - distBefore * 12
                    distAfter in 37..90 -> 400 - distAfter * 3
                    else -> continue
                }
                if (!hasLetter && norm.length == 6) score += 45
                val tightPre = pre16.trimEnd().takeLast(2)
                if (tightPre.endsWith(":") || tightPre.endsWith("：") || tightPre.endsWith("是") || tightPre.endsWith("为")) {
                    score += 60
                }
                if (score > bestScore) {
                    bestScore = score
                    bestCode = norm
                }
            }
        }

        val winner = bestCode ?: return null
        val sender = cnSenderRegex.find(combined)?.groupValues?.get(1)?.trim()
            ?: enSenderRegex.find(combined)?.groupValues?.get(1)?.trim()
        return OtpMatch(winner, sender)
    }
}
