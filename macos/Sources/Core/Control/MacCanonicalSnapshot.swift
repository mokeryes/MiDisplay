import Carbon.HIToolbox
import CoreGraphics
import Foundation

// MARK: - Frozen Canonical 16-Domain `state.snapshot` DTOs (1:1 with core-rs/crates/midisplay-control/src/snapshot.rs)

let macCanonicalSnapshotSchemaVersion: UInt32 = 1

struct MacUiClientInfo: Codable, Equatable, Sendable {
    var pid: UInt32
    var clientVersion: String
    var openWindows: [String]
    var activePage: String?

    enum CodingKeys: String, CodingKey {
        case pid
        case clientVersion = "client_version"
        case openWindows = "open_windows"
        case activePage = "active_page"
    }
}

struct MacUiStatusSnapshot: Codable, Equatable, Sendable {
    var connected: Bool = false
    var clients: [MacUiClientInfo] = []
    var openWindows: [String] = []
    var activePage: String? = nil

    enum CodingKeys: String, CodingKey {
        case connected
        case clients
        case openWindows = "open_windows"
        case activePage = "active_page"
    }
}

struct MacDisplayPortSnapshot: Codable, Equatable, Sendable {
    var code: UInt32
    var opcode: UInt8 = 0x60
    var label: String
    var host: String
    var active: Bool = false
    var detected: Bool = false
}

struct MacDisplayModeSnapshot: Codable, Equatable, Sendable {
    var id: String
    var width: UInt32
    var height: UInt32
    var pixelWidth: UInt32
    var pixelHeight: UInt32
    var hidpi: Bool
    var ratesHz: [UInt16]
    var active: Bool

    enum CodingKeys: String, CodingKey {
        case id
        case width
        case height
        case pixelWidth = "pixel_width"
        case pixelHeight = "pixel_height"
        case hidpi
        case ratesHz = "rates_hz"
        case active
    }
}

struct MacDisplayChoiceSnapshot: Codable, Equatable, Sendable {
    var id: String
    var label: String
    var opcode: UInt8? = nil
    var code: UInt16? = nil
    var anchoredLocal: Bool = false

    enum CodingKeys: String, CodingKey {
        case id
        case label
        case opcode
        case code
        case anchoredLocal = "anchored_local"
    }
}

struct MacDisplayDdcToolsSnapshot: Codable, Equatable, Sendable {
    var backend: String = "auto"
    var backendLabel: String = ""
    var capabilities: String = ""
    var manualDiagonalInches: Double? = nil
    var gammaForced: Bool = false
    var alphaForced: Bool = false
    var peerPullAvailable: Bool = false
    var customPorts: [MacDisplayChoiceSnapshot] = []
    var learnCandidates: [MacDisplayChoiceSnapshot] = []
    var feedback: String = ""

    enum CodingKeys: String, CodingKey {
        case backend
        case backendLabel = "backend_label"
        case capabilities
        case manualDiagonalInches = "manual_diagonal_inches"
        case gammaForced = "gamma_forced"
        case alphaForced = "alpha_forced"
        case peerPullAvailable = "peer_pull_available"
        case customPorts = "custom_ports"
        case learnCandidates = "learn_candidates"
        case feedback
    }
}

/// SECURITY (§4.3): NEVER carries plaintext BLE token — only `ble_paired` / `has_ble_token` booleans.
struct MacDisplaySmartToolsSnapshot: Codable, Equatable, Sendable {
    var adbEnabled: Bool = false
    var adbAddress: String = ""
    var adbScanning: Bool = false
    var adbAvailable: Bool = false
    var discoveredAddresses: [MacDisplayChoiceSnapshot] = []
    var bleEnabled: Bool = false
    var blePaired: Bool = false
    var hasBleToken: Bool = false
    var bleDeviceId: String = ""
    var bleSearching: Bool = false
    var bleRepairAvailable: Bool = false
    var discoveredBleDevices: [MacDisplayChoiceSnapshot] = []
    var busy: Bool = false
    var feedback: String = ""

    enum CodingKeys: String, CodingKey {
        case adbEnabled = "adb_enabled"
        case adbAddress = "adb_address"
        case adbScanning = "adb_scanning"
        case adbAvailable = "adb_available"
        case discoveredAddresses = "discovered_addresses"
        case bleEnabled = "ble_enabled"
        case blePaired = "ble_paired"
        case hasBleToken = "has_ble_token"
        case bleDeviceId = "ble_device_id"
        case bleSearching = "ble_searching"
        case bleRepairAvailable = "ble_repair_available"
        case discoveredBleDevices = "discovered_ble_devices"
        case busy
        case feedback
    }
}

