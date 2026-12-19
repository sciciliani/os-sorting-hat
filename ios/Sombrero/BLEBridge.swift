import CoreBluetooth
import UIKit
import WebKit

/// Native side of the Web Bluetooth polyfill (ble-polyfill.js).
/// JS calls webkit.messageHandlers.maBle.postMessage({cmd, …}) and gets a Promise back;
/// notifications and disconnects are pushed to window.__maBle._event(…).
/// Errors are returned as "DOMExceptionName|message".
final class BLEBridge: NSObject {
    typealias Reply = (Any?, String?) -> Void

    weak var webView: WKWebView?
    weak var presenter: UIViewController?

    private var central: CBCentralManager?
    private var whenReady: [(CBManagerState) -> Void] = []

    /// Devices the user picked (Web Bluetooth "granted" devices), by identifier.
    private var granted: [String: CBPeripheral] = [:]
    private var connected: Set<String> = []
    private var servicesDiscovered: Set<String> = []        // peripheral id
    private var characteristicsDiscovered: Set<String> = [] // "id|service"
    private var pending: [String: [Reply]] = [:]
    /// Writes without response wait here while CoreBluetooth's queue is full (it would drop them otherwise).
    private var wnrQueue: [String: [(CBCharacteristic, Data, Reply)]] = [:]

    // Chooser state
    private var picker: DevicePickerViewController?
    private var pickerReply: Reply?
    private var filters: [[String: Any]] = []
    private var acceptAll = false
    private var seen: [String: CBPeripheral] = [:]
    private var seenNames: [String: String] = [:]
    private var seenServices: [String: Set<String>] = [:]

    // MARK: Setup

    func install(in controller: WKUserContentController) {
        if let url = Bundle.main.url(forResource: "ble-polyfill", withExtension: "js"),
           let source = try? String(contentsOf: url, encoding: .utf8) {
            controller.addUserScript(WKUserScript(source: source, injectionTime: .atDocumentStart, forMainFrameOnly: false))   // also in a toy page shown in a frame
        }
        controller.addScriptMessageHandler(WeakReplyHandler(self), contentWorld: .page, name: "maBle")
    }

    /// Disconnect everything and forget page state (called on every page load).
    func reset() {
        if pickerReply != nil { finishChooser(selected: nil) }
        for (id, p) in granted {
            failPending(for: id, "NetworkError|Page was reloaded.")
            central?.cancelPeripheralConnection(p)
        }
        granted.removeAll()
        connected.removeAll()
        servicesDiscovered.removeAll()
        characteristicsDiscovered.removeAll()
        keepScreenOn()
    }

    /// A locked phone suspends the app and would cut an upload halfway,
    /// so the screen stays on while the hat is connected.
    private func keepScreenOn() {
        UIApplication.shared.isIdleTimerDisabled = !connected.isEmpty
    }

    // MARK: Commands from JS

