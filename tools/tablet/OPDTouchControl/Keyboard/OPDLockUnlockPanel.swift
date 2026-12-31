// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDLockUnlockPanel — floating frosted-glass unlock popover hosted above the
// native Aqua lock screen's avatar and password field (PIN / pattern entry;
// full system password switches to the floating compact QWERTY popover).

import Combine
import Darwin
import SwiftUI

/// Sleep-aware monotonic clock (`CLOCK_MONOTONIC` advances across macOS sleep
/// while remaining immune to NTP / manual wall-clock step-backs).
func opdLockMonotonicNow() -> TimeInterval {
    Double(clock_gettime_nsec_np(CLOCK_MONOTONIC)) / 1_000_000_000.0
}

/// Same callback shape OPDUnlock's plugin uses, so the controller can be wired
/// to opd-unlockd's verify_pin / verify_pattern with no adapter.
typealias OPDLockVerifyDone = (_ ok: Bool, _ errCode: String?, _ failCnt: Int, _ cdRem: Int, _ triesLeft: Int, _ forceNat: Bool) -> Void

// MARK: - 120 Hz spring shake (ported from OPDUnlock OPDShakeEffect)

struct OPDLockShakeEffect: GeometryEffect {
    var animatableData: CGFloat

    func effectValue(size: CGSize) -> ProjectionTransform {
        let dx = sin(animatableData * .pi * 6.0) * 12.0 * (1.0 - min(animatableData, 1.0) * 0.25)
        return ProjectionTransform(CGAffineTransform(translationX: dx, y: 0))
    }
}

// MARK: - Floating unlock panel

struct OPDLockUnlockPanel: View {
    let pinEnabled: Bool
    let patternEnabled: Bool
    let initialMode: OPDLockUnlockMode
    let defaultMode: String
    let initialForceNative: Bool
    let hidePattern: Bool

    let onVerifyPin: (String, @escaping OPDLockVerifyDone) -> Void
    let onVerifyPattern: (String, @escaping OPDLockVerifyDone) -> Void
    let onSwitchToPassword: () -> Void
    let onDismiss: () -> Void

    @State private var mode: OPDLockUnlockMode
    @State private var enteredPin: String = ""
    @State private var isVerifying: Bool = false
    @State private var isErrorState: Bool = false
    @State private var errorShakeGeneration: UInt64 = 0
    @State private var shakeTrigger: CGFloat = 0
    @State private var bannerMessage: String
    @State private var cooldownSec: Int
    @State private var cooldownDeadline: TimeInterval?
    @State private var forceNative: Bool
    @State private var unlockedPulse: Bool = false
    @State private var unlockPulseTask: Task<Void, Never>?
    @State private var delayedPasswordSwitchTask: Task<Void, Never>?
    @State private var verifyGeneration: UInt64 = 0
    @State private var isCurrentlyPresented: Bool

    var autoSubmitLength: Int?
    var resetToken: Int = 0
    var lockoutGeneration: Int = 0
    var lockoutFailCount: Int = 0
    var lockoutCooldownRemaining: Int = 0
    var lockoutDeadline: TimeInterval? = nil
    var lockoutTriesUntilNextLock: Int = 0
    var embeddedInMorphShell: Bool = false
    var fixedCardSize: CGSize? = nil
    var isPresented: Bool = true
    var contentRevealed: Bool = true
    var reduceMotion: Bool = false
    var onForceNativePassword: ((_ markVaultCorrupt: Bool) -> Void)? = nil

    private static let unlockPulseTimeoutSec = 10.0

    init(
        pinEnabled: Bool,
        patternEnabled: Bool,
        initialMode: OPDLockUnlockMode,
        defaultMode: String = "pin",
        initialForceNative: Bool = false,
        hidePattern: Bool,
        autoSubmitLength: Int? = nil,
        initialFailCount: Int = 0,
        initialCooldownRemaining: Int = 0,
        initialTriesUntilNextLock: Int = 0,
        resetToken: Int = 0,
        lockoutGeneration: Int = 0,
        lockoutFailCount: Int = 0,
        lockoutCooldownRemaining: Int = 0,
        lockoutDeadline: TimeInterval? = nil,
        lockoutTriesUntilNextLock: Int = 0,
        embeddedInMorphShell: Bool = false,
        fixedCardSize: CGSize? = nil,
        isPresented: Bool = true,
        contentRevealed: Bool = true,
        reduceMotion: Bool = false,
        onForceNativePassword: ((_ markVaultCorrupt: Bool) -> Void)? = nil,
        onVerifyPin: @escaping (String, @escaping OPDLockVerifyDone) -> Void,
        onVerifyPattern: @escaping (String, @escaping OPDLockVerifyDone) -> Void,
        onSwitchToPassword: @escaping () -> Void,
        onDismiss: @escaping () -> Void
    ) {
        self.pinEnabled = pinEnabled
        self.patternEnabled = patternEnabled
        self.initialMode = initialMode
        self.defaultMode = defaultMode
        self.initialForceNative = initialForceNative
        self.hidePattern = hidePattern
        self.autoSubmitLength = autoSubmitLength
        self.resetToken = resetToken
        self.lockoutGeneration = lockoutGeneration
        self.lockoutFailCount = lockoutFailCount
        self.lockoutCooldownRemaining = lockoutCooldownRemaining
        self.lockoutDeadline = lockoutDeadline
        self.lockoutTriesUntilNextLock = lockoutTriesUntilNextLock
        self.embeddedInMorphShell = embeddedInMorphShell
        self.fixedCardSize = fixedCardSize
        self.isPresented = isPresented
        self.contentRevealed = contentRevealed
        self.reduceMotion = reduceMotion
        self.onForceNativePassword = onForceNativePassword
        self.onVerifyPin = onVerifyPin
        self.onVerifyPattern = onVerifyPattern
        self.onSwitchToPassword = onSwitchToPassword
        self.onDismiss = onDismiss
        // Initialise directly without waiting for .onAppear (which may never
        // fire when an NSHostingView is added hidden inside a private lock space).
        let startMode = OPDLockUnlockPanelStatePolicy.resolvedDisplayMode(
            current: initialMode,
            pinEnabled: pinEnabled,
            patternEnabled: patternEnabled,
            defaultMode: defaultMode,
            forceNative: initialForceNative
        )
        _mode = State(initialValue: startMode)
        _forceNative = State(initialValue: initialForceNative)
        _isCurrentlyPresented = State(initialValue: isPresented)
        let now = opdLockMonotonicNow()
        let initDeadline: TimeInterval? = {
            if let d = lockoutDeadline {
                return OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(deadline: d, now: now) > 0 ? d : nil
            }
            let cd = max(0, initialCooldownRemaining)
            return cd > 0 ? now + TimeInterval(cd) : nil
        }()
        let initCd = OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(deadline: initDeadline, now: now)
        _cooldownSec = State(initialValue: initCd)
        _cooldownDeadline = State(initialValue: initDeadline)
        if initCd > 0 {
            _bannerMessage = State(initialValue: "请 \(initCd) 秒后重试")
        } else if initialFailCount > 0 && initialTriesUntilNextLock > 0 {
            _bannerMessage = State(initialValue: "剩余 \(initialTriesUntilNextLock) 次机会")
        } else {
            _bannerMessage = State(initialValue: "")
        }
    }