struct MacDisplaySnapshot: Codable, Equatable, Sendable {
    var id: String
    var smartId: String? = nil
    var name: String
    var alias: String? = nil
    var kind: String
    var isBuiltin: Bool
    var isPhysical: Bool
    var isMain: Bool
    var isSmart: Bool
    var isDdc: Bool
    var isOnline: Bool
    var isConnected: Bool
    var isOff: Bool
    var canTurnOff: Bool
    var isSelected: Bool
    var isCursor: Bool
    var width: UInt32
    var height: UInt32
    var refreshRateHz: UInt32
    var mmW: UInt32
    var mmH: UInt32
    var channel: String
    var brightness: Int32? = nil
    var contrast: Int32? = nil
    var activeInputCode: UInt32? = nil
    var supportsInputSwitch: Bool
    var rotationDegrees: UInt16
    var canRotate: Bool
    var statusText: String
    var phaseText: String
    var pictureMode: String? = nil
    var hdr: Bool
    var dimmingLevel: String? = nil
    var probing: Bool
    var syncInput: Bool
    var multiDisplaySyncAvailable: Bool
    var canSwap: Bool
    var canRebuild: Bool
    var ports: [MacDisplayPortSnapshot]
    var modes: [MacDisplayModeSnapshot]
    var ddc: MacDisplayDdcToolsSnapshot? = nil
    var smart: MacDisplaySmartToolsSnapshot? = nil

    enum CodingKeys: String, CodingKey {
        case id
        case smartId = "smart_id"
        case name
        case alias
        case kind
        case isBuiltin = "is_builtin"
        case isPhysical = "is_physical"
        case isMain = "is_main"
        case isSmart = "is_smart"
        case isDdc = "is_ddc"
        case isOnline = "is_online"
        case isConnected = "is_connected"
        case isOff = "is_off"
        case canTurnOff = "can_turn_off"
        case isSelected = "is_selected"
        case isCursor = "is_cursor"
        case width
        case height
        case refreshRateHz = "refresh_rate_hz"
        case mmW = "mm_w"
        case mmH = "mm_h"
        case channel
        case brightness
        case contrast
        case activeInputCode = "active_input_code"
        case supportsInputSwitch = "supports_input_switch"
        case rotationDegrees = "rotation_degrees"
        case canRotate = "can_rotate"
        case statusText = "status_text"
        case phaseText = "phase_text"
        case pictureMode = "picture_mode"
        case hdr
        case dimmingLevel = "dimming_level"
        case probing
        case syncInput = "sync_input"
        case multiDisplaySyncAvailable = "multi_display_sync_available"
        case canSwap = "can_swap"
        case canRebuild = "can_rebuild"
        case ports
        case modes
        case ddc
        case smart
    }
}

struct MacHardwarePanelSnapshot: Codable, Equatable, Sendable {
    var id: String
    var name: String
    var inputCode: UInt32
    var online: Bool
    var ports: [UInt32]
    var rebuildPorts: [UInt32]

    enum CodingKeys: String, CodingKey {
        case id
        case name
        case inputCode = "input_code"
        case online
        case ports
        case rebuildPorts = "rebuild_ports"
    }
}

struct MacHardwareHandoffSnapshot: Codable, Equatable, Sendable {
    var panels: [MacHardwarePanelSnapshot] = []
    var busy: Bool = false
    var cancelId: String? = nil
    var status: String = ""
    var rebuildSupported: Bool = false
    var rebuildHint: String = ""

    enum CodingKeys: String, CodingKey {
        case panels
        case busy
        case cancelId = "cancel_id"
        case status
        case rebuildSupported = "rebuild_supported"
        case rebuildHint = "rebuild_hint"
    }
}

struct MacLayoutTileSnapshot: Codable, Equatable, Sendable {
    var id: String
    var name: String
    var hostId: String
    var hostIndex: UInt8
    var xMm: Int32
    var yMm: Int32
    var wMm: Int32
    var hMm: Int32

    enum CodingKeys: String, CodingKey {
        case id
        case name
        case hostId = "host_id"
        case hostIndex = "host_index"
        case xMm = "x_mm"
        case yMm = "y_mm"
        case wMm = "w_mm"
        case hMm = "h_mm"
    }
}

struct MacLayoutSnapshot: Codable, Equatable, Sendable {
    var tiles: [MacLayoutTileSnapshot] = []
    var localSeamWarp: Bool = true
    var seamWarpRecommended: Bool = false
    var calibrationActive: Bool = false
    var calibrationInitiator: Bool = false
    var calibrationAvailable: Bool = false
    var canUndo: Bool = false

    enum CodingKeys: String, CodingKey {
        case tiles
        case localSeamWarp = "local_seam_warp"
        case seamWarpRecommended = "seam_warp_recommended"
        case calibrationActive = "calibration_active"
        case calibrationInitiator = "calibration_initiator"
        case calibrationAvailable = "calibration_available"
        case canUndo = "can_undo"
    }
}

struct MacTopologyPortSnapshot: Codable, Equatable, Sendable {
    var id: String
    var label: String
    var kind: String
    var host: String
    var confirmed: Bool
    var active: Bool
    var detected: Bool
    var canActivate: Bool

    enum CodingKeys: String, CodingKey {
        case id
        case label
        case kind
        case host
        case confirmed
        case active
        case detected
        case canActivate = "can_activate"
    }
}

