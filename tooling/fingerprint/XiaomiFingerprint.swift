// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import CoreGraphics
import Darwin
import SwiftUI

struct Finger: Identifiable, Sendable {
    let id: UInt32
    let name: String
}

private func decoded<T>(_ field: T) -> String {
    withUnsafeBytes(of: field) { String(decoding: $0.prefix(while: { $0 != 0 }), as: UTF8.self) }
}

private struct SensorFrame: Sendable {
    let remaining: Int?
    let message: String
}

private struct ExchangeResult: Sendable {
    let code: FpCode
    let flags: UInt32
    let value: UInt32
    let name: String
    let message: String
    let fingers: [Finger]

    var error: String {
        switch code {
        case FP_INVALID: return "请检查指纹名称后重试。"
        case FP_DENIED: return "当前账户无法执行此指纹操作。"
        case FP_BUSY: return "指纹传感器正忙，请稍后重试。"
        case FP_TIMEOUT: return "等待指纹超时，请重试。"
        case FP_CANCELLED: return "指纹扫描已取消。"
        case FP_NO_MATCH: return "指纹未匹配"
        case FP_NOT_FOUND: return "找不到所选指纹。"
        case FP_FULL: return "指纹存储已满。"
        case FP_UNAVAILABLE where message.hasPrefix("Enroll a finger"):
            return "请先录入指纹并安装 sudo PAM 接入。"
        case FP_UNAVAILABLE where message.hasPrefix("Sensor error"):
            return "指纹传感器发生错误，可在硬件诊断中查看详情。"
        case FP_UNAVAILABLE: return "无法连接指纹服务，请刷新状态后重试。"
        default: return "无法完成指纹操作，请重试。"
        }
    }
}

private final class ResponseStream {
    var fingers: [Finger] = []
    let update: @MainActor @Sendable (SensorFrame) -> Void

    init(update: @escaping @MainActor @Sendable (SensorFrame) -> Void) {
        self.update = update
    }
}

private let observeFingerprintFrame: FpObserver = { event, context in
    guard let frame = event?.pointee, let context else { return }
    let stream = Unmanaged<ResponseStream>.fromOpaque(context).takeUnretainedValue()
    switch frame.frame {
    case FP_FINGER.rawValue:
        stream.fingers.append(Finger(id: frame.fid, name: decoded(frame.name)))
    case FP_PROGRESS.rawValue, FP_PROMPT.rawValue:
        let update = stream.update
        let updateFrame = SensorFrame(remaining: frame.frame == FP_PROGRESS.rawValue ? Int(frame.value) : nil,
                                      message: decoded(frame.message))
        DispatchQueue.main.async { update(updateFrame) }
    default: break
    }
}

private enum FingerprintIPC {
    private static let operations = DispatchQueue(label: "org.unixnu.piano-fingerprint.operations", qos: .userInitiated)
    private static let cancellation = DispatchQueue(label: "org.unixnu.piano-fingerprint.cancel", qos: .userInitiated)

    static func exchange(_ action: FpAction, id: UInt32 = 0, name: String = "", value: Bool = false,
                         update: @escaping @MainActor @Sendable (SensorFrame) -> Void = { _ in }) async -> ExchangeResult {
        await withCheckedContinuation { continuation in
            let queue = action == FP_CANCEL ? cancellation : operations
            queue.async {
                var request = FpRequest()
                request.version = UInt32(FP_VERSION)
                request.action = action.rawValue
                request.fid = id
                request.value = value ? 1 : 0
                withUnsafeMutableBytes(of: &request.name) { $0.copyBytes(from: name.utf8) }

                let stream = ResponseStream(update: update)
                var reply = FpReply()
                let code = withExtendedLifetime(stream) {
                    fp_exchange(&request, observeFingerprintFrame, Unmanaged.passUnretained(stream).toOpaque(), &reply)
                }
                let result = ExchangeResult(code: code, flags: reply.flags, value: reply.value,
                                            name: decoded(reply.name), message: decoded(reply.message), fingers: stream.fingers)
                DispatchQueue.main.async { continuation.resume(returning: result) }
            }
        }
    }

    static func validName(_ name: String) -> Bool {
        guard !name.isEmpty, name.utf8.count < Int(FP_NAME_BYTES), !name.utf8.contains(0) else { return false }
        var request = FpRequest()
        return withUnsafeMutableBytes(of: &request.name) { bytes in
            bytes.copyBytes(from: name.utf8)
            return fp_name_valid(bytes.bindMemory(to: CChar.self).baseAddress)
        }
    }
}

struct HardwareStatus {
    private let values: [String: String]

    init(_ message: String = "") {
        let tokens = message.split(whereSeparator: \.isWhitespace)
        let keys: Set<Substring> = ["ABI", "state", "generation", "controller", "chip", "edges", "SCM", "QTEE", "fs"]
        var values: [String: String] = [:]
        for (key, value) in zip(tokens, tokens.dropFirst()) where keys.contains(key) {
            values[String(key)] = String(value)
        }
        self.values = values
    }

    subscript(key: String) -> String { values[key] ?? "—" }

    var chip: String? {
        guard let chip = values["chip"], chip.hasPrefix("0x"),
              let number = UInt32(chip.dropFirst(2), radix: 16), number > 0 else { return nil }
        return chip
    }
}

enum FingerprintSheet: Identifiable {
    case enrollment, verification, rename(Finger)

    var id: String {
        switch self {
        case .enrollment: return "enrollment"
        case .verification: return "verification"
        case .rename(let finger): return "rename-\(finger.id)"
        }
    }
}

enum ScanPhase: Equatable {
    case idle, scanning, cancelling, success(String), failure(String)

    var running: Bool { self == .scanning || self == .cancelling }
    var succeeded: Bool {
        if case .success = self { return true }
        return false
    }
    var failed: Bool {
        if case .failure = self { return true }
        return false
    }
}

private enum SleepLock {
    static let domain = "com.apple.screensaver"

    static func read() -> Bool {
        let stored = UserDefaults.standard.persistentDomain(forName: domain)?["askForPassword"] as? NSNumber
        return stored?.intValue != 0
    }

    static func write(_ enabled: Bool) {
        let defaults = UserDefaults.standard
        var settings = defaults.persistentDomain(forName: domain) ?? [:]
        settings["askForPassword"] = enabled ? 1 : 0
        settings["askForPasswordDelay"] = 0
        defaults.setPersistentDomain(settings, forName: domain)
    }
}

