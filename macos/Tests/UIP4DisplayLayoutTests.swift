import Foundation

private func makePlacement(
    hostId: String = "mac-1",
    hostOs: String = "macos",
    hostName: String = "Mac",
    displayKey: String,
    name: String? = nil,
    isBuiltin: Bool = false,
    isPrimary: Bool = false,
    rotationDegrees: Int = 0,
    widthMm: Double = 600,
    heightMm: Double = 340,
    logicalW: Double = 2560,
    logicalH: Double = 1440,
    xMm: Double = 0,
    yMm: Double = 0,
    smartMonitorId: String? = nil
) -> UnifiedDisplayPlacement {
    UnifiedDisplayPlacement(
        hostId: hostId,
        hostOs: hostOs,
        hostName: hostName,
        displayKey: displayKey,
        name: name ?? displayKey,
        isBuiltin: isBuiltin,
        isPrimary: isPrimary,
        rotationDegrees: rotationDegrees,
        widthMm: widthMm,
        heightMm: heightMm,
        logicalW: logicalW,
        logicalH: logicalH,
        xMm: xMm,
        yMm: yMm,
        smartMonitorId: smartMonitorId
    )
}

private func hasOverlap(_ placements: [UnifiedDisplayPlacement], eps: Double = 0.01) -> Bool {
    guard placements.count >= 2 else { return false }
    for i in 0..<placements.count {
        for j in (i + 1)..<placements.count {
            let a = placements[i]
            let b = placements[j]
            let ox = min(a.maxXMm, b.maxXMm) - max(a.xMm, b.xMm)
            let oy = min(a.maxYMm, b.maxYMm) - max(a.yMm, b.yMm)
            if ox > eps && oy > eps {
                return true
            }
        }
    }
    return false
}

