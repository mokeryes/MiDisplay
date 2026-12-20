import Foundation

func runUIP4LinkKvmTransferTests() {
    typealias M = UIP4LinkKvmTransfer

    // 1. D14 PeerDirectoryModel multi-node (2+ nodes) & activeAgentSession slot
    do {
        let session = M.ActiveAgentSessionSlot(
            sessionId: "sess-1",
            agentLabel: "Codex",
            stateLabel: "等待确认"
        )
        let emptySlot = M.ActiveAgentSessionSlot(
            sessionId: "  ",
            agentLabel: " ",
            stateLabel: ""
        )
        precondition(session.shouldRender)
        precondition(!emptySlot.shouldRender)

        let peerActive = M.PeerSummary(
            hostId: "host-a",
            hostName: "Studio-Win",
            os: "Windows 11",
            state: .connected,
            activeIp: "192.168.1.20",
            localTransportLabel: "Ethernet",
            remoteTransportLabel: "Ethernet",
            rttMs: 4,
            isWired: true,
            isLinkLocal: false,
            mousePollingRateHz: 1000,
            isHighLatencyWarning: M.PeerSummary.isHighLatency(rttMs: 4),
            activeAgentSession: session
        )
        let peerActiveDupHistory = M.PeerSummary(
            hostId: "host-a",
            hostName: "Studio-Win",
            os: "Windows 11",
            state: .trustedHistory,
            activeIp: "192.168.1.20"
        )
        let peerHistory = M.PeerSummary(
            hostId: "host-b",
            hostName: "MacMini-Lab",
            os: "macOS 15",
            state: .trustedHistory,
            activeIp: "192.168.1.33",
            mousePollingRateHz: 500,
            isHighLatencyWarning: M.PeerSummary.isHighLatency(rttMs: 95),
            activeAgentSession: nil
        )
        let peerDiscovered = M.PeerSummary(
            hostId: "host-c",
            hostName: "Laptop-Air",
            os: "macOS 15",
            state: .discovered,
            activeIp: "fe80::1%en0",
            isLinkLocal: true,
            mousePollingRateHz: 250,
            activeAgentSession: emptySlot
        )

        let dir = M.PeerDirectoryModel(
            peers: [peerActive, peerActiveDupHistory, peerHistory, peerDiscovered],
            activeHostId: "host-a"
        )
        precondition(dir.peers.count == 4)
        precondition(dir.activePeer?.id == "host-a")
        precondition(dir.activePeer?.mousePollingRateLabel == "1000 Hz")
        precondition(dir.activePeer?.isHighLatencyWarning == false)
        precondition(dir.activePeer?.shouldRenderActiveAgentSession == true)
        precondition(dir.activePeer?.activeAgentSession?.agentLabel == "Codex")
        precondition(dir.activePeer?.activeAgentSession?.stateLabel == "等待确认")

        // trustedHistoryPeers must strictly exclude activeHostId ("host-a")
        precondition(dir.trustedHistoryPeers.map(\.id) == ["host-b"])
        precondition(dir.trustedHistoryPeers[0].activeAgentSession == nil)
        precondition(dir.trustedHistoryPeers[0].shouldRenderActiveAgentSession == false)
        precondition(dir.trustedHistoryPeers[0].isHighLatencyWarning == true)
        precondition(dir.trustedHistoryPeers[0].mousePollingRateLabel == "500 Hz")

        precondition(dir.discoveredPeers.map(\.id) == ["host-c"])
        precondition(dir.discoveredPeers[0].shouldRenderActiveAgentSession == false)
        precondition(dir.discoveredPeers[0].mousePollingRateLabel == "250 Hz")

        let singleDir = M.PeerDirectoryModel.singleActive(
            peerActive,
            trustedHistory: [peerActiveDupHistory, peerHistory],
            discovered: [peerActive, peerDiscovered]
        )
        precondition(singleDir.peers.map(\.id) == ["host-a", "host-b", "host-c"])
        precondition(singleDir.activePeer?.id == "host-a")
        precondition(singleDir.trustedHistoryPeers.map(\.id) == ["host-b"])
        precondition(singleDir.discoveredPeers.map(\.id) == ["host-c"])
    }

    // 2. N01 ManualConnectValidator & ManualConnectDraft
    do {
        // Valid IPv4 / IPv4:port
        precondition(M.ManualConnectValidator.validate("192.168.1.10") == .valid(normalized: "192.168.1.10"))
        precondition(M.ManualConnectValidator.validate(" 10.0.0.5:4888 ") == .valid(normalized: "10.0.0.5:4888"))
        precondition(M.ManualConnectValidator.validate("0.0.0.0:1") == .valid(normalized: "0.0.0.0:1"))
        precondition(M.ManualConnectValidator.validate("255.255.255.255:65535") == .valid(normalized: "255.255.255.255:65535"))

        // Valid IPv6 / [IPv6]:port / %scope
        precondition(M.ManualConnectValidator.validate("::1") == .valid(normalized: "::1"))
        precondition(M.ManualConnectValidator.validate("::") == .valid(normalized: "::"))
        precondition(M.ManualConnectValidator.validate("2001:DB8::1") == .valid(normalized: "2001:db8::1"))
        precondition(M.ManualConnectValidator.validate("fe80::1%en0") == .valid(normalized: "fe80::1%en0"))
        precondition(M.ManualConnectValidator.validate("[fe80::1%en0]:5566") == .valid(normalized: "[fe80::1%en0]:5566"))
        precondition(M.ManualConnectValidator.validate("[2001:DB8::1]:8080") == .valid(normalized: "[2001:db8::1]:8080"))
        precondition(M.ManualConnectValidator.validate("[::1]") == .valid(normalized: "[::1]"))
        precondition(M.ManualConnectValidator.validate("::ffff:192.168.1.10") == .valid(normalized: "::ffff:192.168.1.10"))
        precondition(M.ManualConnectValidator.validate("2001:0db8:0000:0000:0000:ff00:0042:8329") == .valid(normalized: "2001:0db8:0000:0000:0000:ff00:0042:8329"))

        // Empty
        precondition(M.ManualConnectValidator.validate("") == .empty)
        precondition(M.ManualConnectValidator.validate("   \n\t ") == .empty)

        // Invalid formats
        let invalidInputs = [
            "192.168.1",
            "192.168.1.1.1",
            "256.1.1.1",
            "192.168.01.1",
            "192.168.1.1:0",
            "192.168.1.1:65536",
            "192.168.1.1:abc",
            "192.168.1.1:",
            "192.168.1.1 5555",
            "192.168.1.1;reboot",
            "not-an-ip",
            "[::1",
            "[::1]8080",
            "[::1]:0",
            "[::1]:70000",
            "2001:db8:::1",
            "1::2::3",
            "1:2:3:4:5:6:7:8:9",
            "1:2:3:4:5:6:7::8",
            "gggg::1",
            "fe80::1%",
            "fe80::1%en0%en1",
            "fe80::1%bad scope"
        ]
        for input in invalidInputs {
            if case .invalidFormat = M.ManualConnectValidator.validate(input) {
                continue
            }
            preconditionFailure("Expected invalidFormat for input: \(input)")
        }

        // Draft explicit submit contract
        var draft = M.ManualConnectDraft()
        draft.updateText("192.168.1.50:5555")
        precondition(draft.submittedTarget == nil, "editing draft must not auto-commit")
        precondition(draft.lastValidation == nil)
        let ok = draft.submit()
        precondition(ok == .valid(normalized: "192.168.1.50:5555"))
        precondition(draft.submittedTarget == "192.168.1.50:5555")

        draft.updateText("999.0.0.1")
        precondition(draft.submittedTarget == "192.168.1.50:5555", "invalid edit must preserve previous submittedTarget")
        if case .invalidFormat = draft.submit() {} else {
            preconditionFailure("Expected invalidFormat on invalid submit")
        }
        precondition(draft.submittedTarget == "192.168.1.50:5555")
        draft.reset()
        precondition(draft.text == "192.168.1.50:5555")
        precondition(draft.lastValidation == nil)

        // DiscoveryStatus equatable check
        let statuses: [M.DiscoveryStatus] = [
            .idle,
            .scanning,
            .emptyResult,
            .found(count: 2),
            .connecting(target: "192.168.1.50:5555"),
            .blocked(reason: "本地网络未授权")
        ]
        precondition(statuses.count == 6)

        // P4B-MAC-P1-04: extractHostAndPort strips IPv6 brackets, preserves %scope, parses optional port
        let pIpv4 = M.ManualConnectValidator.extractHostAndPort(from: "192.168.1.10")
        precondition(pIpv4.host == "192.168.1.10" && pIpv4.port == nil)

        let pIpv4Port = M.ManualConnectValidator.extractHostAndPort(from: "192.168.1.10:49528")
        precondition(pIpv4Port.host == "192.168.1.10" && pIpv4Port.port == 49528)

        let pIpv4CustomPort = M.ManualConnectValidator.extractHostAndPort(from: "10.0.0.5:4888")
        precondition(pIpv4CustomPort.host == "10.0.0.5" && pIpv4CustomPort.port == 4888)

        let pIpv6 = M.ManualConnectValidator.extractHostAndPort(from: "::1")
        precondition(pIpv6.host == "::1" && pIpv6.port == nil)

        let pBracketIpv6 = M.ManualConnectValidator.extractHostAndPort(from: "[::1]")
        precondition(pBracketIpv6.host == "::1" && pBracketIpv6.port == nil)

        let pScopedIpv6 = M.ManualConnectValidator.extractHostAndPort(from: "fe80::1%en0")
        precondition(pScopedIpv6.host == "fe80::1%en0" && pScopedIpv6.port == nil)

        let pBracketScopedIpv6 = M.ManualConnectValidator.extractHostAndPort(from: "[fe80::1%en0]")
        precondition(pBracketScopedIpv6.host == "fe80::1%en0" && pBracketScopedIpv6.port == nil)

        let pBracketScopedPort = M.ManualConnectValidator.extractHostAndPort(from: "[fe80::1%en0]:49528")
        precondition(pBracketScopedPort.host == "fe80::1%en0" && pBracketScopedPort.port == 49528)

        let pBracketCustomPort = M.ManualConnectValidator.extractHostAndPort(from: "[2001:db8::1]:8080")
        precondition(pBracketCustomPort.host == "2001:db8::1" && pBracketCustomPort.port == 8080)
    }

    // 3. N02 PendingTrustRequestModel expiry & dismiss invariants
    do {
        precondition(M.PendingTrustRequestModel.empty.evaluate(nowMs: 1000) == .none)
        precondition(!M.PendingTrustRequestModel.empty.canApprove(nowMs: 1000))

        let req = M.PendingTrustRequestModel(
            hostId: "win-1",
            hostName: "Office-PC",
            os: "Windows 11",
            ip: "192.168.1.99",
            receivedAtMs: 1000,
            expiresAtMs: 6000
        )
        precondition(req.evaluate(nowMs: 5999) == .pending)
        precondition(req.canApprove(nowMs: 5999))
        precondition(req.evaluate(nowMs: 6000) == .expired)
        precondition(!req.canApprove(nowMs: 6000))
        precondition(req.evaluate(nowMs: 9000) == .expired)
        precondition(!req.canApprove(nowMs: 9000))
        precondition(req.handleWindowOrPageDismiss() == .noAction)

        let noExpiry = M.PendingTrustRequestModel(
            hostId: "mac-2",
            hostName: "Studio-Mac",
            os: "macOS",
            ip: "192.168.1.101",
            receivedAtMs: 1000,
            expiresAtMs: nil
        )
        precondition(noExpiry.evaluate(nowMs: 999_999) == .pending)
        precondition(noExpiry.canApprove(nowMs: 999_999))
        precondition(noExpiry.handleWindowOrPageDismiss() == .noAction)
    }

    // 4. N03/N04 PeerDisconnectActionModel confirmation prompts
    do {
        let soft = M.PeerDisconnectActionModel.confirmationPrompt(
            for: .softDisconnectKeepingTrustSlot,
            targetHostId: "h1",
            targetHostName: "Desk-Win"
        )
        precondition(!soft.isDestructive)
        precondition(soft.title.contains("Desk-Win"))
        precondition(soft.message.contains("保留"))
        precondition(soft.message.contains("本地信任记录"))
        precondition(soft.message.contains("对端认可"))

        let unpair = M.PeerDisconnectActionModel.confirmationPrompt(
            for: .unpairClearingActiveTrust,
            targetHostId: "h1",
            targetHostName: "Desk-Win"
        )
        precondition(unpair.isDestructive)
        precondition(unpair.message.contains("自动重连"))

        let remove = M.PeerDisconnectActionModel.confirmationPrompt(
            for: .removeTrustedSlot,
            targetHostId: "h2",
            targetHostName: "Old-Laptop"
        )
        precondition(remove.isDestructive)
        precondition(remove.title.contains("Old-Laptop"))
        precondition(remove.message.contains("Old-Laptop"))
        precondition(remove.message.contains("重新"))

        let switchPrompt = M.PeerDisconnectActionModel.switchPeerPrompt(
            fromHostId: "h1",
            fromHostName: "Desk-Win",
            toHostId: "h2",
            toHostName: "MacMini-Lab",
            activeTransferCount: 2
        )
        precondition(switchPrompt.activeTransferCount == 2)
        precondition(switchPrompt.message.contains("2"))
        precondition(switchPrompt.message.contains("文件传输"))
        precondition(switchPrompt.message.contains("键鼠"))
    }

    // 5. N06/N07/N08 SharedDisplayOwnershipModel & MacLocalNetworkAccessState
    do {
        let peerItem = M.SharedDisplayOwnershipModel.makeRelayItem(
            id: "disp-1",
            displayName: "Mi Monitor",
            ownership: .peerOccupied(peerName: "Desk-Win"),
            relayAvailable: true
        )
        precondition(peerItem.yieldState == .peerOccupiedAutoYield)
        precondition(peerItem.yieldState.preservesLocalConfigOnReturn)
        precondition(peerItem.canPullBack)
        precondition(peerItem.physicalSwitchHint == nil)

        let noRelayItem = M.SharedDisplayOwnershipModel.makeRelayItem(
            id: "disp-1",
            displayName: "Mi Monitor",
            ownership: .relayUnavailable(reason: "对端离线"),
            relayAvailable: false
        )
        precondition(!noRelayItem.canPullBack)
        precondition(noRelayItem.physicalSwitchHint != nil)
        precondition(noRelayItem.yieldState == .activeLocal)

        let softOffYield = M.SharedDisplayOwnershipModel.resolveYieldState(
            ownership: .local,
            isManualSoftDisconnected: true,
            isBrightnessZero: false
        )
        let brightZeroYield = M.SharedDisplayOwnershipModel.resolveYieldState(
            ownership: .local,
            isManualSoftDisconnected: false,
            isBrightnessZero: true
        )
        precondition(softOffYield == .manualSoftDisconnect)
        precondition(brightZeroYield == .brightnessZero)
        precondition(peerItem.yieldState != softOffYield)
        precondition(softOffYield != brightZeroYield)
        precondition(brightZeroYield != .activeLocal)
        precondition(!softOffYield.preservesLocalConfigOnReturn)
        precondition(!brightZeroYield.preservesLocalConfigOnReturn)

        precondition(!M.SharedDisplayOwnershipModel.canPullBack(ownership: .local, relayAvailable: true))
        precondition(!M.SharedDisplayOwnershipModel.canPullBack(ownership: .pullingBack, relayAvailable: true))
        precondition(!M.SharedDisplayOwnershipModel.canPullBack(ownership: .peerOccupied(peerName: "Desk"), relayAvailable: false))

        precondition(!M.MacLocalNetworkAccessState.supportsWindowsFirewallConfig)
        precondition(M.MacLocalNetworkAccessState.denied.guidanceText.contains("本地网络"))
    }

    // 6. K01 KvmSessionMode five-state machine
    do {
        let noPeer = M.KvmSessionMode.resolve(peerConnected: false, kvmEnabled: true, isCrossingActive: true, isCursorLocked: true, isEmergencyReclaimed: true)
        let disabled = M.KvmSessionMode.resolve(peerConnected: true, kvmEnabled: false, isCrossingActive: true, isCursorLocked: false, isEmergencyReclaimed: false)
        let inactive = M.KvmSessionMode.resolve(peerConnected: true, kvmEnabled: true, isCrossingActive: false, isCursorLocked: false, isEmergencyReclaimed: false)
        let open = M.KvmSessionMode.resolve(peerConnected: true, kvmEnabled: true, isCrossingActive: true, isCursorLocked: false, isEmergencyReclaimed: false)
        let locked = M.KvmSessionMode.resolve(peerConnected: true, kvmEnabled: true, isCrossingActive: true, isCursorLocked: true, isEmergencyReclaimed: false)
        let reclaimed = M.KvmSessionMode.resolve(peerConnected: true, kvmEnabled: true, isCrossingActive: true, isCursorLocked: true, isEmergencyReclaimed: true)

        precondition(noPeer == .noPeer && !noPeer.canToggleLock && !noPeer.canResumeFromReclaim)
        precondition(disabled == .disabled && !disabled.canToggleLock && !disabled.canResumeFromReclaim)
        precondition(inactive == .disabled && !inactive.canToggleLock)
        precondition(open == .open && open.canToggleLock && !open.canResumeFromReclaim)
        precondition(locked == .lockedCurrentScreen && locked.canToggleLock && !locked.canResumeFromReclaim)
        precondition(reclaimed == .reclaimed && !reclaimed.canToggleLock && reclaimed.canResumeFromReclaim)

        for prev in [M.KvmSessionMode.open, .lockedCurrentScreen, .reclaimed, .disabled, .noPeer] {
            let next = M.KvmSessionMode.onPeerDisconnectedOrSwitched(previous: prev)
            precondition(next == .noPeer || next == .disabled)
            precondition(!next.canToggleLock)
        }
    }

    // 7. K02 KvmHotkeyValidator & KvmHotkeyRecorderMachine
    do {
        let def = M.KvmHotkeyDescriptor.defaultToggle
        precondition(def.keyCode == 40)
        precondition(def.displayLabel == "Control+Command+K")
        precondition(def.normalizedModifiers == (M.KvmHotkeyDescriptor.controlMask | M.KvmHotkeyDescriptor.commandMask))

        let existing: [(name: String, keyCode: UInt16, modifiers: UInt)] = [
            (name: "同步面板热键", keyCode: 35, modifiers: M.KvmHotkeyDescriptor.controlMask | M.KvmHotkeyDescriptor.commandMask)
        ]
        precondition(M.KvmHotkeyValidator.validate(def, existingBindings: existing) == .valid)

        // Bare Esc and bare key rejected
        if case .reservedSystemKey = M.KvmHotkeyValidator.validate(
            M.KvmHotkeyDescriptor(keyCode: 53, modifiersRawValue: 0, displayLabel: "Esc"),
            existingBindings: existing
        ) {} else {
            preconditionFailure("bare Esc must be rejected as reserved")
        }
        precondition(
            M.KvmHotkeyValidator.validate(
                M.KvmHotkeyDescriptor(keyCode: 40, modifiersRawValue: 0, displayLabel: "K"),
                existingBindings: existing
            ) == .missingModifier
        )
        // Reserved system shortcuts rejected
        for (kc, mods, label) in [
            (UInt16(12), M.KvmHotkeyDescriptor.commandMask, "Cmd+Q"),
            (UInt16(13), M.KvmHotkeyDescriptor.commandMask, "Cmd+W"),
            (UInt16(4), M.KvmHotkeyDescriptor.commandMask, "Cmd+H"),
            (UInt16(46), M.KvmHotkeyDescriptor.commandMask, "Cmd+M"),
            (UInt16(48), M.KvmHotkeyDescriptor.commandMask, "Cmd+Tab"),
            (UInt16(49), M.KvmHotkeyDescriptor.commandMask, "Cmd+Space")
        ] {
            if case .reservedSystemKey = M.KvmHotkeyValidator.validate(
                M.KvmHotkeyDescriptor(keyCode: kc, modifiersRawValue: mods, displayLabel: label),
                existingBindings: existing
            ) {} else {
                preconditionFailure("Expected reservedSystemKey for \(label)")
            }
        }
        // Conflict with existing S05 binding
        let conflictCandidate = M.KvmHotkeyDescriptor(
            keyCode: 35,
            modifiersRawValue: M.KvmHotkeyDescriptor.controlMask | M.KvmHotkeyDescriptor.commandMask,
            displayLabel: "Control+Command+P"
        )
        precondition(
            M.KvmHotkeyValidator.validate(conflictCandidate, existingBindings: existing)
                == .conflictWithExisting(conflictName: "同步面板热键")
        )

        // Recorder state machine
        let customOld = M.KvmHotkeyDescriptor(
            keyCode: 4,
            modifiersRawValue: M.KvmHotkeyDescriptor.controlMask | M.KvmHotkeyDescriptor.optionMask,
            displayLabel: "Control+Option+H"
        )
        let validNew = M.KvmHotkeyDescriptor(
            keyCode: 37,
            modifiersRawValue: M.KvmHotkeyDescriptor.controlMask | M.KvmHotkeyDescriptor.commandMask,
            displayLabel: "Control+Command+L"
        )
        var recorder = M.KvmHotkeyRecorderMachine(current: customOld)

        // P4B-MAC-P0-01: .idle state MUST reject commit and never overwrite current hotkey
        let idleCommit = recorder.commit(candidate: validNew, existingBindings: existing)
        precondition(idleCommit == .notRecording)
        precondition(recorder.state == .idle && recorder.current == customOld)

        recorder.beginRecording(current: customOld)
        precondition(recorder.handleEscape(isTripleEscReclaim: false) == .cancelledRecordingKeepPrevious)
        precondition(recorder.state == .idle && recorder.current == customOld)

        // Commit right after Esc cancel (back to .idle) MUST also be rejected
        precondition(recorder.commit(candidate: validNew, existingBindings: existing) == .notRecording)
        precondition(recorder.state == .idle && recorder.current == customOld)

        // Triple Esc must pass through even while recording
        recorder.beginRecording(current: customOld)
        precondition(recorder.handleEscape(isTripleEscReclaim: true) == .passthroughEmergencyReclaim)
        precondition(recorder.state == .idle && recorder.current == customOld)

        // Leave page cancels recording
        recorder.beginRecording(current: customOld)
        recorder.cancelOnPageLeave()
        precondition(recorder.state == .idle && recorder.current == customOld)

        // Invalid commit keeps previous & reports error
        recorder.beginRecording(current: customOld)
        let badRes = recorder.commit(candidate: conflictCandidate, existingBindings: existing)
        precondition(badRes == .conflictWithExisting(conflictName: "同步面板热键"))
        if case .error(_, let prev) = recorder.state {
            precondition(prev == customOld)
        } else {
            preconditionFailure("Expected error state on conflict commit")
        }
        precondition(recorder.current == customOld)

        // Valid commit from .error state updates current and returns to .idle
        precondition(recorder.commit(candidate: validNew, existingBindings: existing) == .valid)
        precondition(recorder.state == .idle && recorder.current == validNew)

        recorder.restoreDefault()
        precondition(recorder.current == .defaultToggle && recorder.state == .idle)
    }

    // 8. K04 KvmKeyMappingSpec (read-only)
    do {
        let macRows = M.KvmKeyMappingSpec.rows(for: .homogeneousMacToMac)
        precondition(macRows.count == 3 && macRows.allSatisfy(\.isReadOnly))

        let crossRows = M.KvmKeyMappingSpec.rows(for: .crossOsMacToWindows)
        precondition(crossRows.count == 3 && crossRows.allSatisfy(\.isReadOnly))
        precondition(crossRows.contains(where: { $0.localKey == "Option" && $0.remoteKey == "Win" }))
        precondition(crossRows.contains(where: { $0.localKey == "Command" && $0.remoteKey == "Alt" }))
        precondition(crossRows.contains(where: { $0.localKey == "Control" && $0.remoteKey == "Ctrl" }))

        let swappedRows = M.KvmKeyMappingSpec.rows(for: .crossOsMacToWindows, swapCommandAndOption: true)
        precondition(swappedRows.contains(where: { $0.localKey == "Option" && $0.remoteKey == "Alt" }))
        precondition(swappedRows.contains(where: { $0.localKey == "Command" && $0.remoteKey == "Win" }))

        let unknownRows = M.KvmKeyMappingSpec.rows(for: .unknown)
        precondition(!unknownRows.isEmpty && unknownRows.allSatisfy(\.isReadOnly))
    }

    // 9. K06 MacInputPermissionDiagnostic (recheck never re-prompts; .standby when unpaired)
    do {
        let denied = M.MacInputPermissionDiagnostic(isAccessibilityTrusted: false, isEventTapActive: false)
        precondition(denied.state == .denied && !denied.shouldPromptSystemDialogOnRecheck)

        let tapDown = denied.recheck(isAccessibilityTrusted: true, isEventTapActive: false)
        precondition(tapDown.state == .tapInactive && !tapDown.shouldPromptSystemDialogOnRecheck)

        let granted = tapDown.recheck(isAccessibilityTrusted: true, isEventTapActive: true)
        precondition(granted.state == .granted && !granted.shouldPromptSystemDialogOnRecheck)

        // P4B-MAC-P1-03: unpaired / non-calibrating trusted state reports .standby, NOT .tapInactive
        let standby = M.MacInputPermissionDiagnostic(
            isAccessibilityTrusted: true,
            isEventTapActive: false,
            isTapExpected: false
        )
        precondition(standby.state == .standby && !standby.shouldPromptSystemDialogOnRecheck)
        precondition(standby.recheck(isAccessibilityTrusted: true, isEventTapActive: false).state == .standby)
        precondition(standby.recheck(isAccessibilityTrusted: false, isEventTapActive: false).state == .denied)
        precondition(standby.recheck(isAccessibilityTrusted: true, isEventTapActive: true).state == .granted)
        precondition(standby.recheck(isAccessibilityTrusted: true, isEventTapActive: false, isTapExpected: true).state == .tapInactive)
    }

    // 10. K07 EmergencyReclaimGuard (800ms triple independent Esc, ignore auto-repeat)
    do {
        var guardState = M.EmergencyReclaimGuard()
        precondition(M.EmergencyReclaimGuard.windowMs == 800)
        precondition(M.EmergencyReclaimGuard.requiredPresses == 3)

        // Auto-repeat ignored and must not disturb window
        precondition(!guardState.recordEscapeKeyDown(timestampMs: 100, isAutoRepeat: false))
        precondition(!guardState.recordEscapeKeyDown(timestampMs: 150, isAutoRepeat: true))
        precondition(!guardState.recordEscapeKeyDown(timestampMs: 200, isAutoRepeat: true))
        precondition(guardState.bufferedPressCount == 1)
        precondition(!guardState.recordEscapeKeyDown(timestampMs: 400, isAutoRepeat: false))
        precondition(guardState.recordEscapeKeyDown(timestampMs: 900, isAutoRepeat: false)) // 900 - 100 == 800 (inclusive)
        precondition(guardState.bufferedPressCount == 0, "counter must reset after trigger")

        // Exceeding 800ms prunes old press
        precondition(!guardState.recordEscapeKeyDown(timestampMs: 1000, isAutoRepeat: false))
        precondition(!guardState.recordEscapeKeyDown(timestampMs: 1400, isAutoRepeat: false))
        precondition(!guardState.recordEscapeKeyDown(timestampMs: 1801, isAutoRepeat: false)) // 1000 pruned
        precondition(guardState.bufferedPressCount == 2)
        precondition(guardState.recordEscapeKeyDown(timestampMs: 2100, isAutoRepeat: false)) // 2100 - 1400 == 700

        // Integration check with hotkey recorder across recording -> 800ms tail window -> triple Esc reclaim
        var rec = M.KvmHotkeyRecorderMachine()
        rec.beginRecording()
        var reclaim = M.EmergencyReclaimGuard()
        let t1 = reclaim.recordEscapeKeyDown(timestampMs: 10, isAutoRepeat: false)
        precondition(!t1)
        precondition(rec.handleEscape(isTripleEscReclaim: t1) == .cancelledRecordingKeepPrevious)
        precondition(rec.state == .idle)
        // Auto-repeat in tail window must not trigger or break count
        precondition(!reclaim.recordEscapeKeyDown(timestampMs: 80, isAutoRepeat: true))
        let t2 = reclaim.recordEscapeKeyDown(timestampMs: 150, isAutoRepeat: false)
        precondition(!t2)
        precondition(rec.handleEscape(isTripleEscReclaim: t2) == .notRecording)
        let t3 = reclaim.recordEscapeKeyDown(timestampMs: 300, isAutoRepeat: false)
        precondition(t3)
        precondition(rec.handleEscape(isTripleEscReclaim: t3) == .passthroughEmergencyReclaim)
    }

    // 11. C01/C03/C04 ClipboardSharePolicyState & ArmedFileIndexModel
    do {
        let off = M.ClipboardSharePolicyState(isEnabled: false, peerConnected: true, peerName: "Desk-Win")
        let wait = M.ClipboardSharePolicyState(isEnabled: true, peerConnected: false, peerName: "Desk-Win")
        let ready = M.ClipboardSharePolicyState(isEnabled: true, peerConnected: true, peerName: "Desk-Win")
        precondition(off.controlsBothClipboardAndFiles && wait.controlsBothClipboardAndFiles && ready.controlsBothClipboardAndFiles)
        precondition(off.effectiveStateLabel != wait.effectiveStateLabel)
        precondition(wait.effectiveStateLabel != ready.effectiveStateLabel)
        precondition(ready.effectiveStateLabel.contains("Desk-Win"))

        precondition(!M.ArmedFileIndexModel.empty.shouldShowBanner)
        let invalidIndex = M.ArmedFileIndexModel(itemCount: 3, hasDirectories: false, knownBytes: 1024, headlineName: "a.txt", peerHostId: "h1", peerName: "Desk-Win", isValid: false)
        precondition(!invalidIndex.shouldShowBanner)

        var armed = M.ArmedFileIndexModel(itemCount: 2, hasDirectories: true, knownBytes: 4096, headlineName: "report.pdf", peerHostId: "h1", peerName: "Desk-Win", isValid: true)
        precondition(armed.shouldShowBanner)
        let effect = armed.clearIndex()
        precondition(effect == .indexOnlyNoTransferAffected)
        precondition(!armed.shouldShowBanner && armed.itemCount == 0)
    }

    // 12. F01-F08 PasteDirectoryModel, TransferTaskItem, TransferActionGuard & TransferQueueSummary
    do {
        var dir = M.PasteDirectoryModel(fullPath: "/Users/demo/Downloads", isWritable: true)
        precondition(dir.displayName == "Downloads")
        dir.applyPickedDirectory(nil) // cancelled picker preserves previous path
        precondition(dir.fullPath == "/Users/demo/Downloads" && dir.displayName == "Downloads")
        dir.applyPickedDirectory("   ")
        precondition(dir.fullPath == "/Users/demo/Downloads")
        dir.applyPickedDirectory("/Users/demo/Desktop/Inbox/")
        precondition(dir.fullPath == "/Users/demo/Desktop/Inbox" && dir.displayName == "Inbox")

        let verifying100 = M.TransferTaskItem(
            transferId: "t-verify",
            peerHostId: "host-a",
            hostGeneration: 1,
            direction: .receiving,
            phase: .verifying,
            percent: 100,
            bytesDone: 1000,
            totalBytes: 1000,
            headline: "archive.zip",
            destinationPath: "/Users/demo/Downloads",
            firstCompletedPath: "/Users/demo/Downloads/archive.zip"
        )
        // 100% bytes in .verifying MUST NOT allow reveal yet
        precondition(!verifying100.canRevealResult)
        precondition(!verifying100.canPause)
        precondition(!verifying100.canResume)
        precondition(verifying100.canCancel)
        precondition(!verifying100.canDismiss)

        let completedRecv = M.TransferTaskItem(
            transferId: "t-done-recv",
            peerHostId: "host-a",
            hostGeneration: 1,
            direction: .receiving,
            phase: .completed,
            percent: 100,
            bytesDone: 1000,
            totalBytes: 1000,
            headline: "archive.zip",
            destinationPath: "/Users/demo/Downloads",
            firstCompletedPath: "/Users/demo/Downloads/archive.zip"
        )
        precondition(completedRecv.canRevealResult && completedRecv.canDismiss)
        precondition(completedRecv.revealActionLabel == "在访达中显示")

        let completedSend = M.TransferTaskItem(
            transferId: "t-done-send",
            peerHostId: "host-a",
            hostGeneration: 1,
            direction: .sending,
            phase: .completed,
            percent: 100,
            bytesDone: 500,
            totalBytes: 500,
            headline: "notes.md",
            destinationPath: "/Users/demo/Desktop/notes.md"
        )
        precondition(completedSend.canRevealResult && completedSend.revealActionLabel == "查看源文件")

        let runningTask = M.TransferTaskItem(
            transferId: "t-run",
            peerHostId: "host-a",
            hostGeneration: 1,
            direction: .receiving,
            phase: .running,
            percent: 40,
            bytesDone: 400,
            totalBytes: 1000,
            headline: "movie.mp4",
            destinationPath: "/Users/demo/Downloads"
        )
        let pausedTask = M.TransferTaskItem(
            transferId: "t-pause",
            peerHostId: "host-a",
            hostGeneration: 1,
            direction: .sending,
            phase: .paused,
            percent: 25,
            bytesDone: 250,
            totalBytes: 1000,
            headline: "slides.pdf",
            destinationPath: "/Users/demo/Documents/slides.pdf"
        )
        let failedTask = M.TransferTaskItem(
            transferId: "t-fail",
            peerHostId: "host-a",
            hostGeneration: 1,
            direction: .receiving,
            phase: .failed,
            percent: 12,
            bytesDone: 120,
            totalBytes: 1000,
            headline: "disk.img",
            destinationPath: "/Users/demo/Downloads",
            failureKind: .insufficientSpace,
            errorMessage: "磁盘空间不足"
        )

        // Banner state: paused-only MUST NOT show active
        precondition(M.TransferQueueSummary(tasks: []).overallBannerState == .empty)
        precondition(M.TransferQueueSummary(tasks: [pausedTask]).overallBannerState == .pausedOnly(paused: 1))
        precondition(M.TransferQueueSummary(tasks: [runningTask, pausedTask, verifying100]).overallBannerState == .active(running: 2, paused: 1))
        precondition(M.TransferQueueSummary(tasks: [completedRecv, failedTask]).overallBannerState == .finished(completed: 1, failed: 1))

        // Capsule 3-row overflow & close invariant
        let queue = M.TransferQueueSummary(tasks: [runningTask, pausedTask, verifying100, completedRecv, failedTask])
        precondition(queue.runningCount == 1)
        precondition(queue.pausedCount == 1)
        precondition(queue.verifyingCount == 1)
        precondition(queue.completedCount == 1)
        precondition(queue.failedCount == 1)
        precondition(queue.capsuleVisibleTasks().map(\.id) == ["t-run", "t-pause", "t-verify"])
        precondition(queue.capsuleOverflowCount() == 2)
        precondition(queue.capsuleVisibleTasks(maxRows: 2).count == 2)
        precondition(queue.capsuleOverflowCount(maxRows: 2) == 3)
        precondition(!M.TransferQueueSummary.onCapsuleClosed())

        // TransferActionGuard: cross-host anti-mixup
        var actionGuard = M.TransferActionGuard(currentPeerHostId: "host-a", hostGeneration: 1)
        let tasks = [runningTask, pausedTask, verifying100, completedRecv, failedTask]

        // Same host & generation allowed
        precondition(actionGuard.validate(action: .pause, taskId: "t-run", expectedPeerHostId: "host-a", expectedGeneration: 1, in: tasks) == .allowed(taskId: "t-run"))
        precondition(actionGuard.validate(action: .resume, taskId: "t-pause", expectedPeerHostId: "host-a", expectedGeneration: 1, in: tasks) == .allowed(taskId: "t-pause"))
        precondition(actionGuard.validate(action: .cancel, taskId: "t-verify", expectedPeerHostId: "host-a", expectedGeneration: 1, in: tasks) == .allowed(taskId: "t-verify"))
        precondition(actionGuard.validate(action: .resume, taskId: "t-run", expectedPeerHostId: "host-a", expectedGeneration: 1, in: tasks) == .rejectedPhaseNotAllowed)
        precondition(actionGuard.validate(action: .reveal, taskId: "t-verify", expectedPeerHostId: "host-a", expectedGeneration: 1, in: tasks) == .rejectedPhaseNotAllowed)
        precondition(actionGuard.validate(action: .pause, taskId: "missing", expectedPeerHostId: "host-a", expectedGeneration: 1, in: tasks) == .rejectedTaskMissing)

        // Switching to host-b bumps generation and blocks old pause/resume/cancel immediately
        actionGuard.onActivePeerChanged(newHostId: "host-b")
        precondition(actionGuard.hostGeneration == 2 && actionGuard.currentPeerHostId == "host-b")
        precondition(actionGuard.validate(action: .pause, taskId: "t-run", expectedPeerHostId: "host-a", expectedGeneration: 1, in: tasks) == .rejectedHostChanged)
        precondition(actionGuard.validate(action: .resume, taskId: "t-pause", expectedPeerHostId: "host-a", expectedGeneration: 1, in: tasks) == .rejectedHostChanged)
        precondition(actionGuard.validate(action: .cancel, taskId: "t-verify", expectedPeerHostId: "host-a", expectedGeneration: 1, in: tasks) == .rejectedHostChanged)
        // Even if caller passes new host credentials against old task binding, still rejected
        precondition(actionGuard.validate(action: .pause, taskId: "t-run", expectedPeerHostId: "host-b", expectedGeneration: 2, in: tasks) == .rejectedHostChanged)
        // Local reveal & dismiss remain allowed for stable completed task ID
        precondition(actionGuard.validate(action: .reveal, taskId: "t-done-recv", expectedPeerHostId: "host-a", expectedGeneration: 1, in: tasks) == .allowed(taskId: "t-done-recv"))
        precondition(actionGuard.validate(action: .dismiss, taskId: "t-done-recv", expectedPeerHostId: "host-a", expectedGeneration: 1, in: tasks) == .allowed(taskId: "t-done-recv"))

        // Reconnecting back to host-a STILL bumps generation so stale gen-1 commands remain blocked
        actionGuard.onActivePeerChanged(newHostId: "host-a")
        precondition(actionGuard.hostGeneration == 3 && actionGuard.currentPeerHostId == "host-a")
        precondition(actionGuard.validate(action: .pause, taskId: "t-run", expectedPeerHostId: "host-a", expectedGeneration: 1, in: tasks) == .rejectedHostChanged)
        // Idempotent when same hostId reported again
        actionGuard.onActivePeerChanged(newHostId: "host-a")
        precondition(actionGuard.hostGeneration == 3)
    }

    print("UIP4LinkKvmTransfer Swift tests passed")
}
