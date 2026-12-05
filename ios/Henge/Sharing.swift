import SwiftUI
import UIKit

/// What a running Mac shares with this device: the Shared folder in Files, and the clipboard. The Mac mounts
/// the folder and follows the clipboard through a small helper (host/share.c, tools/henge-agent.m).
enum Sharing {
    static var folder: URL {
        FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0].appendingPathComponent("Shared", isDirectory: true)
    }

    static let setUpCommand = "curl -s http://10.0.2.4/.henge/install | sh"
    /// Less background work and drawing in macOS (host/share.c, lighten_script), and back.
    static let lightenCommand = "curl -s http://10.0.2.4/.henge/lighten | sh"
    static let unlightenCommand = "curl -s http://10.0.2.4/.henge/unlighten | sh"

    /// Before a Mac starts.
    static func prepare() {
        try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        stageSharedFiles()
        // A Unix socket's path can't be long, so the short temporary folder.
        let socket = (NSTemporaryDirectory() as NSString).appendingPathComponent("s.sock")
        henge_vm_share(folder.path, socket, Bundle.main.path(forResource: "henge-agent", ofType: "gz"))
    }

    /// The App Group container the Send to Mac extension writes into (docs/sharing.md). The extension
    /// cannot write into this app's Documents folder, so files wait here until the app stages them.
    /// Nil when the group entitlement did not survive signing.
    static var groupSharedFolder: URL? {
        FileManager.default.containerURL(forSecurityApplicationGroupIdentifier: "group.com.henge.app.shared")?
            .appendingPathComponent("Shared", isDirectory: true)
    }

    /// A name in `folder` that does not collide with what is already there: "Photo 2.png",
    /// never an overwrite.
    static func uniqueURL(for name: String, in folder: URL) -> URL {
        let base = (name as NSString).deletingPathExtension
        let ext = (name as NSString).pathExtension
        var candidate = folder.appendingPathComponent(name)
        var n = 2
        while FileManager.default.fileExists(atPath: candidate.path) {
            candidate = folder.appendingPathComponent(ext.isEmpty ? "\(base) \(n)" : "\(base) \(n).\(ext)")
            n += 1
        }
        return candidate
    }

    /// Move what the Send to Mac extension left in the group container into Documents/Shared, where
    /// the guest sees it at ~/Henge. Runs before a Mac starts and on a timer while one runs, so files
    /// shared while the Mac is up land without a restart. Half-written ".part" files are left alone:
    /// the extension renames them when the write is done.
    static func stageSharedFiles() {
        guard let staging = groupSharedFolder else { return }
        let fm = FileManager.default
        guard let items = try? fm.contentsOfDirectory(atPath: staging.path) else { return }
        try? fm.createDirectory(at: folder, withIntermediateDirectories: true)
        for name in items where !name.hasPrefix(".") && (name as NSString).pathExtension != "part" {
            let source = staging.appendingPathComponent(name)
            try? fm.moveItem(at: source, to: uniqueURL(for: name, in: folder))
        }
    }

    /// While a session is active, stage every few seconds so a file shared in Split View or
    /// Stage Manager reaches the running Mac without a restart.
    static func stageSharedFilesPeriodically() async {
        while !Task.isCancelled {
            stageSharedFiles()
            try? await Task.sleep(nanoseconds: 5_000_000_000)
        }
    }

    /// The helper asks the server for news at most 25 s apart.
    static var helperRunning: Bool {
        let seen = henge_share_agent_seen()
        return seen >= 0 && seen < 40
    }

    /// What is copied on the Mac is copied here too. The other way needs the system's paste button: iOS
    /// asks for permission whenever an app reads the clipboard on its own.
    static func followMacClipboard() async {
        while !Task.isCancelled {
            if let text = henge_share_take_clipboard() {
                UIPasteboard.general.string = String(cString: text)
                free(text)
            }
            try? await Task.sleep(nanoseconds: 500_000_000)
        }
    }

    /// The device's clipboard, pasted at the Mac's cursor. Reads the pasteboard directly, so iOS asks for
    /// paste permission the first time; the toolbar's Paste button avoids that prompt.
    static func pasteFromDevice() {
        guard let text = UIPasteboard.general.string, !text.isEmpty else { return }
        paste(text)
    }

    /// Text from this device, pasted at the Mac's cursor. Without the helper it is typed, as far as the keyboard can.
    static func paste(_ text: String) {
        Task { @MainActor in
            if helperRunning {
                henge_share_set_clipboard(text)
                try? await Task.sleep(nanoseconds: 800_000_000) // for the helper to put it on the Mac's clipboard
                Keys.chord(Keys.command, "v")
            } else {
                await Keys.typeSlowly(text)
            }
        }
    }

    /// Types the set up command at the Mac's cursor, and stops there: the person using the Mac presses Return.
    /// Henge can't see what has the keyboard, so it must not submit anything by itself. Opening Terminal for them
    /// through Spotlight was tried: when Spotlight was slow the text went to a web search, and it could as easily
    /// have gone to a chat.
    static func typeSetUpCommand() async {
        await Keys.typeSlowly(setUpCommand)
    }
}
