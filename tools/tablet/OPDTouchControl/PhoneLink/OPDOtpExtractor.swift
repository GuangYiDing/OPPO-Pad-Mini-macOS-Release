// SPDX-License-Identifier: BSD-2-Clause-Patent
// High-precision CN/EN OTP extraction, false-positive suppression
// (currency/phone/date/order/card numbers), sender extraction, and TTL dedup.

import Foundation

public struct OPDOtpExtractionResult: Equatable, Sendable {
    public let code: String
    public let sender: String?
    public let matchedKeyword: String
}

public enum OPDOtpExtractor {
    private static let cnKeywords: [String] = [
        "验证码", "校验码", "动态码", "动态密码", "登录码", "登陆码",
        "安全码", "确认码", "认证码", "短信码", "一次性密码", "验证口令",
        "随机码", "交易码", "激活码", "身份验证"
    ]

    private static let enKeywords: [String] = [
        "verification code", "security code", "login code", "sign-in code",
        "signin code", "passcode", "one-time password", "one-time code",
        "one time code", "one time password", "auth code", "authentication code",
        "confirmation code", "confirm code", "access code", "verify code",
        "2fa code", "mfa code", "otp", "pin code", "your code", "use code",
        "enter code", "code is", "code:", "is your code"
    ]

    // Patterns directly adjacent to a non-OTP number that disqualify that candidate.
    private static let negativePrefixWords: [String] = [
        "尾号", "卡号", "账号", "订单号", "订单", "运单号", "快递单号", "单号",
        "流水号", "编号", "工号", "学号", "房间号", "座位号", "车牌", "邮编",
        "余额", "消费", "支出", "收入", "转账", "扣款", "付款", "实付", "应付",
        "金额", "合计", "总计", "满", "减", "优惠", "元", "人民币", "rmb", "cny",
        "usd", "hkd", "eur", "gbp", "jpy", "¥", "￥", "$", "€", "£",
        "电话", "热线", "客服", "致电", "拨打", "联系", "手机号", "tel", "call",
        "order #", "order#", "order id", "invoice", "tracking", "account ending",
        "card ending", "ending in", "price", "total", "amount", "paid", "charge"
    ]

    private static let negativeSuffixWords: [String] = [
        "元", "块", "万", "千", "百", "年", "月", "日", "号", "时", "分", "秒",
        "分钟", "小时", "天", "gb", "mb", "kb", "tb", "kg", "km", "cm", "mm",
        "%", "折", "积分", "金币", "公里", "米", "度", "°c", "mhz", "ghz", "mah"
    ]

    // Strict regexes compiled once:
    // - Allows sentence-ending period (e.g. "719402.") while excluding decimals ("1280.00") via (?!\.\d)
    // - Allows Google-style "G-582913" prefix while excluding date/phone chains ("2026-12-21", "400-800-1234") via (?<!\d-)(?!-\d)
    private static let codeCandidateRegex = try! NSRegularExpression(
        pattern: #"(?<![A-Za-z0-9/\.])(?<!\d-)(\d{3}-\d{3}|\d{4,8}|[A-Z0-9]{6})(?![A-Za-z0-9/]|-\d|\.\d)"#,
        options: []
    )
    private static let cnSenderRegex = try! NSRegularExpression(
        pattern: #"【([^【】]{1,24})】"#,
        options: []
    )
    private static let enSenderRegex = try! NSRegularExpression(
        pattern: #"^\[([^\[\]]{1,24})\]"#,
        options: []
    )

    public static func extractSender(from text: String) -> String? {
        let ns = text as NSString
        let full = NSRange(location: 0, length: ns.length)
        if let m = cnSenderRegex.firstMatch(in: text, range: full), m.numberOfRanges >= 2 {
            let s = ns.substring(with: m.range(at: 1)).trimmingCharacters(in: .whitespacesAndNewlines)
            if !s.isEmpty { return s }
        }
        if let m = enSenderRegex.firstMatch(in: text, range: full), m.numberOfRanges >= 2 {
            let s = ns.substring(with: m.range(at: 1)).trimmingCharacters(in: .whitespacesAndNewlines)
            if !s.isEmpty { return s }
        }
        return nil
    }