    fileprivate func handle(_ body: Any, reply: @escaping Reply) {
        guard let msg = body as? [String: Any], let cmd = msg["cmd"] as? String else {
            reply(nil, "TypeError|Bad message"); return
        }
        let id = msg["id"] as? String ?? ""
        let svc = msg["service"] as? String
        let chr = msg["characteristic"] as? String

        switch cmd {
        case "getAvailability":
            reply(true, nil) // don't create the manager here: that would ask for permission on page load

        case "requestDevice":
            withCentral { [weak self] state in
                guard let self else { return }
                if let err = Self.stateError(state) { reply(nil, err); return }
                self.startChooser(msg, reply: reply)
            }

        case "connect":
            guard let p = granted[id], let central else { reply(nil, "NotFoundError|Unknown device."); return }
            if let err = Self.stateError(central.state) { reply(nil, err); return }
            if connected.contains(id), p.state == .connected { reply(true, nil); return }
            let key = "connect:\(id)"
            if wait(key, reply) {
                central.connect(p, options: nil)
                DispatchQueue.main.asyncAfter(deadline: .now() + 15) { [weak self] in
                    guard let self, self.pending[key] != nil else { return }
                    self.reject(key, "NetworkError|Connection attempt timed out.")
                    self.central?.cancelPeripheralConnection(p)
                }
            }

        case "disconnect":
            if let p = granted[id] { central?.cancelPeripheralConnection(p) }
            reply(true, nil)

        case "getPrimaryServices":
            guard let p = connectedPeripheral(id, reply) else { return }
            let finish = {
                let all = (p.services ?? []).map { Self.full($0.uuid) }
                let list = svc.map { s in all.filter { $0 == s } } ?? all
                if list.isEmpty {
                    reply(nil, "NotFoundError|No Services matching UUID \(svc ?? "") found in Device.")
                } else { reply(list, nil) }
            }
            if servicesDiscovered.contains(id) { finish(); return }
            if wait("services:\(id)", { _, err in if let err { reply(nil, err) } else { finish() } }) {
                p.discoverServices(nil)
            }

        case "getCharacteristics":
            guard let p = connectedPeripheral(id, reply), let svc else { return }
            guard let service = service(p, svc) else { reply(nil, "InvalidStateError|Service not found."); return }
            let ckey = "\(id)|\(svc)"
            let finish = {
                let all = (service.characteristics ?? []).map { c -> [String: Any] in
                    ["uuid": Self.full(c.uuid), "properties": Self.properties(c.properties)]
                }
                let list = chr.map { u in all.filter { ($0["uuid"] as? String) == u } } ?? all
                if list.isEmpty {
                    reply(nil, "NotFoundError|No Characteristics matching UUID \(chr ?? "") found in Service with UUID \(svc).")
                } else { reply(list, nil) }
            }
            if characteristicsDiscovered.contains(ckey) { finish(); return }
            if wait("chars:\(ckey)", { _, err in if let err { reply(nil, err) } else { finish() } }) {
                p.discoverCharacteristics(nil, for: service)
            }

        case "read":
            guard let pc = target(id, svc, chr, reply) else { return }
            let (p, c) = pc
            _ = wait("read:\(id)|\(svc!)|\(chr!)", reply)
            p.readValue(for: c)

        case "write":
            guard let pc = target(id, svc, chr, reply) else { return }
            let (p, c) = pc
            guard let b64 = msg["value"] as? String, let data = Data(base64Encoded: b64) else {
                reply(nil, "TypeError|Invalid value."); return
            }
            let mode = msg["mode"] as? String ?? "auto"
            let withResponse: Bool
            switch mode {
            case "with": withResponse = true
            case "without": withResponse = false
            default: withResponse = c.properties.contains(.write) || !c.properties.contains(.writeWithoutResponse)
            }
            if withResponse {
                _ = wait("write:\(id)|\(svc!)|\(chr!)", reply)
                p.writeValue(data, for: c, type: .withResponse)
            } else if wnrQueue[id, default: []].isEmpty && p.canSendWriteWithoutResponse {
                p.writeValue(data, for: c, type: .withoutResponse)
                reply(true, nil)
            } else {
                wnrQueue[id, default: []].append((c, data, reply))   // sent from peripheralIsReady(toSendWriteWithoutResponse:)
            }

        case "notify":
            guard let pc = target(id, svc, chr, reply) else { return }
            let (p, c) = pc
            let enable = msg["enable"] as? Bool ?? true
            if c.isNotifying == enable { reply(true, nil); return }
            if wait("notify:\(id)|\(svc!)|\(chr!)", reply) { p.setNotifyValue(enable, for: c) }

        default:
            reply(nil, "NotSupportedError|Unknown command \(cmd).")
        }
    }

    // MARK: Chooser

