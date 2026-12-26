// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import PreferencePanes
import SwiftUI

@objc(XiaomiFingerprintPrefPane)
final class XiaomiFingerprintPrefPane: NSPreferencePane {
    private var model: FingerprintModel?

    override func loadMainView() -> NSView {
        let host: NSHostingView<SettingsView> = MainActor.assumeIsolated {
            let m = FingerprintModel()
            self.model = m
            return NSHostingView(rootView: SettingsView(model: m))
        }
        host.frame = NSRect(x: 0, y: 0, width: 668, height: 610)
        host.autoresizingMask = [.width, .height]
        self.mainView = host
        return host
    }

    override func mainViewDidLoad() {
        super.mainViewDidLoad()
        MainActor.assumeIsolated { model?.refresh() }
    }

    override func didSelect() {
        super.didSelect()
        MainActor.assumeIsolated { model?.refresh() }
    }
}