struct MacTopologyMonitorSnapshot: Codable, Equatable, Sendable {
    var id: String
    var displayId: String? = nil
    var name: String
    var pnp: String
    var week: UInt32
    var year: UInt32
    var mmW: UInt32
    var mmH: UInt32
    var pxW: UInt32
    var pxH: UInt32
    var hz: UInt32
    var portrait: Bool
    var builtin: Bool
    var merged: Bool
    var needsActiveChoice: Bool
    var suspectGroupId: String? = nil
    var suspectIsSplitPrompt: Bool = false
    var suspectHint: String = ""
    var off: Bool
    var offline: Bool
    var activeOnLocal: Bool
    var connectedLocally: Bool
    var hardwareSwitchKind: String
    var needsSmartPairing: Bool
    var remoteBrightness: Int32? = nil
    var desktopUm: [Int32]? = nil
    var ports: [MacTopologyPortSnapshot]

    enum CodingKeys: String, CodingKey {
        case id
        case displayId = "display_id"
        case name
        case pnp
        case week
        case year
        case mmW = "mm_w"
        case mmH = "mm_h"
        case pxW = "px_w"
        case pxH = "px_h"
        case hz
        case portrait
        case builtin
        case merged
        case needsActiveChoice = "needs_active_choice"
        case suspectGroupId = "suspect_group_id"
        case suspectIsSplitPrompt = "suspect_is_split_prompt"
        case suspectHint = "suspect_hint"
        case off
        case offline
        case activeOnLocal = "active_on_local"
        case connectedLocally = "connected_locally"
        case hardwareSwitchKind = "hardware_switch_kind"
        case needsSmartPairing = "needs_smart_pairing"
        case remoteBrightness = "remote_brightness"
        case desktopUm = "desktop_um"
        case ports
    }
}

struct MacTopologyHostSnapshot: Codable, Equatable, Sendable {
    var id: String
    var hostIndex: UInt8
    var name: String
    var local: Bool
    var online: Bool

    enum CodingKeys: String, CodingKey {
        case id
        case hostIndex = "host_index"
        case name
        case local
        case online
    }
}

struct MacCanonicalTopologySnapshot: Codable, Equatable, Sendable {
    var monitors: [MacTopologyMonitorSnapshot] = []
    var hosts: [MacTopologyHostSnapshot] = []
    var suspectCount: UInt32 = 0
    var undoMergeId: String? = nil

    enum CodingKeys: String, CodingKey {
        case monitors
        case hosts
        case suspectCount = "suspect_count"
        case undoMergeId = "undo_merge_id"
    }
}

struct MacPeerDeviceSnapshot: Codable, Equatable, Sendable {
    var id: String
    var deviceId: String? = nil
    var name: String
    var detail: String
    var platform: String
    var hostIndex: Int32
    var address: String? = nil
    var link: String = ""
    var connected: Bool = false
    var trusted: Bool = false
    var actions: [String] = []
    var permissionLabel: String? = nil
    var rttUs: Int32? = nil

    enum CodingKeys: String, CodingKey {
        case id
        case deviceId = "device_id"
        case name
        case detail
        case platform
        case hostIndex = "host_index"
        case address
        case link
        case connected
        case trusted
        case actions
        case permissionLabel = "permission_label"
        case rttUs = "rtt_us"
    }
}

struct MacPeerRelayDisplaySnapshot: Codable, Equatable, Sendable {
    var id: String
    var title: String
    var detail: String
    var actions: [String]
}

struct MacPeerSnapshot: Codable, Equatable, Sendable {
    var localHostId: String = ""
    var localHostName: String = ""
    var localPlatform: String = "macos"
    var scanning: Bool = false
    var status: String = ""
    var connected: Bool = false
    var active: [MacPeerDeviceSnapshot] = []
    var nearby: [MacPeerDeviceSnapshot] = []
    var trusted: [MacPeerDeviceSnapshot] = []
    var pendingRequests: [MacPeerDeviceSnapshot] = []
    var relayDisplays: [MacPeerRelayDisplaySnapshot] = []

    enum CodingKeys: String, CodingKey {
        case localHostId = "local_host_id"
        case localHostName = "local_host_name"
        case localPlatform = "local_platform"
        case scanning
        case status
        case connected
        case active
        case nearby
        case trusted
        case pendingRequests = "pending_requests"
        case relayDisplays = "relay_displays"
    }
}

struct MacCollaborationRowSnapshot: Codable, Equatable, Sendable {
    var id: String
    var title: String
    var detail: String
    var actions: [String] = []
    var permissionLabel: String? = nil
    var enabled: Bool? = nil

    enum CodingKeys: String, CodingKey {
        case id
        case title
        case detail
        case actions
        case permissionLabel = "permission_label"
        case enabled
    }
}

struct MacKvmSnapshot: Codable, Equatable, Sendable {
    var enabled: Bool = false
    var locked: Bool = false
    var switchFocusFollow: Bool = false
    var activeFocusHostId: String? = nil
    var toggleHotkey: String = ""
    var recordingHotkey: Bool = false
    var mouseSpeedPercent: UInt32? = nil
    var sourceMouseSpeedPercent: UInt32? = nil
    var serviceStatus: String = ""
    var permissionOk: Bool = false
    var permissionLabel: String? = nil
    var pollingHz: UInt32 = 0
    var backend: String = ""
    var rows: [MacCollaborationRowSnapshot] = []