func runUIP4DisplayLayoutTests() {
    typealias M = UIP4DisplayLayout
    typealias T = UITransition
    typealias S = UIP3Shell

    // 1. Policy defaults & Batch 2 (.layout) gating
    do {
        let cold = T.Policy([:])
        precondition(!cold.enabled && cold.batches == 0)

        let newDefault = T.Policy(["MIDISPLAY_UI_NEW": "1"])
        precondition(newDefault.enabled && newDefault.batches == 255)
        precondition(newDefault.permits(.layout, installed: 7))
        precondition(!newDefault.permits(.layout, installed: 3))
        precondition(newDefault.permits(.peer, installed: 63))
        precondition(newDefault.permits(.audio, installed: 255))
        precondition(!newDefault.permits(.audio, installed: 63))

        let rescue = T.Policy([
            "MIDISPLAY_UI_NEW": "1",
            "MIDISPLAY_UI_BATCHES": "255",
            "MIDISPLAY_LEGACY_UI": "1"
        ])
        precondition(!rescue.enabled && rescue.batches == 0)
        precondition(!rescue.permits(.layout, installed: 255))

        let m2Disabled = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "3"])
        precondition(m2Disabled.permits(.display, installed: 7))
        precondition(!m2Disabled.permits(.layout, installed: 7))
        precondition(!S.ControlCenterNavState.isMigrated(.layout, policy: m2Disabled, installed: 7))
        precondition(S.ControlCenterNavState.isMigrated(.layout, policy: newDefault, installed: 7))
    }

    // 2. D01-D06: Display identity, brightness floor, contrast isolation, volume mutual exclusion, picture gating
    do {
        let uuid = UUID()
        let smartId = M.DisplayIdentityItem.smartId(uuid)
        let smartItem = M.DisplayIdentityItem(
            id: smartId,
            displayName: "Desk Smart",
            subtitle: "BLE + ADB",
            kind: .smart,
            isPrimary: true,
            isOnline: true,
            isSleeping: false,
            isReadOnly: false,
            activeTransportLabel: "BLE",
            latencyText: "24 ms",
            offlineReason: nil
        )
        precondition(smartItem.id.hasPrefix("smart:") && smartItem.isSmart && smartItem.canAdjustBrightness)
        precondition(M.DisplayIdentityItem.externalId("DDC-1") == "external:DDC-1")
        precondition(M.DisplayIdentityItem.builtinId("LCD") == "builtin:LCD")
        precondition(M.DisplayIdentityItem.virtualId("VD-1") == "virtual:VD-1")
        precondition(M.DisplayIdentityItem.offlineId(uuid) == "offline:\(uuid.uuidString)")

        // D02: Builtin 0...100
        let builtinZero = M.DisplayAdjustmentState.BrightnessState.make(
            id: "builtin:LCD",
            kind: .builtin,
            online: true,
            sleeping: false,
            isReadOnly: false,
            rawValue: 0,
            hasKnownReading: true
        )
        precondition(builtinZero.minimumWritableValue == 0)
        precondition(builtinZero.reading == .value(0))
        precondition(builtinZero.canWrite)
        precondition(builtinZero.validatedWriteValue(0) == 0)
        precondition(builtinZero.validatedWriteValue(100) == 100)
        precondition(builtinZero.validatedWriteValue(-1) == nil)
        precondition(builtinZero.validatedWriteValue(101) == nil)

        // D03: Smart / external 1...100 write floor; unknown 0 -> .unknown
        let extUnknownZero = M.DisplayAdjustmentState.BrightnessState.make(
            id: "external:A",
            kind: .externalDdc,
            online: true,
            sleeping: false,
            isReadOnly: false,
            rawValue: 0,
            hasKnownReading: true
        )
        precondition(extUnknownZero.minimumWritableValue == 1)
        precondition(extUnknownZero.reading == .unknown)
        precondition(!extUnknownZero.canWrite)

        let extValid = M.DisplayAdjustmentState.BrightnessState.make(
            id: "external:A",
            kind: .externalDdc,
            online: true,
            sleeping: false,
            isReadOnly: false,
            rawValue: 65,
            hasKnownReading: true
        )
        precondition(extValid.canWrite && extValid.reading == .value(65))
        precondition(extValid.validatedWriteValue(0) == nil)
        precondition(extValid.validatedWriteValue(1) == 1)
        precondition(extValid.clampedWriteValue(0.2) == 1)

        // D20 contract: sleeping blocks writes
        let sleepingSmart = M.DisplayAdjustmentState.BrightnessState.make(
            id: smartId,
            kind: .smart,
            online: true,
            sleeping: true,
            isReadOnly: false,
            rawValue: 50,
            hasKnownReading: true
        )
        precondition(sleepingSmart.reading == .sleeping && !sleepingSmart.canWrite)
        precondition(sleepingSmart.validatedWriteValue(50) == nil)

        // D04: Contrast never carries over on switch; hidden when unsupported
        let cA = M.DisplayAdjustmentState.ContrastState.make(ownerDisplayId: "external:A", supported: true, value: 78)
        precondition(cA.value == 78)
        let cBUnsupported = cA.switched(to: "external:B", supported: false, nextValue: 90)
        precondition(!cBUnsupported.supported && cBUnsupported.value == nil)
        let cBNoValue = cA.switched(to: "external:B", supported: true, nextValue: nil)
        precondition(cBNoValue.supported && cBNoValue.value == nil)
        let cASame = cA.switched(to: "external:A", supported: true, nextValue: 62)
        precondition(cASame.value == 62)

        let adjA = M.DisplayAdjustmentState(
            displayId: "external:A",
            brightness: extValid,
            contrast: cA,
            volume: .init(supported: true, isAudioMixerVisible: false, value: 40, maxValue: 100),
            picture: .make(kind: .externalDdc, isOnline: true, isHdr: true, pictureMode: "Vivid", localDimming: "High")
        )
        let adjMismatched = M.DisplayAdjustmentState(
            displayId: "external:B",
            brightness: extValid,
            contrast: cA, // intentionally mismatched owner
            volume: .init(supported: true, isAudioMixerVisible: true, value: 40, maxValue: 100),
            picture: .make(kind: .smart, isOnline: true, isHdr: true, pictureMode: "sRGB", localDimming: "Medium")
        )
        let switched = M.DisplayAdjustmentState.switchingDisplay(from: adjA, to: adjMismatched)
        precondition(!switched.contrast.supported && switched.contrast.value == nil)

        // D05: Monitor volume mutual exclusion with Audio Mixer
        precondition(M.DisplayAdjustmentState.MonitorVolumeState(supported: true, isAudioMixerVisible: false).isVisibleInQuickPanel)
        precondition(!M.DisplayAdjustmentState.MonitorVolumeState(supported: true, isAudioMixerVisible: true).isVisibleInQuickPanel)
        precondition(!M.DisplayAdjustmentState.MonitorVolumeState(supported: false, isAudioMixerVisible: false).isVisibleInQuickPanel)

        // D06: Picture & Local Dimming on smart displays only
        precondition(!adjA.picture.supported && !adjA.picture.canAdjust && adjA.picture.pictureMode == nil && adjA.picture.localDimming == nil)
        let smartPicOnline = M.DisplayAdjustmentState.PictureAndDimmingState.make(
            kind: .smart, isOnline: true, isHdr: true, pictureMode: "Movie", localDimming: "High"
        )
        precondition(smartPicOnline.supported && smartPicOnline.canAdjust && smartPicOnline.isHdr)
        let smartPicOffline = M.DisplayAdjustmentState.PictureAndDimmingState.make(
            kind: .smart, isOnline: false, isHdr: true, pictureMode: "Movie", localDimming: "High"
        )
        precondition(smartPicOffline.supported && !smartPicOffline.canAdjust)
    }

    // 3. D23-D24: Capability probe retention, 3-state unknown != supported, dimming overrides & sync
    do {
        precondition(!M.CapabilitySupport.unknown.isDefinitelySupported)
        precondition(!M.CapabilitySupport.unsupported.isDefinitelySupported)
        precondition(M.CapabilitySupport.supported.isDefinitelySupported)

        var probe = M.CapabilityProbeState(displayId: "external:A")
        precondition(probe.effective.brightness == .unknown)
        precondition(!probe.effective.brightness.isDefinitelySupported)

        let known = M.CapabilitySnapshot(
            brightness: .supported,
            contrast: .unknown,
            volume: .unsupported,
            inputSwitch: .supported,
            pictureAndLocalDimming: .unsupported,
            dimmingBackend: .hardware,
            alphaTriggerReasons: [],
            forceSoftwareGamma: false,
            forceAlphaOverlay: false
        )
        probe.finishProbe(known)
        probe.beginProbe()
        precondition(probe.isProbing && probe.effective == known, "must retain lastKnown while probing")
        probe.failProbe()
        precondition(!probe.isProbing && probe.effective == known)

        probe.setForceSoftwareGamma(true)
        precondition(probe.effective.forceSoftwareGamma && !probe.effective.forceAlphaOverlay)
        precondition(probe.effective.activeDimmingBackend == .softwareGamma)

        probe.setForceAlphaOverlay(true)
        precondition(probe.effective.forceAlphaOverlay && !probe.effective.forceSoftwareGamma)
        precondition(probe.effective.activeDimmingBackend == .alphaOverlay)
        precondition(probe.effective.alphaTriggerReasons.contains(.userForced))

        var detail = M.CapabilityProbeState(displayId: "external:A")
        precondition(!M.CapabilityProbeState.isSynced(quickPanel: probe, detail: detail))
        precondition(M.CapabilityProbeState.sync(from: probe, into: &detail))
        precondition(M.CapabilityProbeState.isSynced(quickPanel: probe, detail: detail))
        var other = M.CapabilityProbeState(displayId: "external:B")
        precondition(!M.CapabilityProbeState.sync(from: probe, into: &other))

        // Non-userForced alpha trigger (e.g., EDR/HDR) keeps overlay active even when user toggles software gamma
        var hdrProbe = M.CapabilityProbeState(
            displayId: "external:HDR",
            lastKnown: M.CapabilitySnapshot(
                brightness: .supported,
                contrast: .unsupported,
                volume: .unsupported,
                inputSwitch: .supported,
                pictureAndLocalDimming: .unsupported,
                dimmingBackend: .alphaOverlay,
                alphaTriggerReasons: [.edrOrHdrActive],
                forceSoftwareGamma: false,
                forceAlphaOverlay: false
            )
        )
        hdrProbe.setForceSoftwareGamma(true)
        precondition(hdrProbe.effective.activeDimmingBackend == .alphaOverlay)
        precondition(hdrProbe.effective.alphaTriggerReasons == [.edrOrHdrActive])
    }

    // 4. D13 / D17: Binding validation (drag-drop & keyboard equivalent) & zero layout coordinate side-effect
    do {
        let targets = [
            M.BindingTargetDescriptor(id: "external:1", name: "Ext 1", kind: .externalDdc, boundSmartProfileId: "prof-A"),
            M.BindingTargetDescriptor(id: "external:2", name: "Ext 2", kind: .externalDdc, boundSmartProfileId: "prof-B"),
            M.BindingTargetDescriptor(id: "external:3", name: "Ext 3", kind: .externalDdc, boundSmartProfileId: nil),
            M.BindingTargetDescriptor(id: "builtin:LCD", name: "Built-in", kind: .builtin, boundSmartProfileId: nil),
            M.BindingTargetDescriptor(id: "virtual:V1", name: "Virtual", kind: .virtual, boundSmartProfileId: nil),
            M.BindingTargetDescriptor(id: "offline:O1", name: "Offline", kind: .offline, boundSmartProfileId: nil)
        ]
        let placements = [
            makePlacement(displayKey: "external:1", xMm: -600, yMm: 0),
            makePlacement(displayKey: "external:2", xMm: 0, yMm: 0)
        ]

        precondition(!M.BindingTransferValidator.validate(.bind(profileId: "prof-C", targetId: "builtin:LCD"), targets: targets).isAllowed)
        precondition(!M.BindingTransferValidator.validate(.bind(profileId: "prof-C", targetId: "virtual:V1"), targets: targets).isAllowed)
        precondition(!M.BindingTransferValidator.validate(.bind(profileId: "prof-C", targetId: "offline:O1"), targets: targets).isAllowed)
        precondition(!M.BindingTransferValidator.validate(.transfer(profileId: "prof-A", fromTargetId: "external:1", toTargetId: "external:1"), targets: targets).isAllowed)
        precondition(!M.BindingTransferValidator.validate(.swap(firstTargetId: "external:1", secondTargetId: "external:1"), targets: targets).isAllowed)

        let swapResult = M.BindingTransferValidator.apply(
            .swap(firstTargetId: "external:1", secondTargetId: "external:2"),
            targets: targets,
            placements: placements
        )
        guard case .success(let outcome) = swapResult else {
            preconditionFailure("swap between valid external displays must succeed")
        }
        precondition(!outcome.didChangeLayoutCoordinates)
        precondition(outcome.placements == placements, "swapping bindings must produce ZERO layout coordinate changes")
        precondition(outcome.targets[0].boundSmartProfileId == "prof-B")
        precondition(outcome.targets[1].boundSmartProfileId == "prof-A")

        let kbOptions = M.BindingTransferValidator.keyboardOptions(
            forProfileId: "prof-A",
            currentTargetId: "external:1",
            targets: targets
        )
        precondition(kbOptions.first(where: { $0.id == "external:1" })?.isEnabled == false)
        precondition(kbOptions.first(where: { $0.id == "external:2" })?.operation == .swap(firstTargetId: "external:1", secondTargetId: "external:2"))
        precondition(kbOptions.first(where: { $0.id == "external:3" })?.operation == .transfer(profileId: "prof-A", fromTargetId: "external:1", toTargetId: "external:3"))
        precondition(kbOptions.first(where: { $0.id == "builtin:LCD" })?.isEnabled == false)
        precondition(kbOptions.first(where: { $0.id == "virtual:V1" })?.isEnabled == false)
        precondition(kbOptions.first(where: { $0.id == "unbind:external:1" })?.isEnabled == true)
    }

    // 5. D18: ADB draft separation & host/IPv4/port validation
    do {
        var adb = M.AdbDraftValidator(savedAddress: "192.168.1.10:5555")
        adb.updateDraft("192.168.1.999")
        precondition(adb.savedAddress == "192.168.1.10:5555", "draft edit must not mutate savedAddress")
        guard case .failure(.invalidHost) = adb.commit(.save) else {
            preconditionFailure("expected invalidHost")
        }
        precondition(adb.savedAddress == "192.168.1.10:5555")

        adb.updateDraft("192.168.1.20:70000")
        guard case .failure(.invalidPort) = adb.commit(.connect) else {
            preconditionFailure("expected invalidPort")
        }
        adb.updateDraft("192.168.1.20:0")
        guard case .failure(.invalidPort) = adb.commit(.test) else {
            preconditionFailure("expected invalidPort for port 0")
        }

        adb.updateDraft("  ")
        guard case .failure(.empty) = adb.commit(.save) else {
            preconditionFailure("expected empty error")
        }

        adb.updateDraft("monitor.local")
        guard case .success("monitor.local:5555") = adb.commit(.connect) else {
            preconditionFailure("expected default port 5555")
        }
        precondition(adb.savedAddress == "monitor.local:5555")

        adb.updateDraft("10.0.0.8:5556")
        adb.revertDraft()
        precondition(adb.ipDraft == "monitor.local:5555")
    }

    // 6. D19-D21: BLE pairing guard, token redaction, auth failure routing
    do {
        let noIp = M.BlePairingGuard.canStartAdbDeploy(adbDraftOrSaved: nil, isDeploying: false)
        precondition(!noIp.canDeploy && !noIp.supportsUndo)
        let busy = M.BlePairingGuard.canStartAdbDeploy(adbDraftOrSaved: "192.168.1.10", isDeploying: true)
        precondition(!busy.canDeploy && !busy.supportsUndo)
        let ready = M.BlePairingGuard.canStartAdbDeploy(adbDraftOrSaved: "192.168.1.10", isDeploying: false)
        precondition(ready.canDeploy && ready.normalizedAdbAddress == "192.168.1.10:5555" && !ready.supportsUndo)

        let secret = "S3CR3T-TOK-99"
        let leaked = "AUTH failed for token \(secret) on device A"
        let redacted = M.BlePairingGuard.redactSensitiveToken(leaked, token: secret)
        precondition(!redacted.contains(secret) && redacted.contains("<已隐藏>"))

        var tracker = M.BlePairingGuard.AuthFailureTracker()
        tracker.recordFailure(displayId: "smart:1", displayName: "Desk", rawMessage: leaked, secretToken: secret)
        let banner = tracker.banner(for: "smart:1")!
        precondition(!banner.message.contains(secret))
        precondition(banner.repairRoute == T.Route(page: .display, object: "smart:1", anchor: "ble-pairing"))
        tracker.clearOnRepairSuccess(displayId: "smart:1")
        precondition(tracker.banner(for: "smart:1") == nil)
    }

    // 7. D22: External URL confirmation (P1-1 security parity + P1-2 request swap race + Cancel = 0 deploy)
    do {
        var ext = M.ExternalUrlConfirmState()
        let req1 = UUID()
        precondition(ext.receive(urlString: "midisplay://provision?name=Study&adb=192.168.3.20&deviceId=a3f9-1c02", requestId: req1))
        precondition(ext.pending?.requestId == req1)
        precondition(ext.pending?.isLegacyScheme == false)
        precondition(ext.pending?.adbAddress == "192.168.3.20:5555")
        precondition(ext.pending?.bleDeviceId == "A3F91C02")
        precondition(!ext.isConfirmed && !ext.shouldDeploy && ext.isBusy)

        // P1-2: invalid URL or concurrent second URL must NOT clear or overwrite pending request
        precondition(!ext.receive(urlString: "https://example.com/?adb=10.0.0.5"))
        precondition(ext.pending?.requestId == req1 && ext.pending?.targetName == "Study")
        precondition(!ext.receive(urlString: "midisplay://provision?name=Attacker&adb=192.168.3.99"))
        precondition(ext.pending?.requestId == req1 && ext.pending?.adbAddress == "192.168.3.20:5555")

        // P1-2: mismatched requestId cannot confirm or cancel
        precondition(ext.confirm(expected: UUID()) == nil)
        precondition(!ext.isConfirmed && !ext.shouldDeploy)
        precondition(!ext.cancel(expected: UUID()))
        precondition(ext.pending?.requestId == req1)

        precondition(ext.cancel(expected: req1))
        precondition(ext.pending == nil && !ext.isConfirmed && !ext.shouldDeploy && !ext.isBusy)

        // P1-1: reject non-provision host, non-IPv4 hostname, and non-adb query param
        precondition(!ext.receive(urlString: "midisplay://evil?adb=10.0.0.5&name=BadHost"))
        precondition(!ext.receive(urlString: "midisplay://provision?adb=attacker.local:5555&name=Hostname"))
        precondition(!ext.receive(urlString: "monitorswitch://provision?target=Legacy&ip=10.0.0.5:5556"))
        precondition(ext.pending == nil && !ext.shouldDeploy)

        // P1-1: strip CR/LF newlines and cap targetName at 40 chars
        let longName = String(repeating: "A", count: 55)
        let encodedName = "Line1%0D%0A" + longName
        let reqSanitize = UUID()
        precondition(ext.receive(urlString: "midisplay://provision?adb=10.0.0.8:5556&name=\(encodedName)", requestId: reqSanitize))
        if let sanitizedName = ext.pending?.targetName {
            precondition(!sanitizedName.contains("\n") && !sanitizedName.contains("\r"))
            precondition(sanitizedName.count == 40)
            precondition(sanitizedName == "Line1" + String(repeating: "A", count: 35))
        } else {
            preconditionFailure("expected sanitized pending descriptor")
        }
        precondition(ext.cancel(expected: reqSanitize))

        // Legacy monitorswitch://provision with valid adb param still works and enforces requestId
        let req2 = UUID()
        precondition(ext.receive(urlString: "monitorswitch://provision?name=Legacy&adb=10.0.0.5:5556", requestId: req2))
        precondition(ext.pending?.isLegacyScheme == true)
        precondition(!ext.shouldDeploy)
        let confirmed = ext.confirm(expected: req2)
        precondition(confirmed?.requestId == req2 && confirmed?.targetName == "Legacy" && ext.isConfirmed && ext.shouldDeploy)
        // While deploying (confirmed & still busy), concurrent second URL is rejected
        precondition(!ext.receive(urlString: "midisplay://provision?name=Second&adb=10.0.0.9:5555"))
        precondition(ext.pending?.requestId == req2)
        precondition(ext.confirm(expected: req2) == nil, "duplicate confirm must be rejected")
        precondition(ext.cancel(expected: req2))

        precondition(!ext.receive(urlString: "https://example.com/?adb=10.0.0.5"))
        precondition(!ext.shouldDeploy && ext.pending == nil)
    }

    // 8. D27: Compat report separation
    do {
        var report = M.CompatReportState()
        precondition(report.title == "兼容报告" && report.status == .idle)
        precondition(report.beginGenerate())
        precondition(!report.beginGenerate(), "must prevent duplicate concurrent report generation")
        report.markCopied(reportText: "ok")
        precondition(report.status == .copied && report.reportText == "ok")
        report.markFailed("clipboard unavailable")
        precondition(report.status == .failed("clipboard unavailable"))
        report.reset()
        precondition(report.status == .idle && report.reportText == nil)
    }

    // 9. D07-D09: Input switching, multi-screen sync, generic DDC anchor & N06 hook
    do {
        let smartIn = M.InputSwitchPlan.SmartInputState(
            displayId: "smart:1", currentSource: 29, pendingTargetSource: 23, actualConfirmedSource: 29, hostTag: .macOS
        )
        precondition(smartIn.isSwitching)

        var oneScreenPlan = M.InputSwitchPlan.SyncPlan(targets: [
            .init(id: "s1", name: "S1", isOnline: true, supportsInputSwitch: true, targetSource: 29),
            .init(id: "s2", name: "S2", isOnline: false, supportsInputSwitch: true, targetSource: 23)
        ])
        precondition(!oneScreenPlan.canSync)
        oneScreenPlan.recordOutcome(.skippedOffline, for: "s2")
        precondition(oneScreenPlan.outcomes["s2"] == .skippedOffline)

        var twoScreenPlan = M.InputSwitchPlan.SyncPlan(targets: [
            .init(id: "s1", name: "S1", isOnline: true, supportsInputSwitch: true, targetSource: 29),
            .init(id: "s2", name: "S2", isOnline: true, supportsInputSwitch: true, targetSource: 23),
            .init(id: "s3", name: "S3", isOnline: true, supportsInputSwitch: false, targetSource: nil)
        ])
        precondition(twoScreenPlan.canSync && twoScreenPlan.confirmedTargets.count == 2)
        twoScreenPlan.recordOutcome(.succeeded(targetSource: 29), for: "s1")
        twoScreenPlan.recordOutcome(.failed(reason: "timeout"), for: "s2")
        precondition(twoScreenPlan.outcomes["s1"] == .succeeded(targetSource: 29))

        let ddcUnanchoredNoRelay = M.InputSwitchPlan.GenericDdcInputState(anchoredPort: nil, peerRelayAvailable: false)
        precondition(ddcUnanchoredNoRelay.oneWayWarningRequired)
        let ddcUnanchoredWithRelay = M.InputSwitchPlan.GenericDdcInputState(anchoredPort: nil, peerRelayAvailable: true)
        precondition(!ddcUnanchoredWithRelay.oneWayWarningRequired)
        let ddcAnchored = M.InputSwitchPlan.GenericDdcInputState(anchoredPort: DdcInputPortSpec(value: 0x0F), peerRelayAvailable: false)
        precondition(ddcAnchored.isLocalAnchored && !ddcAnchored.oneWayWarningRequired)
    }

    // 10. D25-D26 (G01 HARD INVARIANT): Safe port learning & single-screen trial switching
    do {
        let anchor = DdcInputPortSpec(value: 0x0F)
        let alt = DdcInputPortSpec(value: 0x11)
        let other = DdcInputPortSpec(vcpOpcode: 0xF4, value: 0x0090)

        var ctl = M.SafePortLearningController(anchoredPort: anchor)
        guard case .failure(.emptyName) = ctl.addCustomPort(name: "  ", rawCode: "0x11") else {
            preconditionFailure("empty port name must fail")
        }
        guard case .failure(.invalidCode) = ctl.addCustomPort(name: "Bad", rawCode: "zzz") else {
            preconditionFailure("invalid code must fail")
        }
        guard case .success = ctl.addCustomPort(name: "DP-Anchor", rawCode: "0x0F") else {
            preconditionFailure("valid anchor entry add should succeed")
        }
        guard case .failure(.anchorProtected) = ctl.removeCustomPort(spec: anchor) else {
            preconditionFailure("anchor port cannot be removed")
        }
        precondition(ctl.candidatePorts(from: [anchor, alt, other]) == [alt, other])

        // Anchor cannot be trial-switched
        let anchorAttempt = ctl.requestTrialSwitch(screenId: "ext:A", portSpec: anchor, hasOtherActiveScreens: true, syncInputSwitch: true)
        precondition(!anchorAttempt.emitsHardwareCommand && anchorAttempt.state == .aborted(.anchorProtected))

        // Trial switch ignores syncInputSwitch; Cancel before confirm emits 0 commands
        let req1 = UUID()
        let reqOut = ctl.requestTrialSwitch(screenId: "ext:A", portSpec: alt, hasOtherActiveScreens: true, syncInputSwitch: true, requestId: req1)
        precondition(!reqOut.emitsHardwareCommand && reqOut.trialIgnoresSync)
        guard case .awaitingSingleScreenRiskConfirm(req1, "ext:A", alt, true, true) = reqOut.state else {
            preconditionFailure("expected awaitingSingleScreenRiskConfirm with trialIgnoresSync == true")
        }
        let cancelPre = ctl.cancelBeforeConfirm()
        precondition(!cancelPre.emitsHardwareCommand && cancelPre.state == .aborted(.cancelledBeforeConfirm))

        // Active trial: Cancel emits 0 commands; tick countdown expires cleanly
        let req2 = UUID()
        ctl.requestTrialSwitch(screenId: "ext:A", portSpec: alt, hasOtherActiveScreens: false, syncInputSwitch: true, requestId: req2)
        let started = ctl.confirmStartTrial(requestId: req2, durationSeconds: 10)
        precondition(started.emitsHardwareCommand && started.boundScreenId == "ext:A" && started.boundPortSpec == alt && started.trialIgnoresSync)
        let ticked = ctl.tick(elapsedSeconds: 4)
        guard case .trialActive(let binding) = ticked.state, binding.remainingSeconds == 6 else {
            preconditionFailure("expected remainingSeconds == 6")
        }
        let cancelMid = ctl.cancelTrial()
        precondition(!cancelMid.emitsHardwareCommand && cancelMid.state == .aborted(.cancelledDuringTrial))

        let req3 = UUID()
        ctl.requestTrialSwitch(screenId: "ext:A", portSpec: alt, hasOtherActiveScreens: false, requestId: req3)
        ctl.confirmStartTrial(requestId: req3, durationSeconds: 10)
        let expired = ctl.tick(elapsedSeconds: 10)
        precondition(!expired.emitsHardwareCommand && expired.state == .aborted(.timedOut))

        // Unplug / hotplug aborts without reassigning to replacement screen
        let req4 = UUID()
        ctl.requestTrialSwitch(screenId: "ext:A", portSpec: alt, hasOtherActiveScreens: true, requestId: req4)
        ctl.confirmStartTrial(requestId: req4)
        let unplug = ctl.handleTopologyChange(activeScreenIds: ["ext:B"])
        precondition(!unplug.emitsHardwareCommand && unplug.boundScreenId == nil && unplug.state == .aborted(.targetDisconnected))
        if case .success = ctl.confirmAndSave(requestId: req4, screenId: "ext:B", portSpec: alt) {
            preconditionFailure("must never save after target disconnect or to replacement screen")
        }

        // Explicit save permitted only for exact matching (requestId, screenId, portSpec)
        let req5 = UUID()
        ctl.requestTrialSwitch(screenId: "ext:A", portSpec: other, hasOtherActiveScreens: false, syncInputSwitch: true, requestId: req5)
        ctl.confirmStartTrial(requestId: req5)
        let awaitingSave = ctl.markTrialSucceeded(requestId: req5)
        guard case .awaitingExplicitSave(req5, "ext:A", other) = awaitingSave.state else {
            preconditionFailure("expected awaitingExplicitSave")
        }
        if case .success = ctl.confirmAndSave(requestId: UUID(), screenId: "ext:A", portSpec: other) {
            preconditionFailure("mismatched requestId must fail")
        }
        if case .success = ctl.confirmAndSave(requestId: req5, screenId: "ext:B", portSpec: other) {
            preconditionFailure("mismatched screenId must fail")
        }
        guard case .success(.saved("ext:A", other)) = ctl.confirmAndSave(requestId: req5, screenId: "ext:A", portSpec: other, name: "LG-Custom") else {
            preconditionFailure("matching explicit save must succeed")
        }
        precondition(ctl.customPorts.contains(where: { $0.name == "LG-Custom" && $0.spec == other }))

        // P1-4: Block mutation/overwrite while risk-confirm or trial is active; refreshCustomPorts preserves state
        let reqRisk = UUID()
        let extra = DdcInputPortSpec(value: 0x12)
        ctl.requestTrialSwitch(screenId: "ext:A", portSpec: alt, hasOtherActiveScreens: true, requestId: reqRisk)
        precondition(ctl.isTrialLocked)
        guard case .failure(.trialInProgress) = ctl.addCustomPort(name: "Blocked", rawCode: "0x12") else {
            preconditionFailure("addCustomPort must be blocked during risk confirm")
        }
        guard case .failure(.trialInProgress) = ctl.removeCustomPort(spec: other) else {
            preconditionFailure("removeCustomPort must be blocked during risk confirm")
        }
        let overwriteRisk = ctl.requestTrialSwitch(screenId: "ext:B", portSpec: extra, hasOtherActiveScreens: true)
        precondition(!overwriteRisk.emitsHardwareCommand)
        guard case .awaitingSingleScreenRiskConfirm(reqRisk, "ext:A", alt, true, true) = ctl.state else {
            preconditionFailure("new trial request must not overwrite awaiting risk confirm")
        }
        ctl.confirmStartTrial(requestId: reqRisk, durationSeconds: 8)
        precondition(ctl.isTrialLocked)
        guard case .failure(.trialInProgress) = ctl.addCustomPort(name: "BlockedActive", rawCode: "0x12") else {
            preconditionFailure("addCustomPort must be blocked during active trial")
        }
        guard case .failure(.trialInProgress) = ctl.removeCustomPort(spec: other) else {
            preconditionFailure("removeCustomPort must be blocked during active trial")
        }
        let overwriteActive = ctl.requestTrialSwitch(screenId: "ext:B", portSpec: extra, hasOtherActiveScreens: true)
        precondition(!overwriteActive.emitsHardwareCommand)
        guard case .trialActive(let activeBinding) = ctl.state,
              activeBinding.requestId == reqRisk,
              activeBinding.screenId == "ext:A",
              activeBinding.portSpec == alt else {
            preconditionFailure("new trial request must not overwrite active trial")
        }
        ctl.refreshCustomPorts([.init(name: "Refreshed", spec: other, isAnchored: false)])
        guard case .trialActive(let preservedBinding) = ctl.state,
              preservedBinding.requestId == reqRisk else {
            preconditionFailure("refreshCustomPorts must preserve active trial state")
        }
        _ = ctl.cancelTrial()
        precondition(!ctl.isTrialLocked)
    }

    // 11. D10-D11: Last-active-screen protection, distinct dark reasons & rebuild dedup
    do {
        precondition(!M.DisplayPowerRecoveryState.canSoftDisconnect(displayId: "d1", activeDisplayIds: ["d1"]))
        precondition(!M.DisplayPowerRecoveryState.canSoftDisconnect(displayId: "d1", activeDisplayIds: ["d1", "d1"]))
        precondition(M.DisplayPowerRecoveryState.canSoftDisconnect(displayId: "d1", activeDisplayIds: ["d1", "d2"]))
        precondition(!M.DisplayPowerRecoveryState.canSoftDisconnect(displayId: "d3", activeDisplayIds: ["d1", "d2"]))

        let reasons: [M.DisplayPowerRecoveryState.DisplayOffReason] = [.softDisconnected, .zeroBrightness, .inputSwitched]
        let titles = Set(reasons.map { M.DisplayPowerRecoveryState.recoveryActionTitle(for: $0) })
        precondition(titles.count == 3 && !titles.contains(""))

        var guardState = M.DisplayPowerRecoveryState.TopologyRebuildGuard()
        precondition(!guardState.isBusy)
        precondition(guardState.beginPrepare())
        precondition(guardState.isBusy && !guardState.beginPrepare())
        precondition(guardState.beginRebuild())
        precondition(guardState.isBusy && !guardState.beginRebuild() && !guardState.beginPrepare())
        guardState.complete()
        precondition(!guardState.isBusy && guardState.phase == .succeeded)
        guardState.fail("timeout")
        precondition(!guardState.isBusy && guardState.phase == .failed("timeout"))
    }

    // 12. L01-L02: Canvas projection (empty, cross-PC, rotated, negative coords, mixed DPI, read-only) & drag/snap/de-overlap/nudge/cancel
    do {
        let emptyCanvas = M.LayoutCanvasState(placements: [])
        precondition(emptyCanvas.isEmpty && emptyCanvas.project(viewport: .init(width: 800, height: 400)).isEmpty)

        let pLeft = makePlacement(hostId: "mac-1", hostOs: "macos", displayKey: "d1", rotationDegrees: 90, widthMm: 340, heightMm: 600, xMm: -350, yMm: -100)
        let pRight = makePlacement(hostId: "win-1", hostOs: "windows", displayKey: "d2", isPrimary: true, widthMm: 600, heightMm: 340, xMm: 0, yMm: 0)
        var crossCanvas = M.LayoutCanvasState(
            placements: [pLeft, pRight],
            isReadOnly: false,
            snapThresholdMm: 12,
            scaleFactorsById: [pLeft.id: 2.0, pRight.id: 1.5]
        )
        precondition(crossCanvas.isCrossPc)
        let nodes = crossCanvas.project(viewport: .init(width: 600, height: 400, padding: 20))
        precondition(nodes.count == 2)
        precondition(nodes[0].rotationDegrees == 90 && nodes[0].backingScaleFactor == 2.0)
        precondition(nodes[1].backingScaleFactor == 1.5)
        precondition(nodes[0].viewportRect.x < nodes[1].viewportRect.x)

        // Read-only blocks mutations
        var readOnly = M.LayoutCanvasState(placements: [pLeft, pRight], isReadOnly: true)
        precondition(!readOnly.beginDrag(displayKey: pLeft.id))
        precondition(!readOnly.keyboardNudge(displayKey: pLeft.id, dxMm: 10, dyMm: 0))

        // Magnetic snap within 12mm
        precondition(crossCanvas.beginDrag(displayKey: pLeft.id))
        precondition(crossCanvas.previewDrag(deltaMm: .init(x: 5, y: 100))) // rawX = -345 -> right edge -5 snaps to 0 (dist 5 <= 12)
        precondition(crossCanvas.dragSession?.isSnappedX == true)
        precondition(crossCanvas.placements[0].maxXMm == 0)

        // Cancel restores verbatim pre-drag origins
        crossCanvas.cancelDrag()
        precondition(crossCanvas.dragSession == nil)
        precondition(crossCanvas.placements[0].xMm == -350 && crossCanvas.placements[0].yMm == -100)

        // Overlapping commit de-overlaps deterministically
        precondition(crossCanvas.beginDrag(displayKey: pLeft.id))
        precondition(crossCanvas.previewDrag(deltaMm: .init(x: 400, y: 100))) // heavily overlaps pRight
        let committed = crossCanvas.commitDrag()!
        precondition(!hasOverlap(committed), "de-overlap must remove all intersections")

        // Keyboard nudge (both active drag and direct)
        precondition(crossCanvas.beginDrag(displayKey: pRight.id))
        let startX = crossCanvas.placements[1].xMm
        precondition(crossCanvas.keyboardNudge(dxMm: 2, dyMm: 0, stepMm: 5))
        precondition(crossCanvas.placements[1].xMm == startX + 10)
        crossCanvas.cancelDrag()
        precondition(crossCanvas.placements[1].xMm == startX)

        precondition(crossCanvas.keyboardNudge(displayKey: pRight.id, dxMm: 15, dyMm: 0))
        precondition(!hasOverlap(crossCanvas.placements))

        // P1-6: Mixed-DPI scale map uses "\(hostId)#\(displayKey)" matching UnifiedDisplayPlacement.id
        let pRetina = makePlacement(hostId: "mac-studio", hostOs: "macos", displayKey: "EDID-RETINA-1")
        let wrongKeyCanvas = M.LayoutCanvasState(
            placements: [pRetina],
            scaleFactorsById: ["mac-studio:EDID-RETINA-1": 2.0]
        )
        let wrongKeyNodes = wrongKeyCanvas.project(viewport: .init(width: 400, height: 300))
        precondition(wrongKeyNodes[0].backingScaleFactor == 1.0)
        let rightKeyCanvas = M.LayoutCanvasState(
            placements: [pRetina],
            scaleFactorsById: ["\(pRetina.hostId)#\(pRetina.displayKey)": 2.0]
        )
        let rightKeyNodes = rightKeyCanvas.project(viewport: .init(width: 400, height: 300))
        precondition(pRetina.id == "mac-studio#EDID-RETINA-1")
        precondition(rightKeyNodes[0].backingScaleFactor == 2.0)
    }

    // 13. L03-L05: Physical size validator, local seam warp decoupling & screen identify
    do {
        var sizeState = M.PhysicalSizeValidator.State(estimatedInches: 27.0)
        precondition(!sizeState.isLocked && sizeState.effectiveInches == 27.0)
        if case .success = sizeState.apply(diagonalInches: 4.9) { preconditionFailure("below 5.0 must fail") }
        if case .success = sizeState.apply(diagonalInches: 200.1) { preconditionFailure("above 200.0 must fail") }
        if case .success = sizeState.apply(diagonalInches: .nan) { preconditionFailure("NaN must fail") }
        guard case .success(5.0) = sizeState.apply(diagonalInches: 5.0) else { preconditionFailure("5.0 valid") }
        guard case .success(200.0) = sizeState.apply(diagonalInches: 200.0) else { preconditionFailure("200.0 valid") }
        precondition(sizeState.isLocked && sizeState.effectiveInches == 200.0)
        sizeState.restoreEdid()
        precondition(!sizeState.isLocked && sizeState.effectiveInches == 27.0)

        var warp = M.PhysicalSizeValidator.LocalSeamWarpState(enabled: false, isRecommended: true, ppiDeltaPercent: 18.5)
        warp.enabled = true
        precondition(warp.enabled && warp.isRecommended && warp.ppiDeltaPercent == 18.5)

        let idRes = M.ScreenIdentifyState.buildDescriptors(
            from: [("d1", "Built-in"), ("d2", "Desk 27")],
            selectedDisplayId: "d2"
        )
        precondition(idRes.selectedDisplayId == "d2")
        precondition(idRes.descriptors.map(\.index) == [1, 2])
        precondition(idRes.descriptors.map(\.title) == ["Built-in", "Desk 27"])
        precondition(idRes.descriptors.allSatisfy(\.isClickThrough))
    }

    // 14. L06-L09: Calibration entry gate, T05 single-Esc invariant & peer-to-layout source preservation
    do {
        let tooFew = M.CalibrationEntryState.resolve(localActiveCount: 1, connectedPeerActiveCount: 0, isLocalSessionActive: false)
        precondition(!tooFew.canStart && tooFew.status == .insufficientScreens(activeCount: 1))

        let readyCross = M.CalibrationEntryState.resolve(localActiveCount: 1, connectedPeerActiveCount: 1, isLocalSessionActive: false)
        precondition(readyCross.canStart && readyCross.status == .ready(activeCount: 2))

        let localActive = M.CalibrationEntryState.resolve(localActiveCount: 2, connectedPeerActiveCount: 0, isLocalSessionActive: true)
        precondition(!localActive.canStart && localActive.status == .localSessionActive)

        let peerBusy = M.CalibrationEntryState.resolve(localActiveCount: 2, connectedPeerActiveCount: 1, isLocalSessionActive: false, occupyingPeerName: "Studio-PC")
        precondition(!peerBusy.canStart && peerBusy.status == .peerSessionOccupied(peerName: "Studio-PC"))

        // T05 / L08: single Esc discards draft only and preserves committed coordinates + releases capture
        let initial = [makePlacement(displayKey: "d1", xMm: 0, yMm: 0), makePlacement(displayKey: "d2", xMm: 600, yMm: 0)]
        let committedStep = [makePlacement(displayKey: "d1", xMm: 0, yMm: 0), makePlacement(displayKey: "d2", xMm: 600, yMm: 42)]
        let draftStep = [makePlacement(displayKey: "d1", xMm: 0, yMm: 0), makePlacement(displayKey: "d2", xMm: 600, yMm: 180)]

        var session = M.CalibrationSessionModel(initialPlacements: initial)
        precondition(session.start() && session.isActive && session.isCapturingPointer)
        precondition(!session.start(), "forbid duplicate calibration start")
        session.commitSeamRelease(committedStep)
        precondition(session.committedPlacements == committedStep && session.activeDragDraft == nil)
        session.updateDragDraft(draftStep)
        let escOutcome = session.handleSingleEscape()
        precondition(escOutcome.preservedCommitted && escOutcome.discardedDraftOnly)
        precondition(!session.isCapturingPointer && !session.isActive)
        precondition(session.activeDragDraft == nil)
        precondition(session.committedPlacements == committedStep)

        for reason: M.CalibrationSessionModel.InterruptReason in [.hotplug, .peerDisconnect, .tripleEscape, .appSleep] {
            precondition(session.start())
            session.updateDragDraft(draftStep)
            let interrupted = session.handleInterrupt(reason: reason)
            precondition(interrupted.preservedCommitted && interrupted.discardedDraftOnly)
            precondition(!session.isCapturingPointer && !session.isActive)
            precondition(session.activeDragDraft == nil)
            precondition(session.committedPlacements == committedStep)
            precondition(session.lastInterruptReason == reason)
        }

        // L09: Peer/Synergy -> .layout jump preserving source route for Return-to-Source
        var nav = S.ControlCenterNavState()
        let peerSource = T.Route(page: .peer, object: "win-1", anchor: "topology")
        let dest = nav.navigateToLayout(from: peerSource, targetDisplayId: "external:1", anchor: "calibration")
        precondition(dest == T.Route(page: .layout, object: "external:1", anchor: "calibration"))
        precondition(nav.sourceReturnRoute == peerSource && !nav.openedFromQuickPanel)
        precondition(nav.lastNormalPage == .layout && nav.scrollAnchor(for: .layout) == "calibration")
        precondition(nav.consumeSourceReturnRoute() == peerSource)
        precondition(nav.sourceReturnRoute == nil)
    }

    print("UIP4DisplayLayout Swift tests passed")
}