@MainActor
final class FingerprintModel: ObservableObject {
    static let capacity = 5
    @Published private(set) var fingers: [Finger] = []
    @Published private(set) var flags: UInt32 = 0
    @Published private(set) var busy = false
    @Published private(set) var hardware = HardwareStatus()
    @Published private(set) var statusError: String?
    @Published private(set) var diagnostic: String?
    @Published private(set) var notice: String?
    @Published private(set) var outsideAccount = 0
    @Published private(set) var autoLock = SleepLock.read()
    @Published private(set) var phase: ScanPhase = .idle
    @Published private(set) var remaining: Int?
    @Published private(set) var progress = 0.0
    @Published private(set) var sample = 0
    @Published private(set) var guidance = ""
    @Published private(set) var verified = false
    @Published var sheet: FingerprintSheet?

    private var listLoaded = false
    private var initialRemaining: Int?
    private var receivedSensorFrame = false
    private var captureFinished = false
    private var cancellation: Task<ExchangeResult, Never>?
    private var verificationGlow: Task<Void, Never>?

    var sudoEnabled: Bool { flags & UInt32(FP_SUDO_ENABLED) != 0 }
    var lockRequested: Bool { flags & UInt32(FP_LOCK_REQUESTED) != 0 }
    var lockReady: Bool { flags & UInt32(FP_LOCK_READY) != 0 }
    var pamInstalled: Bool { flags & UInt32(FP_PAM_INSTALLED) != 0 }
    var atCapacity: Bool { fingers.count + outsideAccount >= Self.capacity }
    var canEdit: Bool { listLoaded && !busy && sheet == nil }
    var canVerify: Bool { canEdit && !fingers.isEmpty }
    var canEnableSudo: Bool { sudoEnabled || (pamInstalled && !fingers.isEmpty) }
    var lockStatus: String { lockReady ? "已就绪" : "需安装锁屏 PAM" }
    var sudoStatus: String {
        if !pamInstalled { return "需安装 sudo PAM" }
        if sudoEnabled { return "已启用" }
        return fingers.isEmpty ? "需录入指纹" : "已就绪"
    }

    var suggestedName: String {
        let names = Set(fingers.map(\.name))
        let index = (1...Self.capacity).first { !names.contains("指纹 \($0)") } ?? (fingers.count + 1)
        return "指纹 \(index)"
    }

    func refresh() {
        guard !busy, sheet == nil else { return }
        busy = true
        notice = nil
        Task {
            await reload()
            busy = false
        }
    }

    private func reload() async {
        // Listing initializes the sensor and returns account flags. Status then reports the initialized chip.
        let list = await FingerprintIPC.exchange(FP_LIST)
        let status = await FingerprintIPC.exchange(FP_STATUS)
        if list.code == FP_SUCCESS {
            fingers = list.fingers
            flags = list.flags
            outsideAccount = Int(list.value)
        }
        listLoaded = list.code == FP_SUCCESS
        hardware = HardwareStatus(status.code == FP_SUCCESS ? status.message : "")
        statusError = status.code != FP_SUCCESS ? status.error
            : list.code != FP_SUCCESS ? list.error
            : hardware.chip == nil ? "尚未识别到指纹芯片。" : nil
        let details = status.code != FP_SUCCESS ? status.message : list.code != FP_SUCCESS ? list.message : ""
        diagnostic = details.isEmpty ? nil : details
    }

    func openEnrollment() {
        guard canEdit, !atCapacity else { return }
        resetScan()
        sheet = .enrollment
    }

    func retryEnrollment() {
        guard !busy, case .enrollment = sheet else { return }
        resetScan()
    }

    func openVerification() {
        guard canVerify else { return }
        resetScan()
        sheet = .verification
        scan(enroll: false)
    }

    private func resetScan() {
        phase = .idle
        notice = nil
        remaining = nil
        initialRemaining = nil
        progress = 0
        sample = 0
        guidance = ""
        receivedSensorFrame = false
        captureFinished = false
        cancellation = nil
    }

    func scan(enroll: Bool, name: String = "") {
        guard !busy, phase == .idle, !enroll || FingerprintIPC.validName(name) else { return }
        busy = true
        phase = .scanning
        Task { [self] in
            let result = await FingerprintIPC.exchange(enroll ? FP_ENROLL : FP_VERIFY, name: name) { frame in
                self.receive(frame, enroll: enroll)
            }
            captureFinished = true
            let cancelResult = await cancellation?.value
            switch result.code {
            case FP_SUCCESS:
                if enroll {
                    progress = 1
                    phase = .success("指纹录入完成！")
                    await reload()
                } else {
                    let name = result.name.isEmpty ? "已录入指纹" : result.name
                    phase = .success("验证通过：\(name)")
                    showVerificationGlow()
                }
            case FP_CANCELLED where phase == .cancelling:
                sheet = nil
                phase = .idle
            default:
                if phase == .cancelling, cancellation == nil || cancelResult?.code == FP_NOT_FOUND {
                    sheet = nil
                    phase = .idle
                } else {
                    phase = .failure(result.error)
                    if !result.message.isEmpty { diagnostic = result.message }
                    if enroll && result.code == FP_FULL { await reload() }
                }
            }
            cancellation = nil
            busy = false
        }
    }

    private func receive(_ frame: SensorFrame, enroll: Bool) {
        receivedSensorFrame = true
        if phase == .cancelling {
            sendCancellation()
            return
        }
        guard phase == .scanning else { return }
        if frame.message.localizedCaseInsensitiveContains("try") {
            guidance = "请稍微移动手指位置重试"
            return
        }
        guard enroll, let count = frame.remaining else { return }
        if initialRemaining == nil { initialRemaining = count }
        if remaining != count { sample += 1 }
        remaining = count
        if let initialRemaining, initialRemaining > 0 {
            progress = max(progress, min(1, 1 - Double(count) / Double(initialRemaining)))
        } else if count == 0 {
            progress = 1
        }
        guidance = count == 0 ? "正在安全保存至 TrustZone…" : "再轻触 \(count) 次，覆盖手指边缘区域"
    }

    func cancelOrClose() {
        if phase == .scanning {
            phase = .cancelling
            sendCancellation()
        } else if !phase.running && !busy {
            sheet = nil
        }
    }

    private func sendCancellation() {
        // A sensor frame confirms that the daemon has registered this operation as active.
        guard receivedSensorFrame, !captureFinished, cancellation == nil else { return }
        cancellation = Task { await FingerprintIPC.exchange(FP_CANCEL) }
    }

    private func showVerificationGlow() {
        verificationGlow?.cancel()
        verified = true
        verificationGlow = Task {
            try? await Task.sleep(for: .seconds(3))
            if !Task.isCancelled { verified = false }
        }
    }

    func rename(_ finger: Finger, to name: String) {
        guard !busy, FingerprintIPC.validName(name) else { return }
        sheet = nil
        change(FP_RENAME, id: finger.id, name: name)
    }

    func delete(_ finger: Finger) {
        guard canEdit else { return }
        change(FP_DELETE, id: finger.id)
    }