    private var statusSyncKey: String {
        "\(pinEnabled ? 1 : 0)-\(patternEnabled ? 1 : 0)-\(defaultMode)-\(initialForceNative ? 1 : 0)"
    }

    private func armCooldown(_ seconds: Int, explicitDeadline: TimeInterval? = nil) {
        let now = opdLockMonotonicNow()
        let deadline: TimeInterval? = {
            if let explicitDeadline {
                return OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(deadline: explicitDeadline, now: now) > 0
                    ? explicitDeadline : nil
            }
            let clamped = max(0, seconds)
            return clamped > 0 ? now + TimeInterval(clamped) : nil
        }()
        let rem = OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(deadline: deadline, now: now)
        cooldownSec = rem
        cooldownDeadline = deadline
        if rem > 0 {
            bannerMessage = "请 \(rem) 秒后重试"
        }
    }

    // MARK: Entry plumbing

    private var entryLocked: Bool { isVerifying || cooldownSec > 0 || forceNative || unlockedPulse }

    private func triggerErrorShake(_ msg: String) {
        bannerMessage = msg
        isErrorState = true
        errorShakeGeneration &+= 1
        let gen = errorShakeGeneration
        withAnimation(.linear(duration: 0.38)) {
            shakeTrigger += 1.0
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.55) {
            guard errorShakeGeneration == gen else { return }
            isErrorState = false
        }
    }

    private func handleDigit(_ d: String) {
        let maxLen = autoSubmitLength ?? OPDLockPinEntryBuffer.pinLengthRange.upperBound
        var st = OPDLockUnlockEntryState(enteredPin: enteredPin, bannerMessage: bannerMessage)
        let shouldSubmit = st.appendDigit(
            d,
            maxLength: maxLen,
            autoSubmitLength: autoSubmitLength,
            entryLocked: entryLocked
        )
        enteredPin = st.enteredPin
        bannerMessage = st.bannerMessage
        if shouldSubmit {
            submitPin()
        }
    }

    private func handleDelete() {
        var st = OPDLockUnlockEntryState(enteredPin: enteredPin, bannerMessage: bannerMessage)
        st.deleteLast(entryLocked: entryLocked)
        enteredPin = st.enteredPin
        bannerMessage = st.bannerMessage
    }

    private func submitPin() {
        guard !isVerifying, !enteredPin.isEmpty else { return }
        let pin = enteredPin
        verifyGeneration &+= 1
        let gen = verifyGeneration
        isVerifying = true
        onVerifyPin(pin) { ok, errCode, failCnt, cdRem, triesLeft, forceNat in
            guard verifyGeneration == gen else { return }
            isVerifying = false
            if ok {
                markUnlocking()
                return
            }
            enteredPin = ""
            handleAuthFailure(errCode: errCode, failCnt: failCnt, cdRem: cdRem,
                              triesLeft: triesLeft, forceNat: forceNat)
        }
    }

    private func submitPattern(_ nodes: [Int]) {
        guard !entryLocked else { return }
        if nodes.count < 4 {
            triggerErrorShake("至少连接 4 个点")
            return
        }
        let patStr = nodes.map(String.init).joined(separator: "-")
        bannerMessage = ""
        verifyGeneration &+= 1
        let gen = verifyGeneration
        isVerifying = true
        onVerifyPattern(patStr) { ok, errCode, failCnt, cdRem, triesLeft, forceNat in
            guard verifyGeneration == gen else { return }
            isVerifying = false
            if ok {
                markUnlocking()
                return
            }
            handleAuthFailure(errCode: errCode, failCnt: failCnt, cdRem: cdRem,
                              triesLeft: triesLeft, forceNat: forceNat)
        }
    }

    private func markUnlocking() {
        unlockPulseTask?.cancel()
        unlockedPulse = true
        bannerMessage = ""
        enteredPin = ""
        unlockPulseTask = Task { @MainActor in
            try? await Task.sleep(for: .seconds(Self.unlockPulseTimeoutSec))
            guard !Task.isCancelled, unlockedPulse else { return }
            unlockedPulse = false
            enteredPin = ""
            triggerErrorShake("解锁未生效，请重试")
        }
    }

    func resetEntry() {
        guard !unlockedPulse else { return }
        enteredPin = ""
    }

    func noteLockoutState(failCount: Int, cooldownRemaining: Int, deadline: TimeInterval?, triesUntilNextLock: Int) {
        guard !unlockedPulse else { return }
        let now = opdLockMonotonicNow()
        let effectiveRem = deadline.map { OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(deadline: $0, now: now) } ?? cooldownRemaining
        if effectiveRem > 0 {
            armCooldown(effectiveRem, explicitDeadline: deadline)
        } else if failCount > 0 && triesUntilNextLock > 0 {
            cooldownSec = 0
            cooldownDeadline = nil
            bannerMessage = "剩余 \(triesUntilNextLock) 次机会"
        } else {
            cooldownSec = 0
            cooldownDeadline = nil
            bannerMessage = ""
        }
    }

    private func scheduleDelayedPasswordSwitch(delayMs: Int) {
        delayedPasswordSwitchTask?.cancel()
        guard isCurrentlyPresented else { return }
        delayedPasswordSwitchTask = Task { @MainActor in
            try? await Task.sleep(for: .milliseconds(delayMs))
            guard !Task.isCancelled, isCurrentlyPresented else {
                delayedPasswordSwitchTask = nil
                return
            }
            delayedPasswordSwitchTask = nil
            switchMode(.password)
        }
    }