    private func startChooser(_ msg: [String: Any], reply: @escaping Reply) {
        guard pickerReply == nil else { reply(nil, "InvalidStateError|A device chooser is already open."); return }
        filters = msg["filters"] as? [[String: Any]] ?? []
        acceptAll = msg["acceptAllDevices"] as? Bool ?? false
        pickerReply = reply
        seen.removeAll(); seenNames.removeAll(); seenServices.removeAll()

        let p = DevicePickerViewController()
        p.onSelect = { [weak self] id in self?.finishChooser(selected: id) }
        p.onCancel = { [weak self] in self?.finishChooser(selected: nil) }
        picker = p
        let nav = UINavigationController(rootViewController: p)
        if let sheet = nav.sheetPresentationController {
            sheet.detents = [.medium(), .large()]
            sheet.prefersGrabberVisible = true
        }
        nav.presentationController?.delegate = p
        topPresenter()?.present(nav, animated: true)

        // Devices already connected to the phone don't advertise; list them too.
        let wanted = filters.flatMap { ($0["services"] as? [String]) ?? [] }.map { CBUUID(string: $0) }
        if !wanted.isEmpty, let central {
            for per in central.retrieveConnectedPeripherals(withServices: wanted) {
                consider(per, name: per.name, services: Set(wanted.map(Self.full)), rssi: 127)
            }
        }
        central?.scanForPeripherals(withServices: nil, options: [CBCentralManagerScanOptionAllowDuplicatesKey: true])
    }

    private func consider(_ p: CBPeripheral, name: String?, services: Set<String>, rssi: Int) {
        guard let picker else { return }
        let id = p.identifier.uuidString
        if let name, !name.isEmpty { seenNames[id] = name }
        seenServices[id, default: []].formUnion(services) // name and services may arrive in separate packets
        guard seen[id] != nil || matches(name: seenNames[id], services: seenServices[id] ?? []) else { return }
        seen[id] = p
        picker.upsert(id: id, name: seenNames[id] ?? L.unnamed, rssi: rssi)
    }

    private func matches(name: String?, services: Set<String>) -> Bool {
        if acceptAll || filters.isEmpty { return true }
        return filters.contains { f in
            if let s = f["services"] as? [String], !s.isEmpty, !Set(s).isSubset(of: services) { return false }
            if let n = f["name"] as? String, n != name { return false }
            if let prefix = f["namePrefix"] as? String, !(name ?? "").hasPrefix(prefix) { return false }
            return true
        }
    }

    private func finishChooser(selected id: String?) {
        central?.stopScan()
        if let nav = picker?.navigationController, nav.presentingViewController != nil, !nav.isBeingDismissed {
            nav.dismiss(animated: true)
        }
        picker = nil
        guard let reply = pickerReply else { return }
        pickerReply = nil
        if let id, let p = seen[id] {
            granted[id] = p
            p.delegate = self
            let name: Any = (seenNames[id] ?? p.name).map { $0 as Any } ?? NSNull()
            reply(["id": id, "name": name], nil)
        } else {
            reply(nil, "NotFoundError|User cancelled the requestDevice() chooser.")
        }
    }

    private func topPresenter() -> UIViewController? {
        var c = presenter
        while let p = c?.presentedViewController, !p.isBeingDismissed { c = p }
        return c
    }

    // MARK: Helpers

    private func withCentral(_ f: @escaping (CBManagerState) -> Void) {
        if central == nil {
            central = CBCentralManager(delegate: self, queue: nil, options: [CBCentralManagerOptionShowPowerAlertKey: true])
        }
        let state = central!.state
        if state == .unknown || state == .resetting { whenReady.append(f) } else { f(state) }
    }

    private static func stateError(_ s: CBManagerState) -> String? {
        switch s {
        case .poweredOn: return nil
        case .poweredOff: return "NotFoundError|Bluetooth is turned off."
        case .unauthorized: return "NotAllowedError|Bluetooth permission was denied. Enable it in Settings ▸ Sombrero."
        case .unsupported: return "NotFoundError|Bluetooth Low Energy is not supported on this device."
        default: return "NetworkError|Bluetooth is not ready."
        }
    }

    private func connectedPeripheral(_ id: String, _ reply: Reply) -> CBPeripheral? {
        guard let p = granted[id], connected.contains(id), p.state == .connected else {
            reply(nil, "NetworkError|GATT Server is disconnected. Cannot perform GATT operations.")
            return nil
        }
        return p
    }