    func setSudo(_ enabled: Bool) {
        guard canEdit, !enabled || canEnableSudo else { return }
        change(FP_SUDO_SET, value: enabled)
    }

    func setLock(_ enabled: Bool) {
        guard canEdit else { return }
        change(FP_LOCK_SET, value: enabled)
    }

    private func change(_ action: FpAction, id: UInt32 = 0, name: String = "", value: Bool = false) {
        busy = true
        notice = nil
        Task {
            let result = await FingerprintIPC.exchange(action, id: id, name: name, value: value)
            if result.code == FP_SUCCESS {
                if action == FP_RENAME || action == FP_DELETE {
                    await reload()
                } else {
                    flags = result.flags
                }
            } else {
                notice = result.error
                if !result.message.isEmpty { diagnostic = result.message }
            }
            busy = false
        }
    }

    func updateAutoLock() { autoLock = SleepLock.read() }

    func setAutoLock(_ enabled: Bool) {
        SleepLock.write(enabled)
        updateAutoLock()
    }

    func lockScreen() {
        guard !busy, sheet == nil else { return }
        guard let login = dlopen("/System/Library/PrivateFrameworks/login.framework/Versions/A/login", RTLD_LAZY | RTLD_LOCAL) else {
            notice = "无法打开系统锁屏服务。"
            return
        }
        defer { dlclose(login) }
        guard let symbol = dlsym(login, "SACLockScreenImmediate") else {
            notice = "当前系统无法从此应用立即锁屏。"
            return
        }
        typealias LockScreen = @convention(c) () -> Void
        unsafeBitCast(symbol, to: LockScreen.self)()
    }
}

private let rose = Color(red: 1, green: 55.0 / 255, blue: 95.0 / 255)
private let jade = Color(red: 48.0 / 255, green: 209.0 / 255, blue: 88.0 / 255)
private let hairline = Color(nsColor: .separatorColor).opacity(0.52)

private struct FingerprintBadge: View {
    let diameter: CGFloat
    let tint: Color
    var pulsing = false
    var success = false
    var progress: Double? = nil
    var sample = 0

    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @State private var pulse = false
    @State private var ripple = false

    var body: some View {
        ZStack {
            Circle().fill(.ultraThinMaterial)
            Circle().fill(RadialGradient(colors: [tint.opacity(0.23), tint.opacity(0.035)],
                                         center: .topLeading, startRadius: 0, endRadius: diameter))
            Circle().strokeBorder(tint.opacity(0.19), lineWidth: 1)

            if let progress {
                Circle().strokeBorder(hairline, lineWidth: 2.5).padding(5)
                Circle().trim(from: 0, to: progress)
                    .stroke(tint, style: StrokeStyle(lineWidth: 2.5, lineCap: .round))
                    .rotationEffect(.degrees(-90))
                    .padding(6)
                    .animation(reduceMotion ? nil : .easeInOut(duration: 0.3), value: progress)
            }

            if sample > 0 && !reduceMotion {
                Circle().strokeBorder(tint, lineWidth: 1.6)
                    .scaleEffect(ripple ? 1.13 : 0.82)
                    .opacity(ripple ? 0 : 0.65)
                    .id(sample)
            }

            if success {
                Image(systemName: "checkmark")
                    .font(.system(size: diameter * 0.31, weight: .semibold, design: .rounded))
                    .transition(.opacity.combined(with: .scale(scale: 0.84)))
            } else {
                Canvas { context, size in
                    let center = CGPoint(x: size.width * 0.5, y: size.height * 0.54)
                    for ridge in 0..<12 {
                        let radius = size.width * (0.043 + CGFloat(ridge) * 0.0385)
                        let left = CGPoint(x: center.x - radius * 0.9, y: center.y + radius * 0.58)
                        let right = CGPoint(x: center.x + radius, y: center.y + radius * 0.46)
                        let crown = CGPoint(x: center.x + radius * 0.12, y: center.y - radius)
                        var path = Path()
                        path.move(to: left)
                        path.addCurve(to: crown,
                                      control1: CGPoint(x: center.x - radius * 1.22, y: center.y - radius * 0.26),
                                      control2: CGPoint(x: center.x - radius * 0.64, y: crown.y))
                        path.addCurve(to: right,
                                      control1: CGPoint(x: center.x + radius * 0.82, y: crown.y),
                                      control2: CGPoint(x: center.x + radius * 1.16, y: center.y - radius * 0.36))
                        context.stroke(path, with: .color(tint.opacity(ridge.isMultiple(of: 4) ? 0.65 : 1)),
                                       style: StrokeStyle(lineWidth: max(0.7, size.width * 0.021), lineCap: .round))
                    }
                }
                .frame(width: diameter * 0.67, height: diameter * 0.72)
                .transition(.opacity)
            }
        }
        .foregroundStyle(tint)
        .shadow(color: tint.opacity(pulsing && pulse ? 0.38 : 0.12), radius: diameter * 0.12)
        .scaleEffect(pulsing && pulse ? 1.035 : 1)
        .frame(width: diameter, height: diameter)
        .accessibilityHidden(true)
        .animation(reduceMotion ? nil : .easeInOut(duration: 0.28), value: success)
        .onChange(of: pulsing, initial: true) { _, active in
            if active && !reduceMotion {
                withAnimation(.easeInOut(duration: 1.45).repeatForever(autoreverses: true)) { pulse = true }
            } else {
                withAnimation(.easeOut(duration: 0.2)) { pulse = false }
            }
        }
        .onChange(of: sample) { _, _ in
            guard !reduceMotion else { return }
            withAnimation(nil) { ripple = false }
            withAnimation(.easeOut(duration: 0.65)) { ripple = true }
        }
    }
}

private struct StatusPill: View {
    let title: String
    let tint: Color

    var body: some View {
        HStack(spacing: 6) {
            Circle().fill(tint).frame(width: 6, height: 6)
            Text(title).font(.caption.weight(.medium))
        }
        .foregroundStyle(.primary)
        .padding(.horizontal, 9).padding(.vertical, 5)
        .background(tint.opacity(0.1), in: Capsule())
        .overlay { Capsule().strokeBorder(tint.opacity(0.16)) }
        .fixedSize(horizontal: true, vertical: false)
    }
}

private struct SettingsCard<Content: View>: View {
    @ViewBuilder let content: Content

    var body: some View {
        content
            .frame(maxWidth: .infinity, alignment: .leading)
            .background(.regularMaterial, in: RoundedRectangle(cornerRadius: 18))
            .overlay { RoundedRectangle(cornerRadius: 18).strokeBorder(hairline, lineWidth: 0.75) }
    }
}

private struct FingerTile: View {
    let finger: Finger
    let rename: () -> Void
    let delete: () -> Void