    private func cancelPendingTransientTasks() {
        verifyGeneration &+= 1
        errorShakeGeneration &+= 1
        isErrorState = false
        isVerifying = false
        unlockPulseTask?.cancel()
        unlockPulseTask = nil
        unlockedPulse = false
        delayedPasswordSwitchTask?.cancel()
        delayedPasswordSwitchTask = nil
        let rem = OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(
            deadline: cooldownDeadline,
            now: opdLockMonotonicNow()
        )
        if rem <= 0 {
            cooldownSec = 0
            cooldownDeadline = nil
        }
        var st = OPDLockUnlockEntryState(enteredPin: enteredPin, bannerMessage: bannerMessage)
        st.clearForDismiss(hasActiveCooldown: rem > 0)
        enteredPin = st.enteredPin
        bannerMessage = st.bannerMessage
    }

    private func escalateForceNative(_ msg: String, markVaultCorrupt: Bool = false) {
        forceNative = true
        triggerErrorShake(msg)
        // Schedule the delayed morph BEFORE updating controller status so
        // .onChange(of: statusSyncKey) respects the 420 ms error banner beat
        // and keeps pattern mode intact instead of flashing to PIN.
        scheduleDelayedPasswordSwitch(delayMs: 420)
        onForceNativePassword?(markVaultCorrupt)
    }

    private func handleAuthFailure(errCode: String?, failCnt: Int, cdRem: Int, triesLeft: Int, forceNat: Bool) {
        if errCode == "cancelled" {
            return
        }
        if errCode == "non_ascii_password" {
            triggerErrorShake("密码含非 ASCII 字符，请用全键盘")
            scheduleDelayedPasswordSwitch(delayMs: 450)
            return
        }
        if errCode == "system_password_changed" {
            escalateForceNative("请用系统密码登录", markVaultCorrupt: false)
            return
        }
        if errCode == "vault_corrupt" || errCode == "daemon_unreachable" {
            escalateForceNative("已切换至系统密码", markVaultCorrupt: true)
            return
        }
        if errCode == "helper_unrecognised" {
            escalateForceNative("请用系统密码登录", markVaultCorrupt: false)
            return
        }
        if errCode == "lock_host_inactive" {
            triggerErrorShake("请重试")
            return
        }
        if forceNat {
            escalateForceNative("错误过多，已切系统密码", markVaultCorrupt: false)
            return
        }
        if cdRem > 0 {
            armCooldown(cdRem)
            triggerErrorShake("请 \(cdRem) 秒后重试")
            return
        }
        if triesLeft > 0 {
            triggerErrorShake("密码错误，剩 \(triesLeft) 次")
        } else {
            triggerErrorShake("验证失败，请重试")
        }
    }

    private func switchMode(_ next: OPDLockUnlockMode) {
        enteredPin = ""
        bannerMessage = ""
        if next == .password {
            verifyGeneration &+= 1
            isVerifying = false
            delayedPasswordSwitchTask?.cancel()
            delayedPasswordSwitchTask = nil
            onSwitchToPassword()
            return
        }
        mode = next
    }

    // MARK: Body

    var body: some View {
        Group {
            if unlockedPulse {
                unlockingCard
            } else {
                switch mode {
                case .pin:
                    pinContent
                case .pattern:
                    patternContent
                case .password:
                    pinContent
                }
            }
        }
        .modifier(OPDLockShakeEffect(animatableData: shakeTrigger))
        .animation(shakeTrigger > 0 ? .linear(duration: 0.38) : .default, value: shakeTrigger)
        .onAppear {
            isCurrentlyPresented = isPresented
        }
        .onDisappear {
            isCurrentlyPresented = false
            cancelPendingTransientTasks()
        }
        .onChange(of: isPresented) { _, shown in
            isCurrentlyPresented = shown
            if !shown {
                cancelPendingTransientTasks()
            } else if let deadline = cooldownDeadline,
                      OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(
                          deadline: deadline,
                          now: opdLockMonotonicNow()
                      ) <= 0 {
                cooldownSec = 0
                cooldownDeadline = nil
                if bannerMessage.contains("秒后重试") {
                    bannerMessage = ""
                }
            }
        }
        .onChange(of: statusSyncKey) { _, _ in
            forceNative = initialForceNative
            let hasPending = (delayedPasswordSwitchTask != nil)
            let rem = OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(
                deadline: cooldownDeadline,
                now: opdLockMonotonicNow()
            )
            if rem <= 0 {
                cooldownSec = 0
                cooldownDeadline = nil
            }
            var st = OPDLockUnlockEntryState(enteredPin: enteredPin, bannerMessage: bannerMessage)
            st.reconcileForStatusSync(
                forceNative: initialForceNative,
                hasActiveCooldown: rem > 0,
                hasPendingDelayedSwitch: hasPending,
                failCount: lockoutFailCount,
                triesUntilNextLock: lockoutTriesUntilNextLock
            )
            bannerMessage = st.bannerMessage
            let reconciled = OPDLockUnlockPanelStatePolicy.resolvedDisplayMode(
                current: mode,
                pinEnabled: pinEnabled,
                patternEnabled: patternEnabled,
                defaultMode: defaultMode,
                forceNative: initialForceNative,
                hasPendingDelayedSwitch: hasPending
            )
            mode = reconciled
            if OPDLockUnlockPanelStatePolicy.shouldAutoSwitchOnStatusChange(
                reconciled: reconciled,
                isPresented: isPresented,
                hasPendingDelayedSwitch: hasPending
            ) {
                onSwitchToPassword()
            }
        }
        .onChange(of: resetToken) { _, _ in
            resetEntry()
        }
        .onChange(of: lockoutGeneration) { _, _ in
            noteLockoutState(
                failCount: lockoutFailCount,
                cooldownRemaining: lockoutCooldownRemaining,
                deadline: lockoutDeadline,
                triesUntilNextLock: lockoutTriesUntilNextLock
            )
        }
        // Sleep-aware monotonic on-demand cooldown loop: ZERO background wakeups
        // when cooldownDeadline == nil (idle or hidden), immune to NTP clock steps.
        .task(id: cooldownDeadline) {
            guard let deadline = cooldownDeadline else { return }
            while !Task.isCancelled {
                let rem = OPDLockUnlockPanelStatePolicy.cooldownRemainingSeconds(
                    deadline: deadline,
                    now: opdLockMonotonicNow()
                )
                cooldownSec = rem
                if rem <= 0 {
                    cooldownDeadline = nil
                    if bannerMessage.contains("秒后重试") {
                        bannerMessage = ""
                    }
                    break
                }
                bannerMessage = "请 \(rem) 秒后重试"
                try? await Task.sleep(for: .milliseconds(500))
            }
        }
    }

