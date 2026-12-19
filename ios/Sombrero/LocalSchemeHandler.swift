import WebKit
import UniformTypeIdentifiers

/// Serves the bundled web pages (Resources/www) under sombrero://app/…
final class LocalSchemeHandler: NSObject, WKURLSchemeHandler {
    private let root: URL

    init(root: URL) {
        self.root = root.standardizedFileURL
    }

    func webView(_ webView: WKWebView, start task: WKURLSchemeTask) {
        guard let url = task.request.url else {
            task.didFailWithError(URLError(.badURL))
            return
        }

        let relative = url.path.trimmingCharacters(in: CharacterSet(charactersIn: "/"))
        var file = root.appendingPathComponent(relative).standardizedFileURL

        // Never serve anything outside the www folder.
        guard file.path == root.path || file.path.hasPrefix(root.path + "/") else {
            respond(task, url: url, status: 403, data: Data("Forbidden".utf8), mime: "text/plain")
            return
        }

        var isDir: ObjCBool = false
        if FileManager.default.fileExists(atPath: file.path, isDirectory: &isDir), isDir.boolValue {
            file.appendPathComponent("index.html")
        }

        guard let data = try? Data(contentsOf: file) else {
            let html = """
            <!doctype html><meta name=viewport content="width=device-width">
            <body style="font-family:-apple-system;background:#1a0f2e;color:#e8d9a0;padding:24px">
            <h2>Page not found</h2><p><code>/\(relative)</code></p>
            <p>sombrero.html was not copied into the app. Check scripts/copy-web.sh.</p>
            """
            respond(task, url: url, status: 404, data: Data(html.utf8), mime: "text/html; charset=utf-8")
            return
        }
        respond(task, url: url, status: 200, data: data, mime: Self.mime(for: file.pathExtension))
    }

    func webView(_ webView: WKWebView, stop task: WKURLSchemeTask) {}

    private func respond(_ task: WKURLSchemeTask, url: URL, status: Int, data: Data, mime: String) {
        let headers = [
            "Content-Type": mime,
            "Content-Length": String(data.count),
            "Cache-Control": "no-cache",
            "Access-Control-Allow-Origin": "*",
        ]
        let response = HTTPURLResponse(url: url, statusCode: status, httpVersion: "HTTP/1.1", headerFields: headers)!
        task.didReceive(response)
        task.didReceive(data)
        task.didFinish()
    }

    static func mime(for ext: String) -> String {
        switch ext.lowercased() {
        case "html", "htm": return "text/html; charset=utf-8"
        case "js", "mjs": return "text/javascript; charset=utf-8"
        case "css": return "text/css; charset=utf-8"
        case "json": return "application/json; charset=utf-8"
        case "svg": return "image/svg+xml"
        case "wasm": return "application/wasm"
        case "txt": return "text/plain; charset=utf-8"
        default: return UTType(filenameExtension: ext)?.preferredMIMEType ?? "application/octet-stream"
        }
    }
}