    @Environment(\.isEnabled) private var enabled
    @State private var hovered = false
    @FocusState private var actionFocused: Bool

    var body: some View {
        VStack(spacing: 7) {
            Image(systemName: "touchid")
                .font(.system(size: 34, weight: .regular))
                .foregroundStyle(rose)
                .frame(width: 54, height: 54)
                .background(rose.opacity(0.10), in: Circle())
                .accessibilityHidden(true)
            Text(finger.name)
                .font(.system(size: 13, weight: .medium))
                .lineLimit(1)
                .truncationMode(.tail)
        }
        .padding(.horizontal, 8)
        .frame(maxWidth: .infinity)
        .frame(height: 114)
        .background(Color(nsColor: .controlBackgroundColor).opacity(hovered ? 0.96 : 0.65),
                    in: RoundedRectangle(cornerRadius: 14))
        .overlay { RoundedRectangle(cornerRadius: 14).strokeBorder(hovered ? rose.opacity(0.35) : hairline, lineWidth: 0.75) }
        .overlay(alignment: .top) {
            HStack {
                action("pencil", title: "重命名", callback: rename)
                Spacer()
                action("xmark", title: "删除", callback: delete)
            }
            .padding(6)
            .opacity(enabled && (hovered || actionFocused) ? 1 : 0)
            .allowsHitTesting(hovered || actionFocused)
        }
        .shadow(color: .black.opacity(hovered && enabled ? 0.12 : 0), radius: 7, y: 3)
        .onHover { inside in withAnimation(.easeOut(duration: 0.16)) { hovered = inside } }
        .contextMenu {
            Button("重命名", systemImage: "pencil", action: rename)
            Button("删除", systemImage: "trash", role: .destructive, action: delete)
        }
    }

    private func action(_ symbol: String, title: String, callback: @escaping () -> Void) -> some View {
        Button(action: callback) {
            Image(systemName: symbol)
                .font(.system(size: 9, weight: .semibold))
                .foregroundStyle(.secondary)
                .frame(width: 21, height: 21)
                .background(.regularMaterial, in: Circle())
                .contentShape(Circle())
        }
        .buttonStyle(.plain)
        .focused($actionFocused)
        .accessibilityLabel(title + " " + finger.name)
        .help(title)
    }
}

private struct AddFingerTile: View {
    let full: Bool
    let action: () -> Void

    var body: some View {
        Button(action: action) {
            VStack(spacing: 7) {
                Image(systemName: "plus")
                    .font(.system(size: 24, weight: .medium))
                    .foregroundStyle(Color.accentColor)
                    .frame(width: 54, height: 54)
                    .background(Color.accentColor.opacity(0.09), in: Circle())
                Text("添加指纹").font(.system(size: 13, weight: .medium))
            }
            .frame(maxWidth: .infinity)
            .frame(height: 114)
            .background(Color.accentColor.opacity(0.035), in: RoundedRectangle(cornerRadius: 14))
            .overlay {
                RoundedRectangle(cornerRadius: 14)
                    .strokeBorder(Color.accentColor.opacity(0.42), style: StrokeStyle(lineWidth: 1, dash: [4, 4]))
            }
            .contentShape(RoundedRectangle(cornerRadius: 14))
            .opacity(full ? 0.48 : 1)
        }
        .buttonStyle(.plain)
        .disabled(full)
        .help(full ? "指纹存储已满，最多可录入 5 枚" : "录入新的指纹")
    }
}

private struct PolicyRow: View {
    let symbol: String
    let tint: Color
    let title: String
    let subtitle: String
    var status: String? = nil
    var statusTint: Color = .secondary
    @Binding var isOn: Bool
    var enabled = true

    var body: some View {
        HStack(spacing: 11) {
            Image(systemName: symbol)
                .font(.system(size: 13, weight: .semibold))
                .foregroundStyle(.white)
                .frame(width: 28, height: 28)
                .background(tint.gradient, in: RoundedRectangle(cornerRadius: 7))
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 3) {
                Text(title).font(.system(size: 13, weight: .medium))
                Text(subtitle).font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
            }
            Spacer(minLength: 6)
            if let status { StatusPill(title: status, tint: statusTint) }
            Toggle(title, isOn: $isOn)
                .labelsHidden()
                .toggleStyle(.switch)
                .controlSize(.small)
                .disabled(!enabled)
        }
        .padding(.horizontal, 15)
        .padding(.vertical, 10)
    }
}

struct SettingsView: View {
    @ObservedObject var model: FingerprintModel
    @State private var deleteCandidate: Finger?
    @State private var showDetails = false