    private func target(_ id: String, _ svc: String?, _ chr: String?, _ reply: Reply) -> (CBPeripheral, CBCharacteristic)? {
        guard let p = connectedPeripheral(id, reply) else { return nil }
        guard let svc, let chr, let c = service(p, svc)?.characteristics?.first(where: { Self.full($0.uuid) == chr }) else {
            reply(nil, "InvalidStateError|Characteristic is no longer valid. Get it again.")
            return nil
        }
        return (p, c)
    }

    private func service(_ p: CBPeripheral, _ uuid: String) -> CBService? {
        p.services?.first { Self.full($0.uuid) == uuid }
    }

    /// Returns true when this is the first waiter (i.e. the caller should start the operation).
    private func wait(_ key: String, _ reply: @escaping Reply) -> Bool {
        let first = pending[key] == nil
        pending[key, default: []].append(reply)
        return first
    }

    /// Resolves every waiter, or only the oldest one (reads/writes issue one CB op per call).
    private func resolve(_ key: String, _ value: Any, onlyFirst: Bool = false) {
        guard var list = pending[key], !list.isEmpty else { return }
        if onlyFirst {
            let r = list.removeFirst()
            pending[key] = list.isEmpty ? nil : list
            r(value, nil)
        } else {
            pending[key] = nil
            list.forEach { $0(value, nil) }
        }
    }

    private func reject(_ key: String, _ err: String, onlyFirst: Bool = false) {
        guard var list = pending[key], !list.isEmpty else { return }
        if onlyFirst {
            let r = list.removeFirst()
            pending[key] = list.isEmpty ? nil : list
            r(nil, err)
        } else {
            pending[key] = nil
            list.forEach { $0(nil, err) }
        }
    }

    private func failPending(for id: String, _ err: String) {
        for key in pending.keys where key.contains(id) { reject(key, err) }
        wnrQueue.removeValue(forKey: id)?.forEach { $0.2(nil, err) }
    }

    private func emit(_ event: [String: Any]) {
        guard let data = try? JSONSerialization.data(withJSONObject: event),
              let json = String(data: data, encoding: .utf8) else { return }
        webView?.evaluateJavaScript("window.__maBle && window.__maBle._event(\(json))", completionHandler: nil)
    }

    static func full(_ uuid: CBUUID) -> String {
        let s = uuid.uuidString.lowercased()
        switch s.count {
        case 4: return "0000\(s)-0000-1000-8000-00805f9b34fb"
        case 8: return "\(s)-0000-1000-8000-00805f9b34fb"
        default: return s
        }
    }

    private static func properties(_ p: CBCharacteristicProperties) -> [String: Bool] {
        [
            "broadcast": p.contains(.broadcast),
            "read": p.contains(.read),
            "writeWithoutResponse": p.contains(.writeWithoutResponse),
            "write": p.contains(.write),
            "notify": p.contains(.notify),
            "indicate": p.contains(.indicate),
            "authenticatedSignedWrites": p.contains(.authenticatedSignedWrites),
            "reliableWrite": false,
            "writableAuxiliaries": false,
        ]
    }

    private static func errorString(_ error: Error) -> String {
        "NetworkError|\(error.localizedDescription)"
    }
}

// MARK: - CBCentralManagerDelegate