    enum CodingKeys: String, CodingKey {
        case enabled
        case locked
        case switchFocusFollow = "switch_focus_follow"
        case activeFocusHostId = "active_focus_host_id"
        case toggleHotkey = "toggle_hotkey"
        case recordingHotkey = "recording_hotkey"
        case mouseSpeedPercent = "mouse_speed_percent"
        case sourceMouseSpeedPercent = "source_mouse_speed_percent"
        case serviceStatus = "service_status"
        case permissionOk = "permission_ok"
        case permissionLabel = "permission_label"
        case pollingHz = "polling_hz"
        case backend
        case rows
    }
}

struct MacClipboardArmedOfferSnapshot: Codable, Equatable, Sendable {
    var id: String
    var title: String
    var detail: String
    var kind: String
    var totalBytes: UInt64
    var itemCount: UInt32
    var timestampMs: UInt64
    var thumbnailJpegB64: String? = nil

    enum CodingKeys: String, CodingKey {
        case id
        case title
        case detail
        case kind
        case totalBytes = "total_bytes"
        case itemCount = "item_count"
        case timestampMs = "timestamp_ms"
        case thumbnailJpegB64 = "thumbnail_jpeg_b64"
    }
}

struct MacClipboardHistoryItemSnapshot: Codable, Equatable, Sendable {
    var id: String
    var title: String
    var detail: String
    var kind: String
    var sourceHost: String
    var timestampMs: UInt64
    var byteSize: UInt64
    var thumbnailJpegB64: String? = nil
    var actions: [String] = []

    enum CodingKeys: String, CodingKey {
        case id
        case title
        case detail
        case kind
        case sourceHost = "source_host"
        case timestampMs = "timestamp_ms"
        case byteSize = "byte_size"
        case thumbnailJpegB64 = "thumbnail_jpeg_b64"
        case actions
    }
}

struct MacClipboardSnapshot: Codable, Equatable, Sendable {
    var enabled: Bool = false
    var defaultPasteDirectory: String = ""
    var armedOffer: MacClipboardArmedOfferSnapshot? = nil
    var history: [MacClipboardHistoryItemSnapshot] = []
    var sharingRows: [MacCollaborationRowSnapshot] = []
    var directoryRows: [MacCollaborationRowSnapshot] = []

    enum CodingKeys: String, CodingKey {
        case enabled
        case defaultPasteDirectory = "default_paste_directory"
        case armedOffer = "armed_offer"
        case history
        case sharingRows = "sharing_rows"
        case directoryRows = "directory_rows"
    }
}

struct MacTransferItemSnapshot: Codable, Equatable, Sendable {
    var id: String
    var title: String
    var detail: String
    var kind: String
    var direction: String
    var state: String
    var progressPercent: UInt8? = nil
    var bytesTransferred: UInt64 = 0
    var totalBytes: UInt64 = 0
    var speedBps: UInt64 = 0
    var timestampMs: UInt64 = 0
    var localPath: String? = nil
    var thumbnailJpegB64: String? = nil
    var actions: [String] = []

    enum CodingKeys: String, CodingKey {
        case id
        case title
        case detail
        case kind
        case direction
        case state
        case progressPercent = "progress_percent"
        case bytesTransferred = "bytes_transferred"
        case totalBytes = "total_bytes"
        case speedBps = "speed_bps"
        case timestampMs = "timestamp_ms"
        case localPath = "local_path"
        case thumbnailJpegB64 = "thumbnail_jpeg_b64"
        case actions
    }
}

struct MacTransferSnapshot: Codable, Equatable, Sendable {
    var active: [MacTransferItemSnapshot] = []
    var finished: [MacTransferItemSnapshot] = []
    var defaultPasteDirectory: String = ""
    var protocolName: String = "v2-legacy"

    enum CodingKeys: String, CodingKey {
        case active
        case finished
        case defaultPasteDirectory = "default_paste_directory"
        case protocolName = "protocol"
    }
}

struct MacAudioTrackSnapshot: Codable, Equatable, Sendable {
    var id: String = ""
    var name: String = ""
    var icon: String = ""
    var volume: UInt32 = 0
    var muted: Bool = false
    var routeBits: UInt32 = 0
    var routedHostIds: [String] = []
    var active: Bool = false
    var effectiveHostIndices: [UInt32] = []
    var hint: String = ""
    var local: Bool? = nil
    var hostIndex: UInt8? = nil
    var acousticOffsetMs: Double = 0.0

    enum CodingKeys: String, CodingKey {
        case id
        case name
        case icon
        case volume
        case muted
        case routeBits = "route_bits"
        case routedHostIds = "routed_host_ids"
        case active
        case effectiveHostIndices = "effective_host_indices"
        case hint
        case local
        case hostIndex = "host_index"
        case acousticOffsetMs = "acoustic_offset_ms"
    }
}

struct MacAudioSyncTelemetrySnapshot: Codable, Equatable, Sendable {
    var backend: String = ""
    var mode: String = ""
    var codec: String = ""
    var secure: Bool = false
    var clockSynced: Bool = false
    var clockOffsetUs: Int64 = 0
    var syncErrorUs: Int32 = 0
    var calibration: String = "idle"
    var hint: String = ""