    private let columns = [GridItem(.adaptive(minimum: 100, maximum: 119), spacing: 9, alignment: .leading)]

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 17) {
                hero
                if let notice = model.notice {
                    Label(notice, systemImage: "exclamationmark.circle")
                        .font(.callout)
                        .foregroundStyle(.red)
                }
                fingerprintSection
                policySection
                diagnostics
                Label("指纹模板加密保存于 SM8750 TrustZone 安全存储，绝不保存或模拟输入账户密码。",
                      systemImage: "lock.shield")
                    .font(.caption)
                    .foregroundStyle(.secondary)
                    .padding(.horizontal, 3)
            }
            .frame(maxWidth: 760)
            .padding(.horizontal, 23)
            .padding(.top, 12)
            .padding(.bottom, 21)
            .frame(maxWidth: .infinity)
        }
        .sheet(item: $model.sheet) { sheet in
            switch sheet {
            case .enrollment: EnrollmentSheet(model: model, name: model.suggestedName)
            case .verification: VerificationSheet(model: model)
            case .rename(let finger): RenameSheet(model: model, finger: finger)
            }
        }
        .alert("删除指纹？", isPresented: Binding(get: { deleteCandidate != nil }, set: { if !$0 { deleteCandidate = nil } }),
               presenting: deleteCandidate) { finger in
            Button("取消", role: .cancel) { deleteCandidate = nil }
            Button("删除", role: .destructive) {
                model.delete(finger)
                deleteCandidate = nil
            }
        } message: { finger in
            Text("“\(finger.name)”将从此设备的指纹列表中移除。")
        }
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didBecomeActiveNotification)) { _ in
            model.updateAutoLock()
        }
    }

    private var hero: some View {
        let tint: Color = model.verified ? jade : model.busy ? rose : model.statusError != nil ? .red : .blue
        return SettingsCard {
            HStack(spacing: 15) {
                FingerprintBadge(diameter: 72, tint: tint,
                                 pulsing: model.busy, success: model.verified)
                VStack(alignment: .leading, spacing: 5) {
                    Text("触控 ID 与指纹")
                        .font(.system(size: 22, weight: .bold, design: .rounded))
                        .accessibilityAddTraits(.isHeader)
                    Text("Xiaomi Pad 8 Pro · Goodix GF3656 侧边指纹 · TrustZone QTEE")
                        .font(.system(size: 11))
                        .foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                    heroStatus
                }
                .frame(maxWidth: .infinity, alignment: .leading)
                VStack(alignment: .trailing, spacing: 7) {
                    Button("验证测试", systemImage: "checkmark.shield", action: model.openVerification)
                        .buttonStyle(.borderedProminent)
                        .disabled(!model.canVerify)
                    Button("立即锁屏", systemImage: "lock.fill", action: model.lockScreen)
                        .buttonStyle(.bordered)
                        .disabled(model.busy || model.sheet != nil)
                }
                .buttonBorderShape(.capsule)
                .controlSize(.small)
                .fixedSize()
            }
            .padding(16)
            .background {
                RoundedRectangle(cornerRadius: 18)
                    .fill(LinearGradient(colors: [.blue.opacity(0.10), .indigo.opacity(0.045), .clear],
                                         startPoint: .topLeading, endPoint: .bottomTrailing))
            }
        }
    }

    private var heroStatus: some View {
        let chip = model.hardware.chip
        return Group {
            if model.busy {
                StatusPill(title: "正在处理", tint: .orange)
            } else if model.statusError != nil {
                StatusPill(title: "硬件或服务异常", tint: .red)
            } else if let chip {
                StatusPill(title: "硬件已就绪 · 芯片 \(chip)", tint: .green)
            } else {
                StatusPill(title: "等待硬件状态", tint: .secondary)
            }
        }
        .help(model.statusError ?? "Goodix 指纹传感器")
    }

    private var fingerprintSection: some View {
        VStack(alignment: .leading, spacing: 7) {
            sectionTitle("已录入指纹")
            SettingsCard {
                VStack(alignment: .leading, spacing: 10) {
                    HStack {
                        Text("指纹").font(.system(size: 13, weight: .semibold))
                        Spacer()
                        Text("\(model.fingers.count) / \(FingerprintModel.capacity)")
                            .font(.caption.monospacedDigit().weight(.medium))
                            .foregroundStyle(.secondary)
                            .padding(.horizontal, 8).padding(.vertical, 4)
                            .background(Color(nsColor: .controlBackgroundColor), in: Capsule())
                    }
                    LazyVGrid(columns: columns, alignment: .leading, spacing: 9) {
                        ForEach(model.fingers) { finger in
                            FingerTile(finger: finger, rename: { model.sheet = .rename(finger) },
                                       delete: { deleteCandidate = finger })
                        }
                        AddFingerTile(full: model.atCapacity, action: model.openEnrollment)
                    }
                    .disabled(!model.canEdit)
                    if model.outsideAccount > 0 {
                        Text("传感器还保存有 \(model.outsideAccount) 枚其他账户的指纹。")
                            .font(.caption).foregroundStyle(.secondary)
                    }
                }
                .padding(14)
            }
        }
    }

    private var policySection: some View {
        VStack(alignment: .leading, spacing: 7) {
            sectionTitle("将指纹用于")
            SettingsCard {
                VStack(spacing: 0) {
                    PolicyRow(symbol: "lock.open.fill", tint: .blue, title: "用于解锁屏幕与唤醒",
                              subtitle: "锁屏或按电源键唤醒后，轻触侧边指纹即可解锁（随时可输入密码回退）",
                              status: model.lockStatus, statusTint: model.lockReady ? .green : .orange,
                              isOn: Binding(get: { model.lockRequested }, set: model.setLock),
                              enabled: model.canEdit)
                    Divider().padding(.leading, 54)
                    PolicyRow(symbol: "terminal.fill", tint: .orange, title: "用于终端 sudo 认证",
                              subtitle: "在终端执行 sudo 命令时直接通过指纹提权",
                              status: model.sudoStatus, statusTint: model.pamInstalled && !model.fingers.isEmpty ? .green : .orange,
                              isOn: Binding(get: { model.sudoEnabled }, set: model.setSudo),
                              enabled: model.canEdit && model.canEnableSudo)
                    Divider().padding(.leading, 54)
                    PolicyRow(symbol: "moon.stars.fill", tint: .indigo, title: "休眠或按电源键时自动锁屏",
                              subtitle: "配合睡眠锁定策略，唤醒后进入锁屏等待指纹解锁",
                              isOn: Binding(get: { model.autoLock }, set: model.setAutoLock))
                }
            }
        }
    }

    private var diagnostics: some View {
        SettingsCard {
            DisclosureGroup(isExpanded: $showDetails) {
                VStack(alignment: .leading, spacing: 9) {
                    Divider()
                    if let error = model.statusError {
                        Label(error, systemImage: "exclamationmark.circle").foregroundStyle(.red)
                    }
                    Grid(alignment: .leading, horizontalSpacing: 15, verticalSpacing: 8) {
                        detail("芯片 ID", model.hardware["chip"])
                        detail("QTEE Controller", model.hardware["controller"])
                        detail("GPIO 85 触发计数", model.hardware["edges"])
                        detail("SCM / QTEE 状态", "\(model.hardware["SCM"]) / \(model.hardware["QTEE"])")
                        detail("PAM 与锁屏接入", "\(model.sudoStatus) · \(model.lockStatus)")
                    }
                    if let diagnostic = model.diagnostic {
                        Text(diagnostic).font(.caption.monospaced()).foregroundStyle(.secondary).textSelection(.enabled)
                    }
                    Button("刷新状态", systemImage: "arrow.clockwise", action: model.refresh)
                        .controlSize(.small)
                        .disabled(model.busy || model.sheet != nil)
                }
                .font(.callout)
                .padding(.top, 8)
            } label: {
                Label("硬件与服务诊断", systemImage: "waveform.path.ecg")
                    .font(.system(size: 13, weight: .semibold))
            }
            .padding(.horizontal, 15)
            .padding(.vertical, 10)
        }
    }

    private func detail(_ name: String, _ value: String) -> some View {
        GridRow {
            Text(name).foregroundStyle(.secondary)
            Text(value).monospacedDigit().textSelection(.enabled)
        }
    }

    private func sectionTitle(_ title: String) -> some View {
        Text(title).font(.system(size: 14, weight: .semibold))
            .accessibilityAddTraits(.isHeader)
            .padding(.leading, 3)
    }
}

private struct EnrollmentSheet: View {
    @ObservedObject var model: FingerprintModel
    @State var name: String

    private var trimmed: String { name.trimmingCharacters(in: .whitespacesAndNewlines) }
    private var nameValid: Bool { !trimmed.isEmpty && FingerprintIPC.validName(trimmed) }

    private var badgeTint: Color {
        switch model.phase {
        case .success: return jade
        case .failure: return .red
        default: return rose
        }
    }