    @ViewBuilder
    private var unlockingCard: some View {
        let bubbleShape = OPDLockPopoverBubbleShape(cornerRadius: 26, arrowWidth: 36, arrowHeight: OPDLockPinPadView.popoverArrowHeight)
        let inner = VStack(spacing: 12) {
            Image(systemName: "lock.open.fill")
                .font(.system(size: 32, weight: .semibold))
                .foregroundStyle(.white)
            Text("正在解锁…")
                .font(.system(size: 14, weight: .medium, design: .rounded))
                .foregroundStyle(.white.opacity(0.9))
        }
        .padding(.bottom, OPDLockPinPadView.popoverArrowHeight)
        .frame(maxWidth: .infinity, maxHeight: .infinity)

        if embeddedInMorphShell {
            inner
        } else {
            GlassEffectContainer(spacing: 8) {
                inner
                    .glassEffect(.clear.tint(Color.black.opacity(0.28)), in: bubbleShape)
                    .overlay(bubbleShape.stroke(Color.white.opacity(0.28), lineWidth: 0.9))
            }
            .padding(OPDLockPinPadView.glassOuterMargin)
            .environment(\.colorScheme, .dark)
        }
    }

    // MARK: PIN mode

    @ViewBuilder
    private var pinContent: some View {
        OPDLockPinPadView(
            pinLength: autoSubmitLength ?? max(4, enteredPin.count),
            filledCount: enteredPin.count,
            isVerifying: isVerifying,
            bannerMessage: bannerMessage,
            isCooldown: cooldownSec > 0,
            embeddedInMorphShell: embeddedInMorphShell,
            fixedCardSize: fixedCardSize,
            contentRevealed: contentRevealed,
            reduceMotion: reduceMotion,
            onDigit: { handleDigit($0) },
            onDelete: { handleDelete() },
            onSwitchToPassword: { switchMode(.password) },
            onSwitchToPattern: (patternEnabled && !forceNative) ? { switchMode(.pattern) } : nil,
            onDismiss: onDismiss
        )
    }

    // MARK: Pattern mode

    @ViewBuilder
    private func patternInterior(innerW: CGFloat, innerH: CGFloat) -> some View {
        let arrowH = OPDLockPinPadView.popoverArrowHeight
        let bodyH = max(180, innerH - arrowH)
        let gridSz = min(innerW - 36, bodyH - 96, 220.0)
        VStack(spacing: 10) {
            HStack(spacing: 6) {
                if pinEnabled && !forceNative {
                    Button { switchMode(.pin) } label: {
                        Image(systemName: "circle.grid.3x3.fill")
                            .font(.system(size: 11.5, weight: .semibold))
                            .foregroundStyle(.white.opacity(0.84))
                            .frame(width: 24, height: 24)
                            .background(Circle().fill(Color.white.opacity(0.14)))
                            .overlay(Circle().strokeBorder(Color.white.opacity(0.24), lineWidth: 0.7))
                    }
                    .buttonStyle(.plain)
                    .focusEffectDisabled()
                } else {
                    Color.clear.frame(width: 24, height: 24)
                }

                Spacer(minLength: 4)
                Text(!bannerMessage.isEmpty ? bannerMessage : (hidePattern ? "绘制手势（隐私）" : "绘制手势"))
                    .font(.system(size: 12, weight: .medium, design: .rounded))
                    .foregroundStyle(.white.opacity(0.9))
                    .lineLimit(1)
                Spacer(minLength: 4)

                Button(action: onDismiss) {
                    Image(systemName: "xmark")
                        .font(.system(size: 10.5, weight: .bold))
                        .foregroundStyle(.white.opacity(0.84))
                        .frame(width: 24, height: 24)
                        .background(Circle().fill(Color.white.opacity(0.14)))
                        .overlay(Circle().strokeBorder(Color.white.opacity(0.24), lineWidth: 0.7))
                }
                .buttonStyle(.plain)
                .focusEffectDisabled()
            }

            if gridSz > 110 {
                OPDPatternGridView(
                    gridSize: gridSz,
                    hideTrail: hidePattern,
                    isDisabled: entryLocked,
                    isError: isErrorState
                ) { nodes in
                    submitPattern(nodes)
                }
            }

            Button { switchMode(.password) } label: {
                HStack(spacing: 5) {
                    Image(systemName: "keyboard")
                        .font(.system(size: 12, weight: .semibold))
                    Text("使用系统密码")
                        .font(.system(size: 12, weight: .medium, design: .rounded))
                }
                .foregroundStyle(.white.opacity(0.92))
                .padding(.horizontal, 12)
                .padding(.vertical, 5)
                .background(Capsule().fill(Color.white.opacity(0.16)))
                .overlay(Capsule().strokeBorder(Color.white.opacity(0.26), lineWidth: 0.75))
            }
            .buttonStyle(.plain)
            .focusEffectDisabled()
        }
        .padding(.horizontal, 16)
        .padding(.top, 14)
        .padding(.bottom, 20 + arrowH)
        .frame(width: innerW, height: innerH, alignment: .top)
    }

    @ViewBuilder
    private var patternContent: some View {
        if embeddedInMorphShell, let fixed = fixedCardSize {
            patternInterior(innerW: fixed.width, innerH: fixed.height)
        } else {
            let arrowH = OPDLockPinPadView.popoverArrowHeight
            let outerMargin: CGFloat = embeddedInMorphShell ? 0 : OPDLockPinPadView.glassOuterMargin
            let bubbleShape = OPDLockPopoverBubbleShape(cornerRadius: 26, arrowWidth: 36, arrowHeight: arrowH)
            GeometryReader { geo in
                let innerW = max(180, geo.size.width - outerMargin * 2)
                let innerH = max(200, geo.size.height - outerMargin * 2)
                let interior = patternInterior(innerW: innerW, innerH: innerH)

                if embeddedInMorphShell {
                    interior
                        .frame(width: geo.size.width, height: geo.size.height, alignment: .center)
                } else {
                    GlassEffectContainer(spacing: 8) {
                        interior
                            .glassEffect(.clear.tint(Color.black.opacity(0.28)), in: bubbleShape)
                            .overlay(bubbleShape.stroke(Color.white.opacity(0.28), lineWidth: 0.9))
                    }
                    .padding(outerMargin)
                    .frame(width: geo.size.width, height: geo.size.height, alignment: .center)
                    .environment(\.colorScheme, .dark)
                }
            }
        }
    }
}

