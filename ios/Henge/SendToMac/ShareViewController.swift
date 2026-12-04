import UIKit
import UniformTypeIdentifiers

/// The "Send to Mac" share extension: whatever the user shares from another app lands in the App Group
/// container, and the Henge app stages it into Documents/Shared, which the guest Mac sees at ~/Henge
/// (docs/sharing.md). The extension has a short lifetime and no network access; it only writes files
/// locally and completes. No custom compose UI: it shows a short "Sending…" state and goes away.
final class ShareViewController: UIViewController {

    private static let groupID = "group.com.henge.app.shared"

    private let statusLabel: UILabel = {
        let label = UILabel()
        label.text = "Sending to Mac…"
        label.font = .preferredFont(forTextStyle: .body)
        label.textAlignment = .center
        return label
    }()

    private let spinner = UIActivityIndicatorView(style: .large)

    override func viewDidLoad() {
        super.viewDidLoad()
        view.backgroundColor = .systemBackground
        navigationItem.leftBarButtonItem = UIBarButtonItem(
            barButtonSystemItem: .cancel, target: self, action: #selector(cancelTapped))
        let stack = UIStackView(arrangedSubviews: [spinner, statusLabel])
        stack.axis = .vertical
        stack.spacing = 16
        stack.alignment = .center
        stack.translatesAutoresizingMaskIntoConstraints = false
        view.addSubview(stack)
        NSLayoutConstraint.activate([
            stack.centerXAnchor.constraint(equalTo: view.centerXAnchor),
            stack.centerYAnchor.constraint(equalTo: view.centerYAnchor),
        ])
        spinner.startAnimating()
        Task { await send() }
    }

    @objc private func cancelTapped() {
        extensionContext?.cancelRequest(withError: cancelledError())
    }

    private func send() async {
        guard let context = extensionContext else { return }
        guard let staging = FileManager.default
            .containerURL(forSecurityApplicationGroupIdentifier: Self.groupID)?
            .appendingPathComponent("Shared", isDirectory: true)
        else {
            // The App Group entitlement did not survive signing: there is nowhere to put the files.
            context.cancelRequest(withError: NSError(
                domain: "SendToMac", code: 1,
                userInfo: [NSLocalizedDescriptionKey: "The shared container is unavailable."]))
            return
        }
        do {
            try FileManager.default.createDirectory(at: staging, withIntermediateDirectories: true)
        } catch {
            context.cancelRequest(withError: error)
            return
        }

        var attempted = 0
        var saved = 0
        for item in context.inputItems {
            guard let extensionItem = item as? NSExtensionItem else { continue }
            for provider in extensionItem.attachments ?? [] {
                attempted += 1
                if await save(provider, to: staging) { saved += 1 }
            }
        }
        if attempted > 0 && saved == 0 {
            context.cancelRequest(withError: NSError(
                domain: "SendToMac", code: 2,
                userInfo: [NSLocalizedDescriptionKey: "Nothing could be sent to the Mac."]))
            return
        }
        context.completeRequest(returningItems: [], completionHandler: nil)
    }

    /// One attachment into the staging folder. Returns true when a file landed.
    private func save(_ provider: NSItemProvider, to folder: URL) async -> Bool {
        // 1. A file URL is the best source: the original file, whatever it is.
        if provider.hasItemConformingToTypeIdentifier(UTType.fileURL.identifier),
           let url = try? await loadURL(provider, type: UTType.fileURL.identifier) {
            let name = provider.suggestedName ?? url.lastPathComponent
            return copyFile(at: url, named: name, to: folder)
        }
        // 2. An image with no file: save a PNG. (Photos usually takes branch 1 and keeps the original.)
        if provider.hasItemConformingToTypeIdentifier(UTType.image.identifier),
           let image = try? await loadObject(provider, type: UTType.image.identifier) as? UIImage,
           let png = image.pngData() {
            let name = provider.suggestedName ?? "Image.png"
            return writeData(png, named: name, to: folder)
        }
        // 3. Plain text: save as a .txt named after its first line.
        if provider.hasItemConformingToTypeIdentifier(UTType.plainText.identifier),
           let text = try? await loadObject(provider, type: UTType.plainText.identifier) as? String,
           let data = text.data(using: .utf8) {
            let firstLine = text.split(separator: "\n", maxSplits: 1).first.map(String.init) ?? ""
            let trimmed = String(firstLine.prefix(40)).trimmingCharacters(in: .whitespacesAndNewlines)
            let base = sanitizedFileName(trimmed.isEmpty ? "Shared Text" : trimmed)
            return writeData(data, named: base + ".txt", to: folder)
        }
        return false
    }

    /// Copies a file the provider handed over. The copy goes to a ".part" name first and is renamed
    /// when done, so the app never stages a half-written file into the guest's folder.
    private func copyFile(at source: URL, named name: String, to folder: URL) -> Bool {
        let accessing = source.startAccessingSecurityScopedResource()
        defer { if accessing { source.stopAccessingSecurityScopedResource() } }
        let dest = uniqueURL(for: name, in: folder)
        let temp = dest.appendingPathExtension("part")
        var coordinatorError: NSError?
        var copyError: NSError?
        NSFileCoordinator().coordinate(readingItemAt: source, options: [], error: &coordinatorError) { url in
            do {
                try FileManager.default.copyItem(at: url, to: temp)
            } catch let error as NSError {
                copyError = error
            }
        }
        guard coordinatorError == nil, copyError == nil else {
            try? FileManager.default.removeItem(at: temp)
            return false
        }
        do {
            try FileManager.default.moveItem(at: temp, to: dest)
            return true
        } catch {
            try? FileManager.default.removeItem(at: temp)
            return false
        }
    }

    private func writeData(_ data: Data, named name: String, to folder: URL) -> Bool {
        let dest = uniqueURL(for: name, in: folder)
        let temp = dest.appendingPathExtension("part")
        do {
            try data.write(to: temp, options: .atomic)
            try FileManager.default.moveItem(at: temp, to: dest)
            return true
        } catch {
            try? FileManager.default.removeItem(at: temp)
            return false
        }
    }

    /// A name in `folder` that does not collide with what is already there: "Photo 2.png",
    /// never an overwrite.
    private func uniqueURL(for name: String, in folder: URL) -> URL {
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

    private func sanitizedFileName(_ name: String) -> String {
        let illegal = CharacterSet(charactersIn: "/\\?%*:|\"<>")
        return name.components(separatedBy: illegal).joined(separator: "-")
    }

    private func cancelledError() -> NSError {
        NSError(domain: "SendToMac", code: 0,
                userInfo: [NSLocalizedDescriptionKey: "Cancelled"])
    }

    private func loadURL(_ provider: NSItemProvider, type: String) async throws -> URL {
        let item = try await loadObject(provider, type: type)
        guard let url = item as? URL else {
            throw NSError(domain: "SendToMac", code: 3,
                          userInfo: [NSLocalizedDescriptionKey: "No file URL"])
        }
        return url
    }

    private func loadObject(_ provider: NSItemProvider, type: String) async throws -> Any? {
        try await withCheckedThrowingContinuation { continuation in
            provider.loadItem(forTypeIdentifier: type, options: nil) { item, error in
                if let error {
                    continuation.resume(throwing: error)
                } else {
                    continuation.resume(returning: item)
                }
            }
        }
    }
}