    private var headline: String {
        switch model.phase {
        case .idle: return "添加新指纹"
        case .scanning: return model.remaining == 0 ? "正在保存指纹…" : "请轻触并抬起侧边指纹键"
        case .cancelling: return "正在取消录入…"
        case .success(let text): return text
        case .failure: return "指纹录入未完成"
        }
    }

    private var detailText: String {
        switch model.phase {
        case .idle: return "先为这枚指纹命名，点击“开始录入”后反复轻触电源键指纹区。"
        case .scanning:
            return model.guidance.isEmpty ? "请将手指轻放在侧面电源键上，感受反馈后抬起再次轻触。" : model.guidance
        case .cancelling: return "正在停止本次采集，请稍候。"
        case .success: return "已加密写入 TrustZone 安全数据库，可用于锁屏唤醒与 sudo 验证。"
        case .failure(let err): return err
        }
    }

    var body: some View {
        VStack(spacing: 18) {
            FingerprintBadge(diameter: 150, tint: badgeTint,
                             pulsing: model.phase == .scanning,
                             success: { if case .success = model.phase { return true }; return false }(),
                             progress: model.phase == .idle ? 0 : model.progress,
                             sample: model.sample)
                .padding(.top, 8)

            VStack(spacing: 6) {
                Text(headline).font(.system(size: 17, weight: .semibold, design: .rounded))
                Text(detailText)
                    .font(.callout)
                    .foregroundStyle(.secondary)
                    .multilineTextAlignment(.center)
                    .fixedSize(horizontal: false, vertical: true)
            }
            .frame(maxWidth: 320)

            if model.phase == .idle {
                TextField("指纹名称（例如：食指、拇指）", text: $name)
                    .textFieldStyle(.roundedBorder)
                    .frame(width: 240)
                    .onSubmit { if nameValid { model.scan(enroll: true, name: trimmed) } }
            }

            HStack(spacing: 10) {
                if case .success = model.phase {
                    Button("完成") { model.cancelOrClose() }
                        .buttonStyle(.borderedProminent)
                        .keyboardShortcut(.defaultAction)
                } else if model.phase == .idle {
                    Button("取消", role: .cancel) { model.cancelOrClose() }
                    Button("开始录入") { model.scan(enroll: true, name: trimmed) }
                        .buttonStyle(.borderedProminent)
                        .disabled(!nameValid)
                        .keyboardShortcut(.defaultAction)
                } else if case .failure = model.phase {
                    Button("关闭", role: .cancel) { model.cancelOrClose() }
                    Button("重试") {
                        model.retryEnrollment()
                    }
                    .buttonStyle(.borderedProminent)
                } else {
                    Button("取消录入", role: .cancel) { model.cancelOrClose() }
                        .disabled(model.phase == .cancelling)
                }
            }
            .controlSize(.regular)
        }
        .padding(24)
        .frame(width: 390)
        .interactiveDismissDisabled(model.phase.running)
    }
}

private struct VerificationSheet: View {
    @ObservedObject var model: FingerprintModel
    @State private var shake = false

    private var tint: Color {
        switch model.phase {
        case .success: return jade
        case .failure: return .red
        default: return .blue
        }
    }

    private var headline: String {
        switch model.phase {
        case .scanning: return "请轻触侧边指纹键"
        case .cancelling: return "正在取消…"
        case .success(let text): return text
        case .failure: return "指纹未匹配"
        case .idle: return "验证测试"
        }
    }

    private var detailText: String {
        switch model.phase {
        case .scanning: return "将已录入的手指轻放在电源键指纹区进行硬件验证。"
        case .success: return "SM8750 TrustZone 硬件比对成功。"
        case .failure(let err): return err
        default: return ""
        }
    }

    var body: some View {
        VStack(spacing: 16) {
            FingerprintBadge(diameter: 120, tint: tint,
                             pulsing: model.phase == .scanning,
                             success: { if case .success = model.phase { return true }; return false }())
                .offset(x: shake ? -8 : 0)
                .animation(.default.repeatCount(3, autoreverses: true).speed(6), value: shake)
                .padding(.top, 6)

            VStack(spacing: 5) {
                Text(headline).font(.system(size: 16, weight: .semibold, design: .rounded))
                if !detailText.isEmpty {
                    Text(detailText)
                        .font(.callout)
                        .foregroundStyle(.secondary)
                        .multilineTextAlignment(.center)
                }
            }
            .frame(maxWidth: 300)

            HStack(spacing: 10) {
                if model.phase.running {
                    Button("取消", role: .cancel) { model.cancelOrClose() }
                        .disabled(model.phase == .cancelling)
                } else {
                    Button("完成") { model.cancelOrClose() }
                        .buttonStyle(.borderedProminent)
                        .keyboardShortcut(.defaultAction)
                }
            }
        }
        .padding(24)
        .frame(width: 360)
        .interactiveDismissDisabled(model.phase.running)
        .onChange(of: model.phase) { _, phase in
            if case .failure = phase { shake.toggle() }
        }
    }
}

private struct RenameSheet: View {
    @ObservedObject var model: FingerprintModel
    let finger: Finger
    @State private var name: String

    init(model: FingerprintModel, finger: Finger) {
        self.model = model
        self.finger = finger
        _name = State(initialValue: finger.name)
    }

    private var trimmed: String { name.trimmingCharacters(in: .whitespacesAndNewlines) }
    private var valid: Bool { !trimmed.isEmpty && FingerprintIPC.validName(trimmed) }

    var body: some View {
        VStack(spacing: 16) {
            Text("重命名指纹").font(.headline)
            TextField("指纹名称", text: $name)
                .textFieldStyle(.roundedBorder)
                .frame(width: 240)
                .onSubmit { if valid { model.rename(finger, to: trimmed) } }
            HStack(spacing: 10) {
                Button("取消", role: .cancel) { model.sheet = nil }
                Button("保存") { model.rename(finger, to: trimmed) }
                    .buttonStyle(.borderedProminent)
                    .disabled(!valid)
                    .keyboardShortcut(.defaultAction)
            }
        }
        .padding(22)
        .frame(width: 320)
    }
}

@MainActor
private final class AppDelegate: NSObject, NSApplicationDelegate {
    private var window: NSWindow?
    private let model = FingerprintModel()

