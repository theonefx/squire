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
    private let name: Data
    private let onStatus: (DockBluetoothStatus, String) -> Void
    private let onLocate: (String) -> Void
    private var dock: CBPeripheral?
    private var central: CBCentralManager!
    private var sessionsCharacteristic: CBCharacteristic?
    private var datedSessionsCharacteristic: CBCharacteristic?
    private var locateCharacteristic: CBCharacteristic?
    private var focusCharacteristic: CBCharacteristic?
    private var latestFocus: Data?
    private var sentFocus: Data?
    private var pendingFocus: Data?
    private var locateRequest: (id: String, bytes: Data)?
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
         onLocate: @escaping (String) -> Void) {
        self.name = name
        self.onStatus = onStatus
        self.onLocate = onLocate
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
        peripheral.discoverCharacteristics([nameID, sessionsID, datedSessionsID, locateID, focusID], for: service)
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
        peripheral.writeValue(name, for: nameCharacteristic, type: .withResponse)
    }

    func peripheral(_ peripheral: CBPeripheral, didWriteValueFor characteristic: CBCharacteristic, error: Error?) {
        guard peripheral == dock else { return }
        if characteristic.uuid == locateID { return }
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
        guard peripheral == dock, authenticated, characteristic.uuid == locateID, error == nil,
              let bytes = characteristic.value, bytes.count == 16 else { return }
        let id = bytes.map { String(format: "%02x", $0) }.joined()
        locateRequest = (id, bytes)
        onLocate(id)
    }

    func setLocateResult(id: String, result: UInt8) {
        guard let dock, let locateCharacteristic, let request = locateRequest, request.id == id else { return }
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