// MARK: - Unified Liquid Glass Morph Stage (120 Hz pre-warmed PIN ↔ QWERTY morph)

@MainActor
final class OPDLockPopoverStageModel: ObservableObject {
    @Published var activeSurface: OPDLockUnlockSurfaceState = .pin
    @Published var isPresented: Bool = false
    @Published var contentRevealed: Bool = false
    @Published var unlockStatus: OPDLockUnlockStatus? = nil
    @Published var fallbackPinLength: Int = 6
    @Published var fallbackFilledCount: Int = 0
    @Published var resetToken: Int = 0
    @Published var lockoutGeneration: Int = 0
    @Published var lockoutFailCount: Int = 0
    @Published var lockoutCooldownRemaining: Int = 0
    @Published var lockoutDeadline: TimeInterval? = nil
    @Published var lockoutTriesUntilNextLock: Int = 0
    @Published var reduceMotion: Bool = false
    /// Prevents syncLockStageModel() from re-importing an already-expired initial
    /// cooldown from the immutable status snapshot on subsequent appearance syncs.
    var hasAppliedInitialLockout: Bool = false

    let pinCardSize: CGSize
    let qwertyCardSize: CGSize
    /// False in cold-boot root LoginWindow sessions: PIN/pattern UI is disabled
    /// and only the full QWERTY popover is mounted.
    let pinAllowed: Bool

    init(pinCardSize: CGSize, qwertyCardSize: CGSize, pinAllowed: Bool = true) {
        self.pinCardSize = pinCardSize
        self.qwertyCardSize = qwertyCardSize
        self.pinAllowed = pinAllowed
        self.activeSurface = pinAllowed ? .pin : .qwerty
    }

    var activeCardSize: CGSize {
        (!pinAllowed || activeSurface == .qwerty) ? qwertyCardSize : pinCardSize
    }

    var canSwitchToPin: Bool {
        guard pinAllowed else { return false }
        guard let status = unlockStatus else { return true }
        return !status.forceNativePassword && (status.pinEnabled || status.patternEnabled)
    }
}

struct OPDLockPopoverStageView: View {
    @ObservedObject var model: OPDLockPopoverStageModel
    let bottomBleed: CGFloat
    let onFallbackDigit: (String) -> Void
    let onFallbackDelete: () -> Void
    let onVerifyPin: (String, @escaping OPDLockVerifyDone) -> Void
    let onVerifyPattern: (String, @escaping OPDLockVerifyDone) -> Void
    let onHidKey: (_ mods: UInt8, _ usage: UInt8) -> Void
    let isHardwareCapsLockOn: () -> Bool
    let onSwitchSurface: (OPDLockUnlockSurfaceState) -> Void
    let onForceNativePassword: (_ markVaultCorrupt: Bool) -> Void
    let onDismiss: () -> Void

    var body: some View {
        let cardSize = model.activeCardSize
        let isQwerty = (!model.pinAllowed || model.activeSurface == .qwerty)
        let arrowH = OPDLockPinPadView.popoverArrowHeight
        let bubbleShape = OPDLockPopoverBubbleShape(cornerRadius: 26, arrowWidth: 36, arrowHeight: arrowH)
        let revealed = model.contentRevealed
        let reduce = model.reduceMotion

        // Single-pass Liquid Glass morph shell:
        // - Exactly ONE outer .glassEffect backdrop sampler on the popover bubble
        //   (zero nested keycap .glassEffect passes on PIN/QWERTY cards -> ~33×
        //   less compositor work; the pattern grid keeps its shared node view).
        // - Both PIN and QWERTY interiors stay pre-mounted at their fixed card
        //   sizes (zero GeometryReader, zero view teardown/rebuild on switch);
        //   in cold-boot root LoginWindow sessions (`pinAllowed == false`), only
        //   the compact full QWERTY popover is mounted.
        // - Hardware scissor .clipped() avoids per-frame custom path masks, and
        //   open/close droplet bloom runs on WindowServer's 120 Hz CA render server.
        GlassEffectContainer(spacing: 8) {
            ZStack(alignment: .bottom) {
                // Pre-mounted PIN / Pattern surface (omitted in root LoginWindow)
                if model.pinAllowed {
                    Group {
                        if let status = model.unlockStatus {
                            OPDLockUnlockPanel(
                                pinEnabled: status.pinEnabled,
                                patternEnabled: status.patternEnabled,
                                initialMode: OPDLockUnlockMode.initial(
                                    defaultMode: status.defaultMode,
                                    pinEnabled: status.pinEnabled,
                                    patternEnabled: status.patternEnabled,
                                    forceNative: status.forceNativePassword),
                                defaultMode: status.defaultMode,
                                initialForceNative: status.forceNativePassword,
                                hidePattern: status.hidePattern,
                                autoSubmitLength: status.pinEnabled ? status.pinLength : nil,
                                initialFailCount: max(status.failCount, model.lockoutFailCount),
                                initialCooldownRemaining: max(status.cooldownRemaining, model.lockoutCooldownRemaining),
                                initialTriesUntilNextLock: model.lockoutTriesUntilNextLock > 0 ? model.lockoutTriesUntilNextLock : status.triesUntilNextLock,
                                resetToken: model.resetToken,
                                lockoutGeneration: model.lockoutGeneration,
                                lockoutFailCount: model.lockoutFailCount,
                                lockoutCooldownRemaining: model.lockoutCooldownRemaining,
                                lockoutDeadline: model.lockoutDeadline,
                                lockoutTriesUntilNextLock: model.lockoutTriesUntilNextLock,
                                embeddedInMorphShell: true,
                                fixedCardSize: model.pinCardSize,
                                isPresented: model.isPresented,
                                contentRevealed: revealed,
                                reduceMotion: reduce,
                                onForceNativePassword: onForceNativePassword,
                                onVerifyPin: onVerifyPin,
                                onVerifyPattern: onVerifyPattern,
                                onSwitchToPassword: { onSwitchSurface(.qwerty) },
                                onDismiss: onDismiss
                            )
                        } else {
                            // Daemon status query is still in flight: keep digit keys
                            // disabled so raw PIN digits never inject into the native
                            // macOS password field before vault config lands.
                            OPDLockPinPadView(
                                pinLength: model.fallbackPinLength,
                                filledCount: 0,
                                isVerifying: !OPDLockStatusLoadingPolicy.isPinPadInteractive(hasUnlockStatus: false),
                                bannerMessage: "准备中…",
                                embeddedInMorphShell: true,
                                fixedCardSize: model.pinCardSize,
                                contentRevealed: revealed,
                                reduceMotion: reduce,
                                onDigit: onFallbackDigit,
                                onDelete: onFallbackDelete,
                                onSwitchToPassword: { onSwitchSurface(.qwerty) },
                                onDismiss: onDismiss
                            )
                        }
                    }
                    .frame(width: model.pinCardSize.width, height: model.pinCardSize.height, alignment: .bottom)
                    .scaleEffect(isQwerty ? 0.94 : 1.0, anchor: .bottom)
                    .opacity(isQwerty ? 0.0 : 1.0)
                    .allowsHitTesting(!isQwerty)
                    .accessibilityHidden(isQwerty)
                }

                // Pre-mounted compact 4-row QWERTY surface
                OPDLockQwertyPopoverView(
                    canSwitchToPin: model.canSwitchToPin,
                    embeddedInMorphShell: true,
                    fixedCardSize: model.qwertyCardSize,
                    isActive: isQwerty && model.isPresented,
                    contentRevealed: revealed,
                    reduceMotion: reduce,
                    isHardwareCapsLockOn: isHardwareCapsLockOn,
                    onHidKey: onHidKey,
                    onSwitchToPin: { onSwitchSurface(.pin) },
                    onDismiss: onDismiss
                )
                .frame(width: model.qwertyCardSize.width, height: model.qwertyCardSize.height, alignment: .bottom)
                .scaleEffect(isQwerty ? 1.0 : 0.94, anchor: .bottom)
                .opacity(isQwerty ? 1.0 : 0.0)
                .allowsHitTesting(isQwerty)
                .accessibilityHidden(!isQwerty)
            }
            .frame(width: cardSize.width, height: cardSize.height, alignment: .bottom)
            .clipped()
            .glassEffect(.clear.tint(Color.black.opacity(0.28)), in: bubbleShape)
            .overlay(
                bubbleShape
                    .stroke(Color.white.opacity(0.28), lineWidth: 0.9)
            )
            .animation(
                reduce ? .none : .spring(response: 0.34, dampingFraction: 0.78, blendDuration: 0.06),
                value: model.activeSurface
            )
        }
        .padding(.bottom, bottomBleed)
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .bottom)
        .environment(\.colorScheme, .dark)
    }
}