    func applicationDidFinishLaunching(_ notification: Notification) {
        let win = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 700, height: 610),
                           styleMask: [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView],
                           backing: .buffered, defer: false)
        win.title = "触控 ID 与指纹"
        win.titlebarAppearsTransparent = true
        win.titleVisibility = .hidden
        win.minSize = NSSize(width: 640, height: 540)
        win.isOpaque = false
        win.backgroundColor = .clear

        let effect = NSVisualEffectView()
        effect.material = .underWindowBackground
        effect.blendingMode = .behindWindow
        effect.state = .followsWindowActiveState

        let hosting = NSHostingView(rootView: SettingsView(model: model))
        hosting.translatesAutoresizingMaskIntoConstraints = false
        effect.addSubview(hosting)
        NSLayoutConstraint.activate([
            hosting.topAnchor.constraint(equalTo: effect.topAnchor, constant: 24),
            hosting.leadingAnchor.constraint(equalTo: effect.leadingAnchor),
            hosting.trailingAnchor.constraint(equalTo: effect.trailingAnchor),
            hosting.bottomAnchor.constraint(equalTo: effect.bottomAnchor)
        ])

        win.contentView = effect
        win.center()
        win.makeKeyAndOrderFront(nil)
        self.window = win
        NSApp.activate(ignoringOtherApps: true)
        model.refresh()
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }

    @objc func refreshMenu() { model.refresh() }
    @objc func lockMenu() { model.lockScreen() }
}

@MainActor
private final class LockHudModel: ObservableObject {
    @Published var phase: String = "idle"
    @Published var seq: Int = 0
}

private struct LockHudPillView: View {
    @ObservedObject var model: LockHudModel
    @State private var shake = false

    private var iconName: String {
        switch model.phase {
        case "matched": return "checkmark.circle.fill"
        case "no_match": return "xmark.circle.fill"
        case "retry": return "exclamationmark.circle.fill"
        default: return "touchid"
        }
    }

    private var tint: Color {
        switch model.phase {
        case "matched": return jade
        case "no_match": return .red
        case "retry": return .orange
        case "scanning": return rose
        default: return .white
        }
    }

    private var title: String {
        switch model.phase {
        case "scanning": return "正在验证指纹…"
        case "matched": return "指纹已通过 · 正在解锁"
        case "no_match": return "指纹未匹配，请重试或输入密码"
        case "retry": return "请完整轻放手指重试"
        default: return "请输入密码或按指纹解锁"
        }
    }

    var body: some View {
        HStack(spacing: 8) {
            Image(systemName: iconName)
                .font(.system(size: 16, weight: .medium))
                .foregroundStyle(tint)
                .frame(width: 22, height: 22)
                .background(tint.opacity(model.phase == "ready" ? 0.14 : 0.22), in: Circle())
            Text(title)
                .font(.system(size: 12.5, weight: .medium))
                .foregroundStyle(.white.opacity(0.95))
                .lineLimit(1)
        }
        .padding(.horizontal, 13)
        .padding(.vertical, 6)
        .background(.ultraThinMaterial, in: Capsule())
        .environment(\.colorScheme, .dark)
        .overlay {
            Capsule().strokeBorder(tint.opacity(model.phase == "ready" ? 0.25 : 0.55), lineWidth: 0.85)
        }
        .shadow(color: .black.opacity(0.24), radius: 5, y: 2)
        .offset(x: shake ? -6 : 0)
        .animation(.default.repeatCount(3, autoreverses: true).speed(6), value: shake)
        .onChange(of: model.seq) { _, _ in
            if model.phase == "no_match" || model.phase == "retry" { shake.toggle() }
        }
        .padding(16)
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .center)
    }
}

private final class SkyLightLockSpace {
    private typealias MainCidFn = @convention(c) () -> Int32
    private typealias SpaceCreateFn = @convention(c) (Int32, Int32, CFDictionary?) -> UInt64
    private typealias SpaceDestroyFn = @convention(c) (Int32, UInt64) -> Void
    private typealias SetLevelFn = @convention(c) (Int32, UInt64, Int32) -> Int32
    private typealias ShowHideFn = @convention(c) (Int32, CFArray) -> Void
    private typealias AddWindowsFn = @convention(c) (Int32, CFArray, CFArray) -> Void

    private let mainCid: MainCidFn?
    private let spaceCreate: SpaceCreateFn?
    private let spaceDestroy: SpaceDestroyFn?
    private let setLevel: SetLevelFn?
    private let showSpaces: ShowHideFn?
    private let hideSpaces: ShowHideFn?
    private let addWindows: AddWindowsFn?
    private var cid: Int32 = 0
    private var space: UInt64 = 0
    private var attachedWindow: Int = -1

    init() {
        let handle = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/SkyLight", RTLD_LAZY | RTLD_LOCAL)
        func sym<T>(_ name: String) -> T? {
            guard let handle, let p = dlsym(handle, name) else { return nil }
            return unsafeBitCast(p, to: T.self)
        }
        mainCid = sym("SLSMainConnectionID")
        spaceCreate = sym("SLSSpaceCreate")
        spaceDestroy = sym("SLSSpaceDestroy")
        setLevel = sym("SLSSpaceSetAbsoluteLevel")
        showSpaces = sym("SLSShowSpaces")
        hideSpaces = sym("SLSHideSpaces")
        addWindows = sym("SLSAddWindowsToSpaces")
    }

    func attachAndShow(windowNumber: Int) {
        guard windowNumber > 0, let mainCid, let spaceCreate, let setLevel, let showSpaces, let addWindows else { return }
        if cid == 0 { cid = mainCid() }
        guard cid != 0 else { return }
        if space == 0 {
            space = spaceCreate(cid, 1, nil)
            if space != 0 {
                // kCGSSpaceAbsoluteLevelVoiceOver (500) sits above kCGSSpaceAbsoluteLevelScreenLock (300)
                _ = setLevel(cid, space, 500)
            }
        }
        guard space != 0 else { return }
        if attachedWindow != windowNumber {
            addWindows(cid, [NSNumber(value: windowNumber)] as CFArray, [NSNumber(value: space)] as CFArray)
            attachedWindow = windowNumber
        }
        showSpaces(cid, [NSNumber(value: space)] as CFArray)
    }

    func hide() {
        guard cid != 0, space != 0, let hideSpaces else { return }
        hideSpaces(cid, [NSNumber(value: space)] as CFArray)
    }

    deinit {
        if cid != 0, space != 0 {
            hideSpaces?(cid, [NSNumber(value: space)] as CFArray)
            spaceDestroy?(cid, space)
        }
    }
}

@MainActor
private final class LockHudController: NSObject, NSApplicationDelegate {
    private var panel: NSPanel?
    private let model = LockHudModel()
    private let skySpace = SkyLightLockSpace()
    private var timer: Timer?
    private var lastSeq = -1
    private var lastLocked = false