    enum CodingKeys: String, CodingKey {
        case backend
        case mode
        case codec
        case secure
        case clockSynced = "clock_synced"
        case clockOffsetUs = "clock_offset_us"
        case syncErrorUs = "sync_error_us"
        case calibration
        case hint
    }
}

struct MacAudioSnapshot: Codable, Equatable, Sendable {
    var hosts: [MacAudioTrackSnapshot] = []
    var outputs: [MacAudioTrackSnapshot] = []
    var inputs: [MacAudioTrackSnapshot] = []
    var master: MacAudioTrackSnapshot = MacAudioTrackSnapshot()
    var routerViewMode: String = "tape"
    var showInPanel: Bool = true
    var autoSpeakerAec: Bool = true
    var processing: Bool = false
    var captureVolumeKeys: Bool = true
    var volumeRoutingMode: String = "follow_active_output"
    var volumeKeyTarget: String = "cursor"
    var tapActive: Bool = false
    var bridgeStatus: String = ""
    var focusedOutputId: String? = nil
    var micLevel: Float = 0.0
    var micHint: String = ""
    var sync: MacAudioSyncTelemetrySnapshot? = nil

    enum CodingKeys: String, CodingKey {
        case hosts
        case outputs
        case inputs
        case master
        case routerViewMode = "router_view_mode"
        case showInPanel = "show_in_panel"
        case autoSpeakerAec = "auto_speaker_aec"
        case processing
        case captureVolumeKeys = "capture_volume_keys"
        case volumeRoutingMode = "volume_routing_mode"
        case volumeKeyTarget = "volume_key_target"
        case tapActive = "tap_active"
        case bridgeStatus = "bridge_status"
        case focusedOutputId = "focused_output_id"
        case micLevel = "mic_level"
        case micHint = "mic_hint"
        case sync
    }
}

struct MacHotkeySlotSnapshot: Codable, Equatable, Sendable {
    var slot: String
    var combo: String
    var defaultCombo: String = ""
    var target: String? = nil
    var recording: Bool = false

    enum CodingKeys: String, CodingKey {
        case slot
        case combo
        case defaultCombo = "default_combo"
        case target
        case recording
    }
}

struct MacHotkeysSnapshot: Codable, Equatable, Sendable {
    var captureBrightnessKeys: Bool = true
    var brightnessKeyTarget: String = "cursor"
    var captureVolumeKeys: Bool = true
    var volumeKeyTarget: String = "cursor"
    var inputSwitchTarget: String = "cursor"
    var slots: [MacHotkeySlotSnapshot] = []

    enum CodingKeys: String, CodingKey {
        case captureBrightnessKeys = "capture_brightness_keys"
        case brightnessKeyTarget = "brightness_key_target"
        case captureVolumeKeys = "capture_volume_keys"
        case volumeKeyTarget = "volume_key_target"
        case inputSwitchTarget = "input_switch_target"
        case slots
    }
}

struct MacLabeledTargetSnapshot: Codable, Equatable, Sendable {
    var id: String
    var label: String
}

struct MacHudLevelSnapshot: Codable, Equatable, Sendable {
    var label: String
    var value: UInt32
    var isVolume: Bool
    var muted: Bool
    var detail: String? = nil

    enum CodingKeys: String, CodingKey {
        case label
        case value
        case isVolume = "is_volume"
        case muted
        case detail
    }
}

struct MacNoticeBannerSnapshot: Codable, Equatable, Sendable {
    var kind: UInt32
    var title: String
    var detail: String
    var page: UInt32
    var displayId: String? = nil

    enum CodingKeys: String, CodingKey {
        case kind
        case title
        case detail
        case page
        case displayId = "display_id"
    }
}

struct MacUiPanelSnapshot: Codable, Equatable, Sendable {
    var showDisplayCard: Bool = true
    var showPictureControls: Bool = true
    var showDisplayPower: Bool = true
    var showTopologyRebuild: Bool = true
    var showAudioMixer: Bool = true

    enum CodingKeys: String, CodingKey {
        case showDisplayCard = "show_display_card"
        case showPictureControls = "show_picture_controls"
        case showDisplayPower = "show_display_power"
        case showTopologyRebuild = "show_topology_rebuild"
        case showAudioMixer = "show_audio_mixer"
    }
}

struct MacPreferencesSnapshot: Codable, Equatable, Sendable {
    var launchAtLogin: Bool = false
    var launchAtLoginRequiresApproval: Bool = false
    var loginError: String = ""
    var startupMode: String = "engine_and_tray"
    var showDockIcon: Bool = false
    var theme: String = "glass"
    var appearance: String = "system"
    var embossDepth: UInt8 = 50
    var showHud: Bool = true
    var showMonitorVolumeOsd: Bool = false
    var notifyFiles: Bool = true
    var notifyDevices: Bool = true
    var debugLogging: Bool = false
    var captureBrightnessKeys: Bool = true
    var brightnessUpKey: String = ""
    var brightnessDownKey: String = ""
    var brightnessTargets: [MacLabeledTargetSnapshot] = []
    var selectedBrightnessTargetId: String = "cursor"
    var panel: MacUiPanelSnapshot = MacUiPanelSnapshot()
    var hudLevel: MacHudLevelSnapshot? = nil
    var banner: MacNoticeBannerSnapshot? = nil

