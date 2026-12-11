import CoreBluetooth
import Foundation

enum DockBluetoothStatus: String {
    case scanning, connecting, connected, unauthorized, poweredOff, unavailable
}

final class DockConnector: NSObject, CBCentralManagerDelegate, CBPeripheralDelegate {
    private let serviceID = CBUUID(string: "82B30452-1206-4E2B-9CE5-83CBF4A320F3")
    private let nameID = CBUUID(string: "C41539DC-28EA-4C19-A87F-51DEBB82451E")
    private let sessionsID = CBUUID(string: "4B6C853C-DA0A-42C4-8209-92039F57D276")
    private let datedSessionsID = CBUUID(string: "A09B35B6-7884-4B6B-9BC2-B7C4FCFF172B")
    private let locateID = CBUUID(string: "5D4EECDB-FC13-4F7D-93AB-4360C3B30962")
    private let focusID = CBUUID(string: "ED3AA5EA-F8DA-4D2D-8CC7-FEC64DF652D6")
    private let voiceID = CBUUID(string: "AADD3D9A-7CD1-4B80-AA97-5417CF8A11D8")
    private let voiceDataID = CBUUID(string: "C3A84B06-5F84-47DE-8038-9AA82A2DEF53")
    private let voiceReviewID = CBUUID(string: "DE97F018-6024-40ED-AF45-F98682477A27")
    private let name: Data
    private let onStatus: (DockBluetoothStatus, String) -> Void
    private let onLocate: (String, UInt8) -> Void
    private let onVoice: ((String, String, Data, [String: String]) -> Void)?
    private let onVoiceDecision: ((String, Bool) -> Void)?
    private var dock: CBPeripheral?
    private var central: CBCentralManager!
    private var sessionsCharacteristic: CBCharacteristic?
    private var datedSessionsCharacteristic: CBCharacteristic?
    private var locateCharacteristic: CBCharacteristic?
    private var focusCharacteristic: CBCharacteristic?
    private var voiceCharacteristic: CBCharacteristic?
    private var voiceDataCharacteristic: CBCharacteristic?
    private var voiceReviewCharacteristic: CBCharacteristic?
    private var reviewWrites: [[Data]] = []
    private var voiceThread: String?
    private struct VoiceRecording {
        let token: Data
        let size: Int?
        let compressed: Bool
        var audio: Data
        var batched = false
        let startedAt = Date()
        let startedUptime = ProcessInfo.processInfo.systemUptime
        var firstAudioUptime: TimeInterval?
        var dockTiming: (backlogBytes: Int, drainMs: UInt32, mtu: Int)?
    }
    private var voiceRecording: VoiceRecording?
    private var latestFocus: Data?
    private var sentFocus: Data?
    private var pendingFocus: Data?
    private var locateRequest: (id: String, action: UInt8, bytes: Data)?
    private var authenticated = false
    private var waitingForLocateSubscription = false
    private var latestSessions: Data?
    private var latestLocateSessions: Data?
    private var latestDatedSessions: Data?
    private struct SessionSnapshot: Equatable {
        let version: UInt8
        let bytes: Data
    }
    private var sentSessions: SessionSnapshot?
    private var transfer: (snapshot: SessionSnapshot, offset: Int)?