    func applicationDidFinishLaunching(_ notification: Notification) {
        let dnc = DistributedNotificationCenter.default()
        dnc.addObserver(self, selector: #selector(screenLocked), name: NSNotification.Name("com.apple.screenIsLocked"), object: nil)
        dnc.addObserver(self, selector: #selector(screenUnlocked), name: NSNotification.Name("com.apple.screenIsUnlocked"), object: nil)
        let ws = NSWorkspace.shared.notificationCenter
        ws.addObserver(self, selector: #selector(screenWoke), name: NSWorkspace.screensDidWakeNotification, object: nil)
        ws.addObserver(self, selector: #selector(screenWoke), name: NSWorkspace.didWakeNotification, object: nil)
        timer = Timer.scheduledTimer(withTimeInterval: 0.08, repeats: true) { [weak self] _ in
            Task { @MainActor in self?.tick() }
        }
        tick()
    }

    @objc private func screenLocked() { lastLocked = true; tick() }
    @objc private func screenUnlocked() { lastLocked = false; hide() }
    @objc private func screenWoke() { tick() }

    private func isScreenLocked() -> Bool {
        guard let dict = CGSessionCopyCurrentDictionary() as? [String: Any] else { return lastLocked }
        if let onConsole = dict[kCGSessionOnConsoleKey as String] as? Bool, !onConsole { return false }
        if let locked = dict["CGSSessionScreenIsLocked"] as? Bool { return locked }
        if let n = dict["CGSSessionScreenIsLocked"] as? NSNumber { return n.intValue != 0 }
        return lastLocked
    }

    private func readHudState() -> (String, Int)? {
        let fd = open("/var/run/piano-fp-lock.json", O_RDONLY | O_CLOEXEC | O_NOFOLLOW)
        guard fd >= 0 else { return nil }
        defer { close(fd) }
        var st = stat()
        guard fstat(fd, &st) == 0, (st.st_mode & S_IFMT) == S_IFREG, st.st_uid == 0,
              st.st_size > 0, st.st_size < 1024 else { return nil }
        var data = Data(count: Int(st.st_size))
        let n = data.withUnsafeMutableBytes { Darwin.read(fd, $0.baseAddress, $0.count) }
        guard n == data.count,
              let obj = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
              let phase = obj["phase"] as? String,
              let seq = (obj["seq"] as? NSNumber)?.intValue else { return nil }
        return (phase, seq)
    }

    private func ensurePanel() -> NSPanel {
        if let panel { return panel }
        let p = NSPanel(contentRect: NSRect(x: 0, y: 0, width: 340, height: 72),
                        styleMask: [.borderless, .nonactivatingPanel],
                        backing: .buffered, defer: false)
        p.isOpaque = false
        p.backgroundColor = .clear
        p.hasShadow = false
        p.ignoresMouseEvents = true
        p.hidesOnDeactivate = false
        p.canBecomeVisibleWithoutLogin = true
        p.level = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.screenSaverWindow)) + 50)
        p.collectionBehavior = [.stationary, .ignoresCycle, .fullScreenAuxiliary]
        let host = NSHostingView(rootView: LockHudPillView(model: model))
        p.contentView = host
        self.panel = p
        return p
    }

    private func position(_ p: NSPanel) {
        let screen = NSScreen.main ?? NSScreen.screens.first
        let frame = screen?.frame ?? NSRect(x: 0, y: 0, width: 1600, height: 1068)
        let w: CGFloat = 340
        let h: CGFloat = 72
        let x = frame.midX - w / 2
        // Capsule spans y+16..y+52; placing panel at minY+6 keeps capsule cleanly below password box
        // with full 16pt transparent shadow margin on every side (no rectangular clip).
        let y = frame.minY + 6
        p.setFrame(NSRect(x: x, y: y, width: w, height: h), display: true)
    }

    private func hide() {
        skySpace.hide()
        panel?.orderOut(nil)
        model.phase = "idle"
    }

    private func tick() {
        guard isScreenLocked() else {
            if panel?.isVisible == true { hide() }
            return
        }
        let state = readHudState()
        if let (phase, _) = state, phase == "disabled" {
            if panel?.isVisible == true { hide() }
            return
        }
        // Show immediately on screen lock / display wake even while daemon finishes waking sensor.
        let effectivePhase: String
        let effectiveSeq: Int
        if let (phase, seq) = state, phase != "idle" {
            effectivePhase = phase
            effectiveSeq = seq
        } else {
            effectivePhase = "ready"
            effectiveSeq = lastSeq < 0 ? 0 : lastSeq
        }
        if effectiveSeq != lastSeq || model.phase != effectivePhase {
            lastSeq = effectiveSeq
            model.phase = effectivePhase
            model.seq = effectiveSeq
        }
        let p = ensurePanel()
        position(p)
        p.orderFrontRegardless()
        skySpace.attachAndShow(windowNumber: p.windowNumber)
    }
}

#if !PREFPANE
@main
struct XiaomiFingerprintApp {
    @MainActor static func main() {
        let app = NSApplication.shared
        if CommandLine.arguments.contains("--lock-hud") {
            app.setActivationPolicy(.accessory)
            let hud = LockHudController()
            app.delegate = hud
            withExtendedLifetime(hud) { app.run() }
            return
        }
        app.setActivationPolicy(.regular)
        let delegate = AppDelegate()
        app.delegate = delegate

        let mainMenu = NSMenu()
        let appItem = NSMenuItem()
        mainMenu.addItem(appItem)
        let appMenu = NSMenu()
        appMenu.addItem(withTitle: "关于 Xiaomi Fingerprint", action: #selector(NSApplication.orderFrontStandardAboutPanel(_:)), keyEquivalent: "")
        appMenu.addItem(.separator())
        let refreshItem = NSMenuItem(title: "刷新状态", action: #selector(AppDelegate.refreshMenu), keyEquivalent: "r")
        refreshItem.target = delegate
        appMenu.addItem(refreshItem)
        let lockItem = NSMenuItem(title: "立即锁屏", action: #selector(AppDelegate.lockMenu), keyEquivalent: "l")
        lockItem.target = delegate
        appMenu.addItem(lockItem)
        appMenu.addItem(.separator())
        appMenu.addItem(withTitle: "退出 Xiaomi Fingerprint", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        appItem.submenu = appMenu

        let editItem = NSMenuItem()
        mainMenu.addItem(editItem)
        let editMenu = NSMenu(title: "编辑")
        editMenu.addItem(withTitle: "撤销", action: Selector(("undo:")), keyEquivalent: "z")
        editMenu.addItem(withTitle: "剪切", action: #selector(NSText.cut(_:)), keyEquivalent: "x")
        editMenu.addItem(withTitle: "拷贝", action: #selector(NSText.copy(_:)), keyEquivalent: "c")
        editMenu.addItem(withTitle: "粘贴", action: #selector(NSText.paste(_:)), keyEquivalent: "v")
        editMenu.addItem(withTitle: "全选", action: #selector(NSText.selectAll(_:)), keyEquivalent: "a")
        editItem.submenu = editMenu

        app.mainMenu = mainMenu
        withExtendedLifetime(delegate) { app.run() }
    }
}
#endif