    public static func extract(from text: String, title: String = "") -> OPDOtpExtractionResult? {
        let combined = title.isEmpty ? text : "\(title) \(text)"
        let lower = combined.lowercased()

        // 1. Must hit at least one explicit OTP trigger keyword.
        var keywordHits: [(keyword: String, range: NSRange)] = []
        let nsLower = lower as NSString
        for kw in cnKeywords {
            var searchLoc = 0
            while searchLoc < nsLower.length {
                let r = nsLower.range(of: kw, options: [], range: NSRange(location: searchLoc, length: nsLower.length - searchLoc))
                if r.location == NSNotFound { break }
                keywordHits.append((kw, r))
                searchLoc = r.location + r.length
            }
        }
        for kw in enKeywords {
            var searchLoc = 0
            while searchLoc < nsLower.length {
                let r = nsLower.range(of: kw, options: [], range: NSRange(location: searchLoc, length: nsLower.length - searchLoc))
                if r.location == NSNotFound { break }
                // Ensure word boundary for short ASCII keywords like "otp"
                if kw == "otp" {
                    let leftOk = (r.location == 0) || !isAsciiLetter(nsLower.character(at: r.location - 1))
                    let rightPos = r.location + r.length
                    let rightOk = (rightPos >= nsLower.length) || !isAsciiLetter(nsLower.character(at: rightPos))
                    if !(leftOk && rightOk) {
                        searchLoc = r.location + r.length
                        continue
                    }
                }
                keywordHits.append((kw, r))
                searchLoc = r.location + r.length
            }
        }
        guard !keywordHits.isEmpty else { return nil }

        // 2. Scan candidate tokens and filter out false positives.
        let nsCombined = combined as NSString
        let matches = codeCandidateRegex.matches(in: combined, range: NSRange(location: 0, length: nsCombined.length))
        guard !matches.isEmpty else { return nil }

        var best: (score: Int, code: String, keyword: String)? = nil

        for m in matches {
            let tokenRange = m.range(at: 1)
            let rawToken = nsCombined.substring(with: tokenRange)
            let normalized = rawToken.replacingOccurrences(of: "-", with: "")

            // If token contains letters (alphanumeric 6-char), require at least 1 digit AND 1 letter,
            // and require it to be strictly adjacent (within 18 chars after a keyword) and not all-uppercase common words.
            let hasLetter = normalized.unicodeScalars.contains { CharacterSet.letters.contains($0) }
            let hasDigit = normalized.unicodeScalars.contains { CharacterSet.decimalDigits.contains($0) }
            if hasLetter {
                guard hasDigit, normalized.count == 6 else { continue }
            } else {
                guard normalized.count >= 4 && normalized.count <= 8 else { continue }
            }

            // Exclude obvious years (1990..2099) unless immediately preceded by ":" / "为" / "是" / "is "
            if !hasLetter && normalized.count == 4, let yr = Int(normalized), yr >= 1990 && yr <= 2099 {
                let immediatePrefix = prefixWindow(nsCombined, before: tokenRange.location, maxLen: 4)
                let stronglyMarked = immediatePrefix.contains(":") || immediatePrefix.contains("：")
                    || immediatePrefix.hasSuffix("为") || immediatePrefix.hasSuffix("是")
                    || immediatePrefix.lowercased().hasSuffix("is ")
                if !stronglyMarked { continue }
            }

            // Exclude well-known service hotlines (10086, 10010, 10000, 95xxx, 12306)
            if !hasLetter && isKnownServiceHotline(normalized) {
                continue
            }

            // Context window around token
            let pre16 = prefixWindow(nsCombined, before: tokenRange.location, maxLen: 16).lowercased()
            let pre6 = prefixWindow(nsCombined, before: tokenRange.location, maxLen: 6).lowercased()
            let post10 = suffixWindow(nsCombined, after: tokenRange.location + tokenRange.length, maxLen: 10).lowercased()

            // Exclude decimal/currency/date/time patterns
            if isCurrencyOrDateOrTime(pre: pre6, post: post10, raw: rawToken) {
                continue
            }

            // Exclude negative prefix / suffix words immediately touching this candidate
            if hasNegativePrefix(pre16) || hasNegativeSuffix(post10) {
                continue
            }

            // Score candidate by proximity to nearest keyword
            var bestLocalScore = Int.min
            var matchedKw = keywordHits[0].keyword
            for kh in keywordHits {
                let kwEnd = kh.range.location + kh.range.length
                let kwStart = kh.range.location
                let distAfter = tokenRange.location - kwEnd
                let distBefore = kwStart - (tokenRange.location + tokenRange.length)

                if hasLetter && !(distAfter >= 0 && distAfter <= 18) {
                    continue
                }

                var score = 0
                if distAfter >= 0 && distAfter <= 36 {
                    // Strongly prefer code appearing shortly AFTER the keyword
                    score = 1000 - distAfter * 12
                } else if distBefore >= 0 && distBefore <= 28 {
                    // e.g. "482910 is your verification code" / "482910（验证码）"
                    score = 880 - distBefore * 12
                } else if distAfter > 36 && distAfter <= 90 {
                    score = 400 - distAfter * 3
                } else {
                    continue
                }

                // Prefer 6-digit codes slightly over 4-digit or 8-digit when equally close
                if !hasLetter && normalized.count == 6 {
                    score += 45
                } else if !hasLetter && normalized.count == 4 {
                    score += 20
                } else if hasLetter {
                    score -= 30
                }

                // Direct delimiter bonus (": ", "：", "为", "是", "is ")
                let tightPre = prefixWindow(nsCombined, before: tokenRange.location, maxLen: 4).trimmingCharacters(in: .whitespaces)
                if tightPre.hasSuffix(":") || tightPre.hasSuffix("：") || tightPre.hasSuffix("为") || tightPre.hasSuffix("是") || tightPre.lowercased().hasSuffix("is") {
                    score += 60
                }

                if score > bestLocalScore {
                    bestLocalScore = score
                    matchedKw = kh.keyword
                }
            }

            if bestLocalScore > Int.min {
                if best == nil || bestLocalScore > best!.score {
                    best = (bestLocalScore, normalized, matchedKw)
                }
            }
        }

        guard let winner = best else { return nil }
        let sender = extractSender(from: combined)
        return OPDOtpExtractionResult(code: winner.code, sender: sender, matchedKeyword: winner.keyword)
    }

