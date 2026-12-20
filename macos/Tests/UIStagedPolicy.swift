// Historical partial deployment cases are test fixtures, never app launch options.
extension UITransition.Policy {
    init(_ env: [String: String]) {
        let legacyAllowed = ["", "0"].contains(env["MIDISPLAY_LEGACY_UI"] ?? "")
        let p1Enabled = env["MIDISPLAY_UI_P1"] == "1"
        let newEnabled = env["MIDISPLAY_UI_NEW"] == "1"
        enabled = legacyAllowed && (p1Enabled || newEnabled)
        let mask = env["MIDISPLAY_UI_BATCHES", default: ""]
        if !enabled {
            batches = 0
        } else if !mask.isEmpty {
            batches = mask.utf8.allSatisfy({ (48...57).contains($0) }) ? UInt8(mask) ?? 0 : 0
        } else if newEnabled {
            batches = 255 // M0..M7 (bits 0..7): all 15 targets
        } else {
            batches = 0
        }
        candidate = enabled && env["MIDISPLAY_UI_THEME"] == "1"
        previewOverride = UITransition.ThemePreviewOverride.parse(env, enabled: enabled)
    }
}
