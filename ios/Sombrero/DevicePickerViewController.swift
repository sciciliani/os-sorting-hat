import UIKit

/// The native equivalent of the browser's Bluetooth device chooser.
final class DevicePickerViewController: UITableViewController, UIAdaptivePresentationControllerDelegate {
    var onSelect: ((String) -> Void)?
    var onCancel: (() -> Void)?

    private struct Item { let id: String; var name: String; var level: Double }
    private var items: [Item] = []
    private var finished = false

    override func viewDidLoad() {
        super.viewDidLoad()
        title = L.chooseDevice
        navigationItem.leftBarButtonItem = UIBarButtonItem(barButtonSystemItem: .cancel, target: self, action: #selector(cancelTapped))
        let spinner = UIActivityIndicatorView(style: .medium)
        spinner.startAnimating()
        navigationItem.rightBarButtonItem = UIBarButtonItem(customView: spinner)
        tableView.register(UITableViewCell.self, forCellReuseIdentifier: "cell")
        updateEmptyState()
    }

    /// Called for every advertisement; only redraws when something visible changed.
    func upsert(id: String, name: String, rssi: Int) {
        let level = Self.level(rssi)
        if let i = items.firstIndex(where: { $0.id == id }) {
            guard items[i].name != name || items[i].level != level else { return }
            items[i].name = name
            items[i].level = level
        } else {
            items.append(Item(id: id, name: name, level: level))
        }
        guard isViewLoaded else { return }
        tableView.reloadData()
        updateEmptyState()
    }

    private static func level(_ rssi: Int) -> Double {
        if rssi >= 127 { return 0 }    // RSSI unavailable
        if rssi >= -60 { return 1 }
        if rssi >= -72 { return 0.75 }
        if rssi >= -85 { return 0.5 }
        return 0.25
    }

    private func updateEmptyState() {
        guard items.isEmpty else { tableView.backgroundView = nil; return }
        let label = UILabel()
        label.text = L.searchingHint
        label.numberOfLines = 0
        label.textAlignment = .center
        label.textColor = .secondaryLabel
        label.font = .preferredFont(forTextStyle: .body)
        tableView.backgroundView = label
    }

    // MARK: Table

    override func tableView(_ tableView: UITableView, numberOfRowsInSection section: Int) -> Int { items.count }

    override func tableView(_ tableView: UITableView, cellForRowAt indexPath: IndexPath) -> UITableViewCell {
        let cell = tableView.dequeueReusableCell(withIdentifier: "cell", for: indexPath)
        let item = items[indexPath.row]
        var content = UIListContentConfiguration.cell()
        content.text = item.name
        content.image = UIImage(systemName: "wand.and.stars")
        content.imageProperties.tintColor = view.tintColor
        cell.contentConfiguration = content
        cell.accessoryView = UIImageView(image: UIImage(systemName: "cellularbars", variableValue: item.level))
        return cell
    }

    override func tableView(_ tableView: UITableView, didSelectRowAt indexPath: IndexPath) {
        guard !finished else { return }
        finished = true
        onSelect?(items[indexPath.row].id)
    }

    @objc private func cancelTapped() {
        guard !finished else { return }
        finished = true
        onCancel?()
    }

    // Swipe-down dismissal counts as cancel.
    func presentationControllerDidDismiss(_ presentationController: UIPresentationController) {
        cancelTapped()
    }
}