    enum CodingKeys: String, CodingKey {
        case launchAtLogin = "launch_at_login"
        case launchAtLoginRequiresApproval = "launch_at_login_requires_approval"
        case loginError = "login_error"
        case startupMode = "startup_mode"
        case showDockIcon = "show_dock_icon"
        case theme
        case appearance
        case embossDepth = "emboss_depth"
        case showHud = "show_hud"
        case showMonitorVolumeOsd = "show_monitor_volume_osd"
        case notifyFiles = "notify_files"
        case notifyDevices = "notify_devices"
        case debugLogging = "debug_logging"
        case captureBrightnessKeys = "capture_brightness_keys"
        case brightnessUpKey = "brightness_up_key"
        case brightnessDownKey = "brightness_down_key"
        case brightnessTargets = "brightness_targets"
        case selectedBrightnessTargetId = "selected_brightness_target_id"
        case panel
        case hudLevel = "hud_level"
        case banner
    }
}

struct MacUpdaterSnapshot: Codable, Equatable, Sendable {
    var currentVersion: String = ""
    var state: String = "idle"
    var availableVersion: String? = nil
    var summary: String = ""
    var actionLabel: String = "check"
    var sizeText: String = ""
    var feedback: String = ""
    var progressPercent: UInt8? = nil
    var certChangeDetected: Bool = false

    enum CodingKeys: String, CodingKey {
        case currentVersion = "current_version"
        case state
        case availableVersion = "available_version"
        case summary
        case actionLabel = "action_label"
        case sizeText = "size_text"
        case feedback
        case progressPercent = "progress_percent"
        case certChangeDetected = "cert_change_detected"
    }
}

struct MacEngineDiagnosticsSnapshot: Codable, Equatable, Sendable {
    var abiVersion: String = ""
    var audioBackend: String = ""
    var kvmBackend: String = ""
    var transferBackend: String = ""
    var transferProtocol: String = ""
    var kvmPollingHz: UInt32 = 0
    var peerRttUs: Int32 = -1

    enum CodingKeys: String, CodingKey {
        case abiVersion = "abi_version"
        case audioBackend = "audio_backend"
        case kvmBackend = "kvm_backend"
        case transferBackend = "transfer_backend"
        case transferProtocol = "transfer_protocol"
        case kvmPollingHz = "kvm_polling_hz"
        case peerRttUs = "peer_rtt_us"
    }
}

struct MacDiagnosticsSnapshot: Codable, Equatable, Sendable {
    var debugLogging: Bool = false
    var logDirectory: String = ""
    var engine: MacEngineDiagnosticsSnapshot = MacEngineDiagnosticsSnapshot()

    enum CodingKeys: String, CodingKey {
        case debugLogging = "debug_logging"
        case logDirectory = "log_directory"
        case engine
    }
}

struct MacAgentSnapshot: Codable, Equatable, Sendable {
    var authLevel: String = "off"
    var sessionState: String = "idle"
    var leaseId: String? = nil
    var ttlRemainingMs: UInt64 = 0
    var sensitiveBoundary: String? = nil
    var auditEntries: UInt64 = 0
    var auditTailSeq: UInt64 = 0
    var auditTailHash: String? = nil

    enum CodingKeys: String, CodingKey {
        case authLevel = "auth_level"
        case sessionState = "session_state"
        case leaseId = "lease_id"
        case ttlRemainingMs = "ttl_remaining_ms"
        case sensitiveBoundary = "sensitive_boundary"
        case auditEntries = "audit_entries"
        case auditTailSeq = "audit_tail_seq"
        case auditTailHash = "audit_tail_hash"
    }
}

struct MacAgentAuditVerifyReport: Codable, Equatable, Sendable {
    var valid: Bool
    var entries: UInt64
    var tailSeq: UInt64
    var tailHash: String? = nil
    var error: String? = nil

    enum CodingKeys: String, CodingKey {
        case valid
        case entries
        case tailSeq = "tail_seq"
        case tailHash = "tail_hash"
        case error
    }
}

struct MacCanonicalDaemonSnapshot: Codable, Equatable, Sendable {
    var pid: UInt32
    var version: String
    var commit: String
    var hostId: String
    var platform: String
    var uptimeS: UInt64
    var mode: String
    var uiConnected: Bool
    var configPath: String
    var statePath: String
    var ipcPath: String
    var agentIpcPath: String
    var memoryRssBytes: UInt64
    var rustCore: String

    enum CodingKeys: String, CodingKey {
        case pid
        case version
        case commit
        case hostId = "host_id"
        case platform
        case uptimeS = "uptime_s"
        case mode
        case uiConnected = "ui_connected"
        case configPath = "config_path"
        case statePath = "state_path"
        case ipcPath = "ipc_path"
        case agentIpcPath = "agent_ipc_path"
        case memoryRssBytes = "memory_rss_bytes"
        case rustCore = "rust_core"
    }
}