    private static func isAsciiLetter(_ ch: unichar) -> Bool {
        (ch >= 65 && ch <= 90) || (ch >= 97 && ch <= 122)
    }

    private static func prefixWindow(_ s: NSString, before loc: Int, maxLen: Int) -> String {
        let start = max(0, loc - maxLen)
        return s.substring(with: NSRange(location: start, length: loc - start))
    }

    private static func suffixWindow(_ s: NSString, after endLoc: Int, maxLen: Int) -> String {
        guard endLoc < s.length else { return "" }
        let len = min(maxLen, s.length - endLoc)
        return s.substring(with: NSRange(location: endLoc, length: len))
    }

    private static func isKnownServiceHotline(_ digits: String) -> Bool {
        if digits == "10086" || digits == "10010" || digits == "10000" || digits == "12306" || digits == "12315" || digits == "12345" {
            return true
        }
        if digits.count == 5 && (digits.hasPrefix("95") || digits.hasPrefix("96")) {
            return true
        }
        return false
    }

    private static func isCurrencyOrDateOrTime(pre: String, post: String, raw: String) -> Bool {
        // Check decimal fraction or currency symbols right next to token
        let trimPre = pre.trimmingCharacters(in: .whitespaces)
        if trimPre.hasSuffix("¥") || trimPre.hasSuffix("￥") || trimPre.hasSuffix("$")
            || trimPre.hasSuffix("€") || trimPre.hasSuffix("£") {
            return true
        }
        // Decimal number like 1234.56 (regex already blocks `.` immediately after, double-check)
        if post.hasPrefix(".") && post.count >= 2 {
            let second = post[post.index(after: post.startIndex)]
            if second.isNumber { return true }
        }
        // Time like 12:30 or :30
        if trimPre.hasSuffix(":") && raw.count == 4 && post.hasPrefix(":") {
            return true
        }
        // 8-digit YYYYMMDD date (e.g. 20261221)
        if raw.count == 8, let y = Int(raw.prefix(4)), let m = Int(raw.dropFirst(4).prefix(2)), let d = Int(raw.suffix(2)) {
            if (y >= 2000 && y <= 2099) && (m >= 1 && m <= 12) && (d >= 1 && d <= 31) {
                return true
            }
        }
        return false
    }