// MARK: - Top-Center Dynamic Face Unlock Micro-Badge (120Hz Living Face ID Droplet)

@MainActor
final class OPDLockFacePillModel: ObservableObject {
    @Published var state: OPDNativeLockFaceVisualState = .hidden
    @Published var reduceMotion: Bool = false
}

/// Self-drawing Apple-style checkmark stroke for the Face ID unlock bloom.
private struct OPDLockFaceCheckmarkShape: Shape {
    func path(in rect: CGRect) -> Path {
        var p = Path()
        p.move(to: CGPoint(x: rect.minX + rect.width * 0.24, y: rect.minY + rect.height * 0.52))
        p.addLine(to: CGPoint(x: rect.minX + rect.width * 0.43, y: rect.minY + rect.height * 0.71))
        p.addLine(to: CGPoint(x: rect.minX + rect.width * 0.78, y: rect.minY + rect.height * 0.31))
        return p
    }
}

/// Custom 120Hz vector Face ID glyph drawn in a single GPU-backed `Canvas`:
/// - Idle: serene Apple-style corner brackets + eyes + nose + smile.
/// - Scanning: brackets gently breathe while the inner face performs a smooth
///   orbital glance + occasional natural eye blink (0% CPU when paused).
/// - Failed: gentle empathetic frown paired with the pill's horizontal shake.
private struct OPDLockLivingFaceGlyph: View {
    enum Expression {
        case calm
        case scanning
        case frown
    }

    let expression: Expression
    let size: CGFloat
    let tint: Color
    let reduceMotion: Bool