struct MacCanonicalPermissionsSnapshot: Codable, Equatable, Sendable {
    var accessibility: Bool
    var mediaKeyTapActive: Bool
    var bluetooth: String
    var bluetoothAuthorized: Bool
    var localNetwork: String
    var firewallAllowed: Bool
    var launchAtLogin: Bool
    var launchAtLoginRequiresApproval: Bool

    enum CodingKeys: String, CodingKey {
        case accessibility
        case mediaKeyTapActive = "media_key_tap_active"
        case bluetooth
        case bluetoothAuthorized = "bluetooth_authorized"
        case localNetwork = "local_network"
        case firewallAllowed = "firewall_allowed"
        case launchAtLogin = "launch_at_login"
        case launchAtLoginRequiresApproval = "launch_at_login_requires_approval"
    }
}

struct MacCanonicalStateSnapshot: Codable, Equatable, Sendable {
    var schemaVersion: UInt32 = macCanonicalSnapshotSchemaVersion
    var hostId: String
    var platform: String = "macos"
    var seq: UInt64
    var structuralRev: UInt64
    var tsUtcMs: Int64
    var daemon: MacCanonicalDaemonSnapshot
    var ui: MacUiStatusSnapshot
    var displays: [MacDisplaySnapshot]
    var displaysOverflow: Bool
    var selectedDisplayId: String? = nil
    var syncInputSwitch: Bool
    var hardware: MacHardwareHandoffSnapshot? = nil
    var layout: MacLayoutSnapshot? = nil
    var topology: MacCanonicalTopologySnapshot? = nil
    var peer: MacPeerSnapshot
    var kvm: MacKvmSnapshot
    var clipboard: MacClipboardSnapshot
    var transfer: MacTransferSnapshot
    var audio: MacAudioSnapshot? = nil
    var hotkeys: MacHotkeysSnapshot
    var preferences: MacPreferencesSnapshot
    var permissions: MacCanonicalPermissionsSnapshot
    var updater: MacUpdaterSnapshot
    var diag: MacDiagnosticsSnapshot
    var agent: MacAgentSnapshot

    enum CodingKeys: String, CodingKey {
        case schemaVersion = "schema_version"
        case hostId = "host_id"
        case platform
        case seq
        case structuralRev = "structural_rev"
        case tsUtcMs = "ts_utc_ms"
        case daemon
        case ui
        case displays
        case displaysOverflow = "displays_overflow"
        case selectedDisplayId = "selected_display_id"
        case syncInputSwitch = "sync_input_switch"
        case hardware
        case layout
        case topology
        case peer
        case kvm
        case clipboard
        case transfer
        case audio
        case hotkeys
        case preferences
        case permissions
        case updater
        case diag
        case agent
    }
}

// MARK: - Canonical Hotkey Combo Parser & Formatter ("Ctrl+Cmd+K" <-> macOS keyCode/modifiers)

enum MacCanonicalHotkeyCodec {
    private static let keyNameToCode: [String: UInt16] = [
        "0": UInt16(kVK_ANSI_0), "1": UInt16(kVK_ANSI_1), "2": UInt16(kVK_ANSI_2),
        "3": UInt16(kVK_ANSI_3), "4": UInt16(kVK_ANSI_4), "5": UInt16(kVK_ANSI_5),
        "6": UInt16(kVK_ANSI_6), "7": UInt16(kVK_ANSI_7), "8": UInt16(kVK_ANSI_8),
        "9": UInt16(kVK_ANSI_9),
        "A": UInt16(kVK_ANSI_A), "B": UInt16(kVK_ANSI_B), "C": UInt16(kVK_ANSI_C),
        "D": UInt16(kVK_ANSI_D), "E": UInt16(kVK_ANSI_E), "F": UInt16(kVK_ANSI_F),
        "G": UInt16(kVK_ANSI_G), "H": UInt16(kVK_ANSI_H), "I": UInt16(kVK_ANSI_I),
        "J": UInt16(kVK_ANSI_J), "K": UInt16(kVK_ANSI_K), "L": UInt16(kVK_ANSI_L),
        "M": UInt16(kVK_ANSI_M), "N": UInt16(kVK_ANSI_N), "O": UInt16(kVK_ANSI_O),
        "P": UInt16(kVK_ANSI_P), "Q": UInt16(kVK_ANSI_Q), "R": UInt16(kVK_ANSI_R),
        "S": UInt16(kVK_ANSI_S), "T": UInt16(kVK_ANSI_T), "U": UInt16(kVK_ANSI_U),
        "V": UInt16(kVK_ANSI_V), "W": UInt16(kVK_ANSI_W), "X": UInt16(kVK_ANSI_X),
        "Y": UInt16(kVK_ANSI_Y), "Z": UInt16(kVK_ANSI_Z),
        "F1": UInt16(kVK_F1), "F2": UInt16(kVK_F2), "F3": UInt16(kVK_F3),
        "F4": UInt16(kVK_F4), "F5": UInt16(kVK_F5), "F6": UInt16(kVK_F6),
        "F7": UInt16(kVK_F7), "F8": UInt16(kVK_F8), "F9": UInt16(kVK_F9),
        "F10": UInt16(kVK_F10), "F11": UInt16(kVK_F11), "F12": UInt16(kVK_F12),
        "F13": UInt16(kVK_F13), "F14": UInt16(kVK_F14), "F15": UInt16(kVK_F15),
        "F16": UInt16(kVK_F16), "F17": UInt16(kVK_F17), "F18": UInt16(kVK_F18),
        "F19": UInt16(kVK_F19), "F20": UInt16(kVK_F20),
        "SPACE": UInt16(kVK_Space), "RETURN": UInt16(kVK_Return), "ENTER": UInt16(kVK_Return),
        "TAB": UInt16(kVK_Tab), "BACKSPACE": UInt16(kVK_Delete), "DELETE": UInt16(kVK_ForwardDelete),
        "LEFT": UInt16(kVK_LeftArrow), "RIGHT": UInt16(kVK_RightArrow),
        "UP": UInt16(kVK_UpArrow), "DOWN": UInt16(kVK_DownArrow),
        "HOME": UInt16(kVK_Home), "END": UInt16(kVK_End),
        "PAGEUP": UInt16(kVK_PageUp), "PAGEDOWN": UInt16(kVK_PageDown),
        "-": UInt16(kVK_ANSI_Minus), "MINUS": UInt16(kVK_ANSI_Minus),
        "=": UInt16(kVK_ANSI_Equal), "EQUAL": UInt16(kVK_ANSI_Equal),
        "[": UInt16(kVK_ANSI_LeftBracket), "]": UInt16(kVK_ANSI_RightBracket),
        "\\": UInt16(kVK_ANSI_Backslash), ";": UInt16(kVK_ANSI_Semicolon),
        "'": UInt16(kVK_ANSI_Quote), ",": UInt16(kVK_ANSI_Comma),
        ".": UInt16(kVK_ANSI_Period), "/": UInt16(kVK_ANSI_Slash),
        "`": UInt16(kVK_ANSI_Grave), "GRAVE": UInt16(kVK_ANSI_Grave),
    ]