    private static func hasNegativePrefix(_ pre: String) -> Bool {
        // Only inspect the segment AFTER the last punctuation/clause break so earlier sentences don't poison the OTP.
        let clauseDelims = CharacterSet(charactersIn: "，,。.;；!！?？\n")
        let tail: String
        if let r = pre.rangeOfCharacter(from: clauseDelims, options: .backwards) {
            tail = String(pre[r.upperBound...])
        } else {
            tail = pre
        }
        // If this clause already contains an explicit OTP keyword closer to the number, don't reject.
        for kw in cnKeywords where tail.contains(kw) { return false }
        for kw in enKeywords where tail.contains(kw) { return false }

        let trimmed = tail.trimmingCharacters(in: .whitespaces)
        for bad in negativePrefixWords {
            if trimmed.contains(bad) {
                return true
            }
        }
        return false
    }

    private static func hasNegativeSuffix(_ post: String) -> Bool {
        let trimmed = post.trimmingCharacters(in: .whitespaces)
        for bad in negativeSuffixWords {
            if trimmed.hasPrefix(bad) {
                return true
            }
        }
        return false
    }
}

// MARK: - OTP Deduplicator & Active Suggestion Tracker (60s Keyboard TopBar Window)

public struct OPDOtpSuggestion: Equatable, Sendable {
    public let id: String
    public let code: String
    public let source: String
    public let receivedAt: TimeInterval
    public let expiresAt: TimeInterval

    public init(id: String, code: String, source: String, receivedAt: TimeInterval, expiresAt: TimeInterval) {
        self.id = id
        self.code = code
        self.source = source
        self.receivedAt = receivedAt
        self.expiresAt = expiresAt
    }

    public func isValid(at now: TimeInterval = Date().timeIntervalSince1970) -> Bool {
        now <= expiresAt
    }
}

public struct OPDOtpDeduplicator: Sendable {
    private var seen: [String: TimeInterval] = [:]
    public private(set) var activeSuggestion: OPDOtpSuggestion? = nil
    public let suggestionTTL: TimeInterval

    public init(suggestionTTL: TimeInterval = OPDLinkConstants.defaultOtpSuggestionTTL) {
        self.suggestionTTL = suggestionTTL
    }

    /// Returns true if this OTP is fresh (not a duplicate within TTL), and updates `activeSuggestion`.
    @discardableResult
    public mutating func accept(_ msg: OPDOtpMessage, now: TimeInterval = Date().timeIntervalSince1970) -> Bool {
        prune(now: now)
        let dedupKey = "\(msg.code)|\(msg.sender.lowercased())"
        if let exp = seen[dedupKey], exp > now {
            return false
        }
        let ttl = TimeInterval(max(10, min(msg.ttl_s, 300)))
        seen[dedupKey] = now + ttl
        let src = msg.sender.isEmpty ? (msg.app.isEmpty ? "手机" : msg.app) : msg.sender
        activeSuggestion = OPDOtpSuggestion(
            id: msg.id,
            code: msg.code,
            source: src,
            receivedAt: now,
            expiresAt: now + min(suggestionTTL, ttl)
        )
        return true
    }

    public mutating func consumeActiveSuggestion() {
        activeSuggestion = nil
    }

    public mutating func currentValidSuggestion(now: TimeInterval = Date().timeIntervalSince1970) -> OPDOtpSuggestion? {
        prune(now: now)
        if let s = activeSuggestion, s.isValid(at: now) {
            return s
        }
        activeSuggestion = nil
        return nil
    }

    public mutating func prune(now: TimeInterval) {
        seen = seen.filter { $0.value > now }
        if let s = activeSuggestion, !s.isValid(at: now) {
            activeSuggestion = nil
        }
    }
}