    var body: some View {
        let shouldTick = (expression == .scanning && !reduceMotion)
        TimelineView(.animation(paused: !shouldTick)) { context in
            let t = shouldTick ? context.date.timeIntervalSinceReferenceDate : 0.0
            Canvas { ctx, canvasSize in
                let s = min(canvasSize.width, canvasSize.height)
                let cx = canvasSize.width * 0.5
                let cy = canvasSize.height * 0.5
                let strokeW = max(1.35, s * 0.095)

                // Breathing bracket expansion & subtle organic tilt during scan
                let breathe: CGFloat = shouldTick ? (1.0 + 0.05 * CGFloat(sin(t * 3.1))) : 1.0
                let half = (s * 0.42) * breathe
                let cornerR = half * 0.34
                let leg = half * 0.44

                // Draw 4 rounded Face ID corner brackets
                var brackets = Path()
                // Top-left
                brackets.move(to: CGPoint(x: cx - half, y: cy - half + leg))
                brackets.addLine(to: CGPoint(x: cx - half, y: cy - half + cornerR))
                brackets.addQuadCurve(
                    to: CGPoint(x: cx - half + cornerR, y: cy - half),
                    control: CGPoint(x: cx - half, y: cy - half)
                )
                brackets.addLine(to: CGPoint(x: cx - half + leg, y: cy - half))

                // Top-right
                brackets.move(to: CGPoint(x: cx + half - leg, y: cy - half))
                brackets.addLine(to: CGPoint(x: cx + half - cornerR, y: cy - half))
                brackets.addQuadCurve(
                    to: CGPoint(x: cx + half, y: cy - half + cornerR),
                    control: CGPoint(x: cx + half, y: cy - half)
                )
                brackets.addLine(to: CGPoint(x: cx + half, y: cy - half + leg))

                // Bottom-right
                brackets.move(to: CGPoint(x: cx + half, y: cy + half - leg))
                brackets.addLine(to: CGPoint(x: cx + half, y: cy + half - cornerR))
                brackets.addQuadCurve(
                    to: CGPoint(x: cx + half - cornerR, y: cy + half),
                    control: CGPoint(x: cx + half, y: cy + half)
                )
                brackets.addLine(to: CGPoint(x: cx + half - leg, y: cy + half))

                // Bottom-left
                brackets.move(to: CGPoint(x: cx - half + leg, y: cy + half))
                brackets.addLine(to: CGPoint(x: cx - half + cornerR, y: cy + half))
                brackets.addQuadCurve(
                    to: CGPoint(x: cx - half, y: cy + half - cornerR),
                    control: CGPoint(x: cx - half, y: cy + half)
                )
                brackets.addLine(to: CGPoint(x: cx - half, y: cy + half - leg))

                let style = StrokeStyle(lineWidth: strokeW, lineCap: .round, lineJoin: .round)
                ctx.stroke(brackets, with: .color(tint), style: style)

                // Inner facial features with smooth figure-8 orbital glance + rare blink
                let gazeX: CGFloat = shouldTick ? CGFloat(sin(t * 2.35)) * (s * 0.085) : 0
                let gazeY: CGFloat = shouldTick ? CGFloat(sin(t * 4.70 - 0.55)) * (s * 0.045) : 0

                let blinkCycle = t.truncatingRemainder(dividingBy: 2.7)
                let blinkScale: CGFloat = (shouldTick && blinkCycle > 2.48 && blinkCycle < 2.60) ? 0.25 : 1.0

                let eyeOffsetX = s * 0.145
                let eyeY = cy - s * 0.085 + gazeY
                let eyeHalfH = max(0.7, (s * 0.055) * blinkScale)

                var features = Path()
                // Left & right eyes
                features.move(to: CGPoint(x: cx - eyeOffsetX + gazeX, y: eyeY - eyeHalfH))
                features.addLine(to: CGPoint(x: cx - eyeOffsetX + gazeX, y: eyeY + eyeHalfH))
                features.move(to: CGPoint(x: cx + eyeOffsetX + gazeX, y: eyeY - eyeHalfH))
                features.addLine(to: CGPoint(x: cx + eyeOffsetX + gazeX, y: eyeY + eyeHalfH))

                // Subtle nose stroke
                let noseX = cx + gazeX * 1.15
                features.move(to: CGPoint(x: noseX, y: cy - s * 0.05 + gazeY))
                features.addLine(to: CGPoint(x: noseX, y: cy + s * 0.065 + gazeY))
                features.addLine(to: CGPoint(x: noseX - s * 0.032, y: cy + s * 0.065 + gazeY))

                // Smile (or gentle frown on recognition failure)
                let mouthW = s * 0.135
                let mouthY = cy + s * 0.165 + gazeY
                let curveDelta: CGFloat = (expression == .frown) ? -(s * 0.065) : (s * 0.075)
                let mouthEndY: CGFloat = (expression == .frown) ? (mouthY + s * 0.02) : mouthY
                features.move(to: CGPoint(x: cx - mouthW + gazeX, y: mouthEndY))
                features.addQuadCurve(
                    to: CGPoint(x: cx + mouthW + gazeX, y: mouthEndY),
                    control: CGPoint(x: cx + gazeX, y: mouthEndY + curveDelta)
                )

                ctx.stroke(features, with: .color(tint), style: style)
            }
        }
        .frame(width: size, height: size)
    }
}

/// Delicate liquid-light orbital shimmer gliding along the scanning droplet rim.
private struct OPDLockLiquidRimSheen: View {
    let diameter: CGFloat
    let active: Bool
    let reduceMotion: Bool

    var body: some View {
        let tick = active && !reduceMotion
        TimelineView(.animation(paused: !tick)) { context in
            let t = tick ? context.date.timeIntervalSinceReferenceDate : 0.0
            let angle = Angle(radians: t * 2.9)
            Circle()
                .strokeBorder(
                    AngularGradient(
                        gradient: Gradient(stops: [
                            .init(color: .white.opacity(0.0), location: 0.0),
                            .init(color: .white.opacity(0.08), location: 0.52),
                            .init(color: .white.opacity(0.55), location: 0.78),
                            .init(color: .white.opacity(0.12), location: 0.94),
                            .init(color: .white.opacity(0.0), location: 1.0),
                        ]),
                        center: .center,
                        angle: angle
                    ),
                    lineWidth: 1.35
                )
                .frame(width: diameter, height: diameter)
        }
    }
}

struct OPDLockFacePillView: View {
    static let glassOuterMargin: CGFloat = 8
    private static let idleDiameter: CGFloat = 30
    private static let activeDiameter: CGFloat = 40
    private static let expandedHeight: CGFloat = 34
    private static let autoCollapseSeconds: Double = 3.5

    @ObservedObject var model: OPDLockFacePillModel
    @State private var expandedForMessage: Bool
    @State private var shakeTrigger: CGFloat = 0
    @State private var checkProgress: CGFloat = 0
    @State private var unlockPopScale: CGFloat = 1.0
    @State private var collapseTask: Task<Void, Never>?
    @State private var unlockPopTask: Task<Void, Never>?

    init(model: OPDLockFacePillModel) {
        self.model = model
        switch model.state {
        case .failed(let message, _), .needPin(let message):
            _expandedForMessage = State(initialValue: !message.isEmpty)
        case .hidden, .idle, .scanning, .unlocking:
            _expandedForMessage = State(initialValue: false)
        }
    }

    private func isLivenessMessage(_ msg: String) -> Bool {
        msg.contains("活体") || msg.localizedCaseInsensitiveContains("liveness")
    }

    private var messageText: String? {
        switch model.state {
        case .failed(let message, _), .needPin(let message):
            return message.isEmpty ? nil : message
        case .hidden, .idle, .scanning, .unlocking:
            return nil
        }
    }

    private var showsExpandedPill: Bool {
        expandedForMessage && messageText != nil
    }

    private var dropletDiameter: CGFloat {
        switch model.state {
        case .scanning, .unlocking:
            return Self.activeDiameter
        case .idle, .failed, .needPin, .hidden:
            return Self.idleDiameter
        }
    }