    struct ParsedCombo: Equatable, Sendable {
        let keyCode: UInt16
        let cgModifiersRaw: UInt64
        let carbonModifiers: UInt32
        let canonicalString: String
    }

    static func parse(_ raw: String) -> ParsedCombo? {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return nil }
        let parts = trimmed.split(separator: "+").map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }
        guard !parts.isEmpty else { return nil }

        var cgFlags: CGEventFlags = []
        var carbonMods: UInt32 = 0
        var keyToken: String?

        for part in parts {
            let lower = part.lowercased()
            switch lower {
            case "ctrl", "control", "⌃":
                cgFlags.insert(.maskControl)
                carbonMods |= HotkeyBinding.controlMask
            case "opt", "option", "alt", "⌥":
                cgFlags.insert(.maskAlternate)
                carbonMods |= HotkeyBinding.optionMask
            case "shift", "⇧":
                cgFlags.insert(.maskShift)
                carbonMods |= HotkeyBinding.shiftMask
            case "cmd", "command", "super", "meta", "⌘":
                cgFlags.insert(.maskCommand)
                carbonMods |= HotkeyBinding.commandMask
            default:
                guard keyToken == nil else { return nil }
                keyToken = part.uppercased()
            }
        }

        guard let keyToken, let code = keyNameToCode[keyToken] else { return nil }
        let canonical = format(keyCode: code, cgModifiersRaw: cgFlags.rawValue)
        return ParsedCombo(
            keyCode: code,
            cgModifiersRaw: cgFlags.rawValue,
            carbonModifiers: carbonMods,
            canonicalString: canonical
        )
    }

    static func format(keyCode: UInt16, cgModifiersRaw: UInt64) -> String {
        let flags = CGEventFlags(rawValue: cgModifiersRaw & SoftKvmToggleHotkeyConfig.standardModifierMask)
        var parts: [String] = []
        if flags.contains(.maskControl) { parts.append("Ctrl") }
        if flags.contains(.maskAlternate) { parts.append("Option") }
        if flags.contains(.maskShift) { parts.append("Shift") }
        if flags.contains(.maskCommand) { parts.append("Cmd") }
        parts.append(HotkeyBinding.keyName(for: UInt32(keyCode)))
        return parts.joined(separator: "+")
    }

    static func format(binding: HotkeyBinding) -> String {
        var parts: [String] = []
        if (binding.carbonModifiers & HotkeyBinding.controlMask) != 0 { parts.append("Ctrl") }
        if (binding.carbonModifiers & HotkeyBinding.optionMask) != 0 { parts.append("Option") }
        if (binding.carbonModifiers & HotkeyBinding.shiftMask) != 0 { parts.append("Shift") }
        if (binding.carbonModifiers & HotkeyBinding.commandMask) != 0 { parts.append("Cmd") }
        parts.append(binding.keyDisplayString)
        return parts.joined(separator: "+")
    }

    static func format(kvmConfig: SoftKvmToggleHotkeyConfig) -> String {
        let effective = kvmConfig.isValid ? kvmConfig : .defaultToggle
        return format(keyCode: effective.keyCode, cgModifiersRaw: effective.modifierFlagsRaw)
    }
}