    init(name: Data, onStatus: @escaping (DockBluetoothStatus, String) -> Void,
         onLocate: @escaping (String, UInt8) -> Void, onVoice: ((String, String, Data, [String: String]) -> Void)? = nil,
         onVoiceDecision: ((String, Bool) -> Void)? = nil) {
        self.name = name
        self.onStatus = onStatus
        self.onLocate = onLocate
        self.onVoice = onVoice
        self.onVoiceDecision = onVoiceDecision
        super.init()
        central = CBCentralManager(delegate: self, queue: nil)
    }

    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        switch central.state {
        case .poweredOn:
            onStatus(.scanning, "Scanning for Squire Dock. For a new Mac, tap Pair a device on the dock.")
            scan()
        case .unauthorized:
            onStatus(.unauthorized, "Allow the Squire Bluetooth connector in System Settings → Privacy & Security → Bluetooth.")
        case .poweredOff:
            onStatus(.poweredOff, "Turn on Bluetooth to connect to the dock.")
        case .unsupported:
            onStatus(.unavailable, "This Mac does not support Bluetooth Low Energy.")
        default:
            break
        }
    }

    private func scan() {
        guard central.state == .poweredOn, dock == nil, !central.isScanning else { return }
        central.scanForPeripherals(withServices: [serviceID])
    }

    func centralManager(_ central: CBCentralManager, didDiscover peripheral: CBPeripheral,
                        advertisementData: [String: Any], rssi RSSI: NSNumber) {
        guard dock == nil else { return }
        dock = peripheral
        peripheral.delegate = self
        onStatus(.connecting, "Found Squire Dock. If macOS asks for a code, open Bluetooth connection on the dock.")
        central.stopScan()
        central.connect(peripheral)
        DispatchQueue.main.asyncAfter(deadline: .now() + 45) { [weak self, weak peripheral] in
            guard let self, let peripheral, self.dock == peripheral,
                  peripheral.state == .connecting else { return }
            self.central.cancelPeripheralConnection(peripheral)
        }
    }

    func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        peripheral.discoverServices([serviceID])
    }

    func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral, error: Error?) {
        retry(peripheral, error: error)
    }

    func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral, error: Error?) {
        retry(peripheral, error: error)
    }

    private func retry(_ peripheral: CBPeripheral, error: Error?) {
        guard dock == peripheral else { return }
        let reason = error.map { "\($0.localizedDescription)\n" } ?? ""
        onStatus(.scanning, reason + "Disconnected. Scanning again in 3 seconds.")
        dock = nil
        authenticated = false
        waitingForLocateSubscription = false
        sessionsCharacteristic = nil
        datedSessionsCharacteristic = nil
        locateCharacteristic = nil
        focusCharacteristic = nil
        voiceCharacteristic = nil
        voiceDataCharacteristic = nil
        voiceReviewCharacteristic = nil
        reviewWrites.removeAll()
        voiceThread = nil
        voiceRecording = nil
        sentFocus = nil
        pendingFocus = nil
        locateRequest = nil
        sentSessions = nil
        transfer = nil
        DispatchQueue.main.asyncAfter(deadline: .now() + 3) { self.scan() }
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        guard error == nil, let service = peripheral.services?.first(where: { $0.uuid == serviceID }) else {
            fail("Could not discover the dock service", peripheral: peripheral, error: error)
            return
        }
        peripheral.discoverCharacteristics([nameID, sessionsID, datedSessionsID, locateID, focusID, voiceID,
                                            voiceDataID, voiceReviewID],
                                           for: service)
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        guard error == nil, let nameCharacteristic = service.characteristics?.first(where: { $0.uuid == nameID }) else {
            fail("Could not discover the dock name characteristic", peripheral: peripheral, error: error)
            return
        }
        sessionsCharacteristic = service.characteristics?.first(where: { $0.uuid == sessionsID })
        datedSessionsCharacteristic = service.characteristics?.first(where: { $0.uuid == datedSessionsID })
        locateCharacteristic = service.characteristics?.first(where: { $0.uuid == locateID })
        focusCharacteristic = service.characteristics?.first(where: { $0.uuid == focusID })
        voiceCharacteristic = service.characteristics?.first(where: { $0.uuid == voiceID })
        voiceDataCharacteristic = service.characteristics?.first(where: { $0.uuid == voiceDataID })
        voiceReviewCharacteristic = service.characteristics?.first(where: { $0.uuid == voiceReviewID })
        peripheral.writeValue(name, for: nameCharacteristic, type: .withResponse)
    }

    func peripheral(_ peripheral: CBPeripheral, didWriteValueFor characteristic: CBCharacteristic, error: Error?) {
        guard peripheral == dock else { return }
        if characteristic.uuid == voiceReviewID {
            if !reviewWrites.isEmpty {
                if error == nil { reviewWrites[0].removeFirst() }
                if error != nil || reviewWrites[0].isEmpty { reviewWrites.removeFirst() }
            }
            sendReviewWrite()
            return
        }
        if characteristic.uuid == locateID || characteristic.uuid == voiceID || characteristic.uuid == voiceDataID { return }
        if characteristic.uuid == focusID {
            if error == nil { sentFocus = pendingFocus }
            pendingFocus = nil
            if error == nil {
                sendFocus()
            } else {
                DispatchQueue.main.asyncAfter(deadline: .now() + 2) { [weak self] in self?.sendFocus() }
            }
            return
        }
        if characteristic.uuid == sessionsID || characteristic.uuid == datedSessionsID {
            if let error {
                transfer = nil
                onStatus(.connected, "Session delivery failed: \(error.localizedDescription)")
                DispatchQueue.main.asyncAfter(deadline: .now() + 2) { [weak self] in
                    self?.sendSessions()
                }
            } else {
                sendSessionChunk()
            }
            return
        }
        if let error {
            fail("Could not set the computer name", peripheral: peripheral, error: error)
            return
        }
        authenticated = true
        onStatus(.connected, "Connected to Squire Dock. Keep this app open to maintain the connection.")
        if let locateCharacteristic {
            waitingForLocateSubscription = true
            peripheral.setNotifyValue(true, for: locateCharacteristic)
        }
        if let voiceCharacteristic, onVoice != nil {
            peripheral.setNotifyValue(true, for: voiceCharacteristic)
            if let voiceDataCharacteristic {
                peripheral.setNotifyValue(true, for: voiceDataCharacteristic)
            }
            if let voiceReviewCharacteristic, onVoiceDecision != nil {
                peripheral.setNotifyValue(true, for: voiceReviewCharacteristic)
            }
        }
        sendSessions()
        sendFocus()
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateNotificationStateFor characteristic: CBCharacteristic,
                    error: Error?) {
        guard peripheral == dock, characteristic.uuid == locateID else { return }
        waitingForLocateSubscription = false
        sendSessions()
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic, error: Error?) {
        guard peripheral == dock, authenticated, error == nil, let bytes = characteristic.value else { return }
        if characteristic.uuid == voiceID {
            receiveVoice(bytes)
            return
        }
        if characteristic.uuid == voiceDataID {
            receiveVoiceData(bytes)
            return
        }
        if characteristic.uuid == voiceReviewID, bytes.count == 5, let action = bytes.last, action <= 1 {
            let token = bytes.prefix(4).map { String(format: "%02x", $0) }.joined()
            onVoiceDecision?(token, action == 1)
            return
        }
        guard characteristic.uuid == locateID else { return }
        let action: UInt8
        switch bytes.count {
        case 16: action = 0
        case 17 where bytes.last == 1 || bytes.last == 2: action = bytes[bytes.startIndex + 16]
        default: return
        }
        let id = bytes.prefix(16).map { String(format: "%02x", $0) }.joined()
        locateRequest = (id, action, bytes)
        onLocate(id, action)
    }

    private func receiveVoice(_ bytes: Data) {
        switch bytes.first {
        case 1 where bytes.count == 17:
            voiceThread = bytes.dropFirst().map { String(format: "%02x", $0) }.joined()
            voiceRecording = nil
        case 2, 4:
            guard bytes.count == 8, voiceThread != nil, voiceRecording == nil else { return }
            let size = Int(bytes[1]) | Int(bytes[2]) << 8 | Int(bytes[3]) << 16
            let compressed = bytes[0] == 4
            guard size > 0, compressed ? size <= 480_000 : size <= 1_920_000 && size.isMultiple(of: 2) else { return }
            voiceRecording = VoiceRecording(token: Data(bytes.suffix(4)), size: size, compressed: compressed,
                                            audio: Data(capacity: size))
        case 5, 9:
            guard bytes.count == 5, voiceThread != nil, voiceRecording == nil else { return }
            voiceRecording = VoiceRecording(token: Data(bytes.dropFirst()), size: nil, compressed: true, audio: Data(),
                                            batched: bytes[0] == 9)
        case 3 where bytes.count > 1:
            guard voiceRecording?.batched == false, let count = voiceRecording?.audio.count else { return }
            let limit = voiceRecording?.size ?? 480_000
            guard bytes.count - 1 <= limit - count else {
                voiceThread = nil
                voiceRecording = nil
                return
            }
            appendVoiceAudio(bytes.dropFirst())
            if let size = voiceRecording?.size, voiceRecording?.audio.count == size { finishVoice(size: size) }
        case 10 where bytes.count == 4:
            let batchEnd = Int(bytes[1]) | Int(bytes[2]) << 8 | Int(bytes[3]) << 16
            guard let recording = voiceRecording, recording.batched,
                  recording.audio.count <= batchEnd, batchEnd <= 480_000,
                  let dock, let voiceDataCharacteristic else { return }
            let confirmed = recording.audio.count
            var ack = recording.token
            for shift in [0, 8, 16] { ack.append(UInt8(truncatingIfNeeded: confirmed >> shift)) }
            dock.writeValue(ack, for: voiceDataCharacteristic, type: .withResponse)
        case 8 where bytes.count == 10 && voiceRecording?.size == nil:
            let backlog = Int(bytes[1]) | Int(bytes[2]) << 8 | Int(bytes[3]) << 16
            let drainMs = UInt32(bytes[4]) | UInt32(bytes[5]) << 8 | UInt32(bytes[6]) << 16 | UInt32(bytes[7]) << 24
            let mtu = Int(bytes[8]) | Int(bytes[9]) << 8
            if let size = voiceRecording?.audio.count, backlog <= size, (23...517).contains(mtu) {
                voiceRecording?.dockTiming = (backlog, drainMs, mtu)
            }
        case 6 where bytes.count == 4 && voiceRecording?.size == nil:
            let size = Int(bytes[1]) | Int(bytes[2]) << 8 | Int(bytes[3]) << 16
            finishVoice(size: size)
        case 7 where bytes.count == 1:
            voiceThread = nil
            voiceRecording = nil
        default:
            break
        }
    }

    private func receiveVoiceData(_ bytes: Data) {
        guard bytes.count > 7, voiceRecording?.batched == true,
              let token = voiceRecording?.token, bytes.prefix(4).elementsEqual(token),
              let count = voiceRecording?.audio.count else { return }
        let offset = Int(bytes[4]) | Int(bytes[5]) << 8 | Int(bytes[6]) << 16
        guard offset == count, bytes.count - 7 <= 480_000 - count else { return }
        appendVoiceAudio(bytes.dropFirst(7))
    }

    private func appendVoiceAudio(_ bytes: Data) {
        if voiceRecording?.firstAudioUptime == nil {
            voiceRecording?.firstAudioUptime = ProcessInfo.processInfo.systemUptime
        }
        voiceRecording?.audio.append(contentsOf: bytes)
    }

    private func finishVoice(size: Int) {
        defer {
            voiceThread = nil
            voiceRecording = nil
        }
        guard size > 0, let thread = voiceThread, let recording = voiceRecording,
              recording.audio.count == size else { return }
        let endedAt = Date()
        let endedUptime = ProcessInfo.processInfo.systemUptime
        let token = recording.token.map { String(format: "%02x", $0) }.joined()
        let pcm = recording.compressed ? Self.decodeIMA(recording.audio) : recording.audio
        let decodedUptime = ProcessInfo.processInfo.systemUptime
        var timing = [
            "receiveStartedAtMs": String(Int64(recording.startedAt.timeIntervalSince1970 * 1000)),
            "receiveEndedAtMs": String(Int64(endedAt.timeIntervalSince1970 * 1000)),
            "receiveMs": String(Int((endedUptime - recording.startedUptime) * 1000)),
            "decodeMs": String(Int((decodedUptime - endedUptime) * 1000)),
            "wireBytes": String(size),
            "batched": recording.batched ? "1" : "0",
        ]
        if let first = recording.firstAudioUptime {
            timing["firstAudioMs"] = String(Int((first - recording.startedUptime) * 1000))
        }
        if let dock = recording.dockTiming {
            timing["releaseBacklogBytes"] = String(dock.backlogBytes)
            timing["releaseDrainMs"] = String(dock.drainMs)
            timing["attMtu"] = String(dock.mtu)
        }
        onVoice?(thread, token, pcm, timing)
    }

    private static let imaSteps = [
        7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31,
        34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143,
        157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658,
        724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024,
        3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
        15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
    ]

    private static func decodeIMA(_ audio: Data) -> Data {
        let adjustment = [-1, -1, -1, -1, 2, 4, 6, 8]
        var predictor = 0
        var index = 0
        var pcm = Data(count: audio.count * 4)
        pcm.withUnsafeMutableBytes { (output: UnsafeMutableRawBufferPointer) in
            var offset = 0
            for byte in audio {
                for shift in [0, 4] {
                    let code = Int(byte >> shift) & 15
                    let magnitude = code & 7
                    let step = imaSteps[index]
                    var change = step >> 3
                    if magnitude & 4 != 0 { change += step }
                    if magnitude & 2 != 0 { change += step >> 1 }
                    if magnitude & 1 != 0 { change += step >> 2 }
                    predictor = min(32767, max(-32768, predictor + (code & 8 == 0 ? change : -change)))
                    index = min(88, max(0, index + adjustment[magnitude]))
                    output[offset] = UInt8(truncatingIfNeeded: predictor)
                    output[offset + 1] = UInt8(truncatingIfNeeded: predictor >> 8)
                    offset += 2
                }
            }
        }
        return pcm
    }

    private func voiceTokenBytes(_ token: String) -> Data? {
        guard token.utf8.count == 8 else { return nil }
        let hex = Array(token.utf8)
        var packet = Data()
        for index in stride(from: 0, to: hex.count, by: 2) {
            guard let byte = UInt8(String(decoding: hex[index...index + 1], as: UTF8.self), radix: 16) else { return nil }
            packet.append(byte)
        }
        return packet
    }

    func acknowledgeVoice(token: String, expectsReview: Bool) {
        guard let dock, let voiceCharacteristic, var packet = voiceTokenBytes(token) else { return }
        if expectsReview && voiceReviewCharacteristic?.isNotifying == true { packet.append(1) }
        dock.writeValue(packet, for: voiceCharacteristic, type: .withResponse)
    }

    func setVoiceReview(token: String, text: String?, status: String?) {
        guard let dock, voiceReviewCharacteristic?.isNotifying == true,
              let identifier = voiceTokenBytes(token) else { return }
        let frames: [Data]
        if let text {
            let bytes = Data(text.utf8)
            let capacity = dock.maximumWriteValueLength(for: .withResponse) - 5
            guard (1...4096).contains(bytes.count), capacity > 0 else { return }
            let size = [UInt8(truncatingIfNeeded: bytes.count), UInt8(bytes.count >> 8)]
            var packets = [Data([1]) + identifier + Data(size)]
            for start in stride(from: 0, to: bytes.count, by: min(capacity, 240)) {
                packets.append(Data([2]) + identifier + bytes[start..<min(start + min(capacity, 240), bytes.count)])
            }
            frames = packets
        } else {
            let codes: [String: UInt8] = ["transcriptionFailed": 1, "noSpeech": 2, "queued": 3, "queueFailed": 4]
            guard let status, let code = codes[status] else { return }
            frames = [Data([3]) + identifier + Data([code])]
        }
        let idle = reviewWrites.isEmpty
        reviewWrites.append(frames)
        if idle { sendReviewWrite() }
    }

    private func sendReviewWrite() {
        guard let dock, let voiceReviewCharacteristic, let frame = reviewWrites.first?.first else { return }
        dock.writeValue(frame, for: voiceReviewCharacteristic, type: .withResponse)
    }

    func setLocateResult(id: String, action: UInt8, result: UInt8) {
        guard let dock, let locateCharacteristic, let request = locateRequest,
              request.id == id, request.action == action else { return }
        locateRequest = nil
        var packet = request.bytes
        packet.append(result)
        dock.writeValue(packet, for: locateCharacteristic, type: .withResponse)
    }

    func setFocus(_ focus: Data) {
        guard focus.count == 16 else { return }
        latestFocus = focus
        sendFocus()
    }

    private func sendFocus() {
        guard authenticated, pendingFocus == nil, let dock, let focusCharacteristic,
              let latestFocus, latestFocus != sentFocus else { return }
        pendingFocus = latestFocus
        dock.writeValue(latestFocus, for: focusCharacteristic, type: .withResponse)
    }

    func setSessions(_ snapshot: Data, locating: Data?, dated: Data?) {
        guard (5...3333).contains(snapshot.count) else { return }
        latestSessions = snapshot
        latestLocateSessions = locating.flatMap { (5...3685).contains($0.count) ? $0 : nil }
        latestDatedSessions = dated.flatMap { (5...(5 + 255 * (27 + 96))).contains($0.count) ? $0 : nil }
        sendSessions()
    }

    private func sendSessions() {
        guard authenticated, !waitingForLocateSubscription, transfer == nil, let dock, let latestSessions else { return }
        var snapshot = SessionSnapshot(version: 1, bytes: latestSessions)
        if locateCharacteristic?.isNotifying == true {
            if datedSessionsCharacteristic != nil, let latestDatedSessions {
                snapshot = SessionSnapshot(version: 3, bytes: latestDatedSessions)
            } else if let latestLocateSessions {
                snapshot = SessionSnapshot(version: 2, bytes: latestLocateSessions)
            }
        }
        let characteristic = snapshot.version == 3 ? datedSessionsCharacteristic : sessionsCharacteristic
        guard let characteristic, snapshot != sentSessions else { return }
        transfer = (snapshot, 0)
        let size = snapshot.bytes.count
        let start = Data([1, snapshot.version, UInt8(size & 0xff), UInt8(size >> 8)])
        dock.writeValue(start, for: characteristic, type: .withResponse)
    }

    private func sendSessionChunk() {
        guard let dock, let current = transfer else { return }
        let target = current.snapshot.version == 3 ? datedSessionsCharacteristic : sessionsCharacteristic
        guard let target else { return }
        let bytes = current.snapshot.bytes
        if current.offset == bytes.count {
            sentSessions = current.snapshot
            transfer = nil
            onStatus(.connected, "Session snapshot delivered.")
            sendSessions()
            return
        }
        let limit = max(1, min(244, dock.maximumWriteValueLength(for: .withoutResponse)) - 1)
        let end = min(current.offset + limit, bytes.count)
        var packet = Data([2])
        packet.append(bytes[current.offset..<end])
        transfer?.offset = end
        dock.writeValue(packet, for: target, type: .withResponse)
    }

    private func fail(_ message: String, peripheral: CBPeripheral, error: Error?) {
        let reason = error.map { "\n\($0.localizedDescription)" } ?? ""
        onStatus(.connecting, message + reason)
        central.cancelPeripheralConnection(peripheral)
    }
}

func validName(_ name: String) -> Bool {
    (1...24).contains(name.utf8.count) && name.utf8.allSatisfy { (32...126).contains($0) }
}