    private func syncAnimations(for next: OPDNativeLockFaceVisualState, animated: Bool) {
        collapseTask?.cancel()
        collapseTask = nil
        unlockPopTask?.cancel()
        unlockPopTask = nil

        let shouldExpand: Bool
        let autoCollapse: Bool
        let shouldShake: Bool
        switch next {
        case .failed(_, let canRetry):
            shouldExpand = true
            autoCollapse = canRetry
            shouldShake = true
        case .needPin:
            shouldExpand = true
            autoCollapse = false
            shouldShake = false
        case .idle, .scanning, .unlocking, .hidden:
            shouldExpand = false
            autoCollapse = false
            shouldShake = false
        }

        let elastic: Animation? = (animated && !model.reduceMotion)
            ? .spring(response: 0.36, dampingFraction: 0.66)
            : nil
        withAnimation(elastic) {
            expandedForMessage = shouldExpand
        }

        if next == .unlocking {
            checkProgress = model.reduceMotion ? 1.0 : 0.0
            unlockPopScale = model.reduceMotion ? 1.0 : 0.88
            if !model.reduceMotion {
                withAnimation(.spring(response: 0.28, dampingFraction: 0.56)) {
                    unlockPopScale = 1.10
                }
                withAnimation(.easeOut(duration: 0.28).delay(0.06)) {
                    checkProgress = 1.0
                }
                unlockPopTask = Task { @MainActor in
                    try? await Task.sleep(for: .milliseconds(160))
                    guard !Task.isCancelled else { return }
                    withAnimation(.spring(response: 0.32, dampingFraction: 0.72)) {
                        unlockPopScale = 1.0
                    }
                }
            }
        } else {
            checkProgress = 0
            unlockPopScale = 1.0
        }

        if shouldShake && animated && !model.reduceMotion {
            withAnimation(.easeOut(duration: 0.38)) {
                shakeTrigger += 1
            }
        }

        if autoCollapse {
            collapseTask = Task { @MainActor in
                try? await Task.sleep(for: .seconds(Self.autoCollapseSeconds))
                guard !Task.isCancelled else { return }
                let melt: Animation? = model.reduceMotion
                    ? nil
                    : .spring(response: 0.42, dampingFraction: 0.78)
                withAnimation(melt) {
                    expandedForMessage = false
                }
            }
        }
    }

    @ViewBuilder
    private var glyphView: some View {
        let expanded = showsExpandedPill
        switch model.state {
        case .unlocking:
            let mint = Color(red: 0.34, green: 0.92, blue: 0.56)
            ZStack {
                Circle()
                    .strokeBorder(mint.opacity(0.85), lineWidth: 1.7)
                    .frame(width: 22, height: 22)
                OPDLockFaceCheckmarkShape()
                    .trim(from: 0, to: checkProgress)
                    .stroke(mint, style: StrokeStyle(lineWidth: 2.1, lineCap: .round, lineJoin: .round))
                    .frame(width: 18, height: 18)
            }
            .shadow(color: mint.opacity(0.35), radius: 4, x: 0, y: 0)
        case .scanning:
            OPDLockLivingFaceGlyph(
                expression: .scanning,
                size: 20,
                tint: .white,
                reduceMotion: model.reduceMotion
            )
            .shadow(color: .black.opacity(0.28), radius: 2, x: 0, y: 0.5)
        case .failed(let msg, _):
            if isLivenessMessage(msg) {
                Image(systemName: "exclamationmark.shield")
                    .font(.system(size: expanded ? 14 : 13.5, weight: .medium))
                    .foregroundStyle(Color(red: 1.0, green: 0.80, blue: 0.40))
                    .shadow(color: .black.opacity(0.26), radius: 2, x: 0, y: 0.5)
            } else {
                OPDLockLivingFaceGlyph(
                    expression: expanded ? .frown : .calm,
                    size: expanded ? 16.5 : 15.5,
                    tint: .white.opacity(0.90),
                    reduceMotion: model.reduceMotion
                )
                .shadow(color: .black.opacity(0.26), radius: 2, x: 0, y: 0.5)
            }
        case .needPin:
            Image(systemName: "lock.fill")
                .font(.system(size: expanded ? 12.5 : 13, weight: .semibold))
                .foregroundStyle(.white.opacity(0.88))
                .shadow(color: .black.opacity(0.26), radius: 2, x: 0, y: 0.5)
        case .idle, .hidden:
            OPDLockLivingFaceGlyph(
                expression: .calm,
                size: 15.5,
                tint: .white.opacity(0.86),
                reduceMotion: model.reduceMotion
            )
            .shadow(color: .black.opacity(0.26), radius: 2, x: 0, y: 0.5)
        }
    }

    @ViewBuilder
    private var badgeSurface: some View {
        let isScanning = (model.state == .scanning)
        let isUnlocking = (model.state == .unlocking)
        let expanded = showsExpandedPill
        let diameter = dropletDiameter

        HStack(spacing: expanded ? 7 : 0) {
            ZStack {
                glyphView
            }
            .frame(
                width: expanded ? 20 : diameter,
                height: expanded ? 20 : diameter
            )

            if expanded, let text = messageText {
                Text(text)
                    .font(.system(size: 12, weight: .medium, design: .rounded))
                    .foregroundStyle(.white.opacity(0.94))
                    .lineLimit(1)
                    .minimumScaleFactor(0.82)
                    .truncationMode(.tail)
                    .shadow(color: .black.opacity(0.22), radius: 1.5, x: 0, y: 0.5)
                    .transition(.opacity.combined(with: .scale(scale: 0.88, anchor: .leading)))
            }
        }
        .padding(.horizontal, expanded ? 13 : 0)
        .frame(
            minWidth: diameter,
            minHeight: expanded ? Self.expandedHeight : diameter,
            maxHeight: expanded ? Self.expandedHeight : diameter
        )
        .glassEffect(
            isUnlocking
                ? .clear.tint(Color(red: 0.25, green: 0.88, blue: 0.50).opacity(0.16))
                : (expanded ? .clear.tint(Color.black.opacity(0.22)) : .clear),
            in: Capsule()
        )
        .overlay {
            if isScanning && !expanded {
                OPDLockLiquidRimSheen(
                    diameter: diameter,
                    active: isScanning,
                    reduceMotion: model.reduceMotion
                )
                .allowsHitTesting(false)
                .transition(.opacity)
            }
        }
        .scaleEffect(unlockPopScale)
        .animation(
            model.reduceMotion ? nil : .spring(response: 0.36, dampingFraction: 0.66),
            value: model.state
        )
    }

    var body: some View {
        GlassEffectContainer(spacing: 4) {
            badgeSurface
                .modifier(OPDLockShakeEffect(animatableData: shakeTrigger))
        }
        .padding(Self.glassOuterMargin)
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .center)
        .environment(\.colorScheme, .dark)
        .onAppear {
            syncAnimations(for: model.state, animated: false)
        }
        .onChange(of: model.state) { _, next in
            syncAnimations(for: next, animated: true)
        }
        .onDisappear {
            collapseTask?.cancel()
            collapseTask = nil
            unlockPopTask?.cancel()
            unlockPopTask = nil
        }
    }
}
