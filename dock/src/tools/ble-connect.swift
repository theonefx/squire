import AppKit
import Foundation

final class ConnectorWindow: NSObject, NSApplicationDelegate {
    private let name = NSTextField(string: "")
    private let status = NSTextField(wrappingLabelWithString: "Tap Pair a device in Bluetooth connection on the dock.")
    private var window: NSWindow?
    private var connector: DockConnector?

    func applicationDidFinishLaunching(_ notification: Notification) {
        let size = NSRect(x: 0, y: 0, width: 420, height: 220)
        let window = NSWindow(contentRect: size, styleMask: [.titled, .closable, .miniaturizable],
                              backing: .buffered, defer: false)
        window.title = "Squire Dock Connector"
        window.center()
        let computerName = Host.current().localizedName ?? ""
        name.stringValue = validName(computerName) ? computerName : "Mac"
        let connect = NSButton(title: "Find Squire Dock", target: self, action: #selector(begin(_:)))
        connect.keyEquivalent = "\r"
        let content = NSView(frame: size)
        let stack = NSStackView(views: [NSTextField(labelWithString: "Computer name on the dock"), name, connect, status])
        stack.orientation = .vertical
        stack.alignment = .leading
        stack.spacing = 12
        stack.translatesAutoresizingMaskIntoConstraints = false
        content.addSubview(stack)
        NSLayoutConstraint.activate([
            stack.leadingAnchor.constraint(equalTo: content.leadingAnchor, constant: 24),
            stack.trailingAnchor.constraint(equalTo: content.trailingAnchor, constant: -24),
            stack.topAnchor.constraint(equalTo: content.topAnchor, constant: 24),
            name.widthAnchor.constraint(equalTo: stack.widthAnchor),
            status.widthAnchor.constraint(equalTo: stack.widthAnchor),
        ])
        window.contentView = content
        self.window = window
        window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
    }

    @objc private func begin(_ button: NSButton) {
        guard validName(name.stringValue) else {
            status.stringValue = "Enter 1–24 printable ASCII characters."
            return
        }
        name.isEnabled = false
        button.isEnabled = false
        status.stringValue = "Waiting for macOS Bluetooth access…"
        connector = DockConnector(name: Data(name.stringValue.utf8), onStatus: { [weak self] _, message in
            self?.status.stringValue = message
        }, onLocate: { _, _ in })
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }
}

@main
struct SquireDockConnectorApp {
    static func main() {
        setlinebuf(stdout)
        let arguments = CommandLine.arguments
        if arguments.count == 1 {
            let app = NSApplication.shared
            let delegate = ConnectorWindow()
            app.setActivationPolicy(.regular)
            app.delegate = delegate
            withExtendedLifetime(delegate) { app.run() }
        } else if arguments.count == 2, validName(arguments[1]) {
            let connector = DockConnector(name: Data(arguments[1].utf8), onStatus: { _, message in print(message) },
                                          onLocate: { _, _ in })
            withExtendedLifetime(connector) { RunLoop.main.run() }
        } else {
            print("Usage: SquireDockConnector 'Mac mini' (1–24 printable ASCII characters)")
            exit(2)
        }
    }
}