extension BLEBridge: CBCentralManagerDelegate {
    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        if central.state != .unknown && central.state != .resetting {
            let callbacks = whenReady
            whenReady = []
            callbacks.forEach { $0(central.state) }
        }
        if central.state != .poweredOn {
            for id in connected { emit(["type": "disconnected", "id": id]) }
            for id in granted.keys { failPending(for: id, "NetworkError|Bluetooth is not available.") }
            connected.removeAll()
            servicesDiscovered.removeAll()
            characteristicsDiscovered.removeAll()
            keepScreenOn()
            if pickerReply != nil { finishChooser(selected: nil) }
        }
    }

    func centralManager(_ central: CBCentralManager, didDiscover peripheral: CBPeripheral,
                        advertisementData ad: [String: Any], rssi RSSI: NSNumber) {
        var uuids = (ad[CBAdvertisementDataServiceUUIDsKey] as? [CBUUID]) ?? []
        uuids += (ad[CBAdvertisementDataOverflowServiceUUIDsKey] as? [CBUUID]) ?? []
        let name = (ad[CBAdvertisementDataLocalNameKey] as? String) ?? peripheral.name
        consider(peripheral, name: name, services: Set(uuids.map(Self.full)), rssi: RSSI.intValue)
    }

    func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        let id = peripheral.identifier.uuidString
        peripheral.delegate = self
        connected.insert(id)
        keepScreenOn()
        resolve("connect:\(id)", true)
    }

    func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral, error: Error?) {
        reject("connect:\(peripheral.identifier.uuidString)",
               error.map(Self.errorString) ?? "NetworkError|Connection failed for unknown reason.")
    }

    func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral, error: Error?) {
        let id = peripheral.identifier.uuidString
        failPending(for: id, "NetworkError|GATT Server is disconnected.")
        servicesDiscovered.remove(id)
        characteristicsDiscovered = characteristicsDiscovered.filter { !$0.hasPrefix(id + "|") }
        if connected.remove(id) != nil {
            emit(["type": "disconnected", "id": id])
        }
        keepScreenOn()
    }
}

// MARK: - CBPeripheralDelegate

extension BLEBridge: CBPeripheralDelegate {
    func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        let id = peripheral.identifier.uuidString
        if let error { reject("services:\(id)", Self.errorString(error)); return }
        servicesDiscovered.insert(id)
        resolve("services:\(id)", true)
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        let key = "\(peripheral.identifier.uuidString)|\(Self.full(service.uuid))"
        if let error { reject("chars:\(key)", Self.errorString(error)); return }
        characteristicsDiscovered.insert(key)
        resolve("chars:\(key)", true)
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor c: CBCharacteristic, error: Error?) {
        guard let service = c.service else { return }
        let id = peripheral.identifier.uuidString
        let svc = Self.full(service.uuid), chr = Self.full(c.uuid)
        let key = "read:\(id)|\(svc)|\(chr)"
        if let error { reject(key, Self.errorString(error), onlyFirst: true); return }
        let b64 = (c.value ?? Data()).base64EncodedString()
        emit(["type": "value", "id": id, "service": svc, "characteristic": chr, "value": b64])
        resolve(key, b64, onlyFirst: true)
    }

    func peripheral(_ peripheral: CBPeripheral, didWriteValueFor c: CBCharacteristic, error: Error?) {
        guard let service = c.service else { return }
        let key = "write:\(peripheral.identifier.uuidString)|\(Self.full(service.uuid))|\(Self.full(c.uuid))"
        if let error { reject(key, Self.errorString(error), onlyFirst: true) } else { resolve(key, true, onlyFirst: true) }
    }

    func peripheralIsReady(toSendWriteWithoutResponse peripheral: CBPeripheral) {
        let id = peripheral.identifier.uuidString
        while var q = wnrQueue[id], !q.isEmpty, peripheral.canSendWriteWithoutResponse {
            let (c, data, reply) = q.removeFirst()
            wnrQueue[id] = q.isEmpty ? nil : q
            peripheral.writeValue(data, for: c, type: .withoutResponse)
            reply(true, nil)
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateNotificationStateFor c: CBCharacteristic, error: Error?) {
        guard let service = c.service else { return }
        let key = "notify:\(peripheral.identifier.uuidString)|\(Self.full(service.uuid))|\(Self.full(c.uuid))"
        if let error { reject(key, Self.errorString(error)) } else { resolve(key, true) }
    }
}

// MARK: - Weak message handler (WKUserContentController retains its handlers)

private final class WeakReplyHandler: NSObject, WKScriptMessageHandlerWithReply {
    weak var bridge: BLEBridge?
    init(_ bridge: BLEBridge) { self.bridge = bridge }

    func userContentController(_ controller: WKUserContentController, didReceive message: WKScriptMessage,
                               replyHandler: @escaping (Any?, String?) -> Void) {
        guard let bridge else { replyHandler(nil, "InvalidStateError|Bridge gone"); return }
        bridge.handle(message.body, reply: replyHandler)
    }
}
