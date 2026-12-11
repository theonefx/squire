import Darwin
import Foundation

func openControlSocket(_ path: String) -> FileHandle? {
    var address = sockaddr_un()
    let length = MemoryLayout<sockaddr_un>.size
    address.sun_len = UInt8(length)
    address.sun_family = sa_family_t(AF_UNIX)
    let bytes = path.utf8CString
    guard bytes.count <= MemoryLayout.size(ofValue: address.sun_path) else { return nil }
    withUnsafeMutableBytes(of: &address.sun_path) { destination in
        bytes.withUnsafeBytes { destination.copyBytes(from: $0) }
    }

    let fd = socket(AF_UNIX, SOCK_STREAM, 0)
    guard fd >= 0 else { return nil }
    let result = withUnsafePointer(to: &address) {
        $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
            Darwin.connect(fd, $0, socklen_t(length))
        }
    }
    guard result == 0 else {
        close(fd)
        return nil
    }
    return FileHandle(fileDescriptor: fd, closeOnDealloc: true)
}

guard CommandLine.arguments.count == 3, validName(CommandLine.arguments[1]),
      let channel = openControlSocket(CommandLine.arguments[2]) else { exit(2) }

signal(SIGPIPE, SIG_IGN)
@Sendable func send(_ fields: [String: String]) {
    if var message = try? JSONEncoder().encode(fields) {
        message.append(0x0a)
        do {
            try channel.write(contentsOf: message)
        } catch {
            exit(1)
        }
    }
}
var transcription: Task<Void, Never>?
var pendingVoice: (token: String, pcm: Data)?

func queueTranscription(token: String, pcm: Data) {
    let previous = transcription
    transcription = Task.detached {
        await previous?.value
        let result: [String: String]
        do {
            let text = try await transcribeDockVoice(pcm)
            result = ["transcriptToken": token, "transcript": text]
        } catch {
            result = ["transcriptToken": token, "transcriptionError": error.localizedDescription]
        }
        await MainActor.run { send(result) }
    }
}

let connector = DockConnector(name: Data(CommandLine.arguments[1].utf8), onStatus: { status, detail in
    send(["status": status.rawValue, "detail": detail])
}, onLocate: { id, action in
    send(["locate": id, "paneAction": String(action)])
}, onVoice: { thread, token, pcm, timing in
    pendingVoice = (token, pcm)
    var fields = timing
    fields["voiceThread"] = thread
    fields["voiceToken"] = token
    fields["voicePCM"] = pcm.base64EncodedString()
    send(fields)
}, onVoiceDecision: { token, confirmed in
    send(["decisionToken": token, "voiceDecision": confirmed ? "send" : "cancel"])
})

var received = Data()
channel.readabilityHandler = { handle in
    let data = handle.availableData
    if data.isEmpty { exit(0) }
    DispatchQueue.main.async {
        received.append(data)
        while let newline = received.firstIndex(of: 0x0a) {
            let line = received[..<newline]
            if let update = try? JSONDecoder().decode([String: String].self, from: line) {
                if let text = update["snapshot"], let snapshot = Data(base64Encoded: text) {
                    let locating = update["locateSnapshot"].flatMap { Data(base64Encoded: $0) }
                    let dated = update["datedSnapshot"].flatMap { Data(base64Encoded: $0) }
                    connector.setSessions(snapshot, locating: locating, dated: dated)
                } else if let id = update["locate"], let rawResult = update["result"], let result = UInt8(rawResult) {
                    let action = update["paneAction"].flatMap { UInt8($0) } ?? 0
                    connector.setLocateResult(id: id, action: action, result: result)
                } else if let encoded = update["focus"], let focus = Data(base64Encoded: encoded) {
                    connector.setFocus(focus)
                } else if let token = update["voiceAck"] {
                    connector.acknowledgeVoice(token: token, expectsReview: update["transcribe"] == "macos")
                    if let recording = pendingVoice, recording.token == token {
                        pendingVoice = nil
                        if update["transcribe"] == "macos" {
                            queueTranscription(token: token, pcm: recording.pcm)
                        }
                    }
                } else if let token = update["voiceReview"] {
                    connector.setVoiceReview(token: token, text: update["reviewText"], status: update["reviewStatus"])
                }
            }
            received.removeSubrange(...newline)
        }
        if received.count > 64 * 1024 { exit(1) }
    }
}
RunLoop.main.run()
