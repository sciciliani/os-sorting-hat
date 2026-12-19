import UIKit

enum Config {
    /// The page is served from sombrero://app/ (not file://), like a normal website.
    static let scheme = "sombrero"
    static var startURL: URL { URL(string: "\(scheme)://app/")! }

    /// Same purple as sombrero.html (#1a1026); shown while it loads and under the status bar.
    static let backgroundColor = UIColor(red: 0x1a / 255, green: 0x10 / 255, blue: 0x26 / 255, alpha: 1)
}

/// Native UI strings (Spanish / English, following the phone's language).
enum L {
    static let es = Locale.preferredLanguages.first?.lowercased().hasPrefix("es") ?? false
    static var ok: String { es ? "Aceptar" : "OK" }
    static var cancel: String { es ? "Cancelar" : "Cancel" }
    static var chooseDevice: String { es ? "Elegí tu sombrero" : "Choose your hat" }
    static var searchingHint: String {
        es ? "Buscando…\nEncendé el sombrero y acercá el teléfono." : "Searching…\nTurn the hat on and keep the phone close."
    }
    static var unnamed: String { es ? "Dispositivo sin nombre" : "Unnamed device" }
}
