// SplitContainer (gui.md §2.5, §3.5; U1 AppKit bridge): SwiftUI exposes no split positions, so the main
// browser splits are an NSSplitViewController whose NSSplitView autosaves its divider positions under
// `autosaveName` (UserDefaults "NSSplitView Subview Frames <name>"), per window kind, across launches.
import AppKit
import SwiftUI

/// One pane of a SplitContainer.
public struct SplitPane {
    public var minimum: CGFloat
    public var holdingPriority: Float
    public var canCollapse: Bool
    public var isCollapsed: Bool
    public var content: AnyView
    /// - Parameters:
    ///   - minimum: minimum thickness along the split axis (points).
    ///   - holdingPriority: higher keeps its size when the window resizes (NSLayoutConstraint priorities).
    public init<V: View>(minimum: CGFloat = 80, holdingPriority: Float = 250, canCollapse: Bool = false,
                         isCollapsed: Bool = false, @ViewBuilder content: () -> V) {
        self.minimum = minimum; self.holdingPriority = holdingPriority; self.canCollapse = canCollapse
        self.isCollapsed = isCollapsed; self.content = AnyView(content())
    }
}

public struct SplitContainer: NSViewControllerRepresentable {
    public enum Axis { case horizontal, vertical }   // horizontal = side by side; vertical = stacked
    let axis: Axis
    let autosaveName: String
    let panes: [SplitPane]

    /// - Parameters:
    ///   - axis: `.horizontal` lays panes out left to right, `.vertical` top to bottom.
    ///   - autosaveName: unique per window kind and split (e.g. "browser.main"); positions persist under it.
    public init(_ axis: Axis, autosaveName: String, panes: [SplitPane]) {
        self.axis = axis; self.autosaveName = autosaveName; self.panes = panes
    }

    public func makeNSViewController(context: Context) -> AutosavingSplitViewController {
        let c = AutosavingSplitViewController(autosaveName: autosaveName, vertical: axis == .horizontal)
        c.setPanes(panes)
        return c
    }
    public func updateNSViewController(_ c: AutosavingSplitViewController, context: Context) {
        c.setPanes(panes)
    }
}

/// NSSplitViewController with an autosave name set before its items exist, so the saved frames are restored
/// when the items are added.
public final class AutosavingSplitViewController: NSSplitViewController {
    public let autosaveName: String
    private let vertical: Bool
    private var hosts: [NSHostingController<AnyView>] = []

    public init(autosaveName: String, vertical: Bool) {
        self.autosaveName = autosaveName
        self.vertical = vertical
        super.init(nibName: nil, bundle: nil)
    }
    @available(*, unavailable) required init?(coder: NSCoder) { fatalError("not used") }

    public override func viewDidLoad() {
        splitView.isVertical = vertical
        splitView.dividerStyle = .thin
        splitView.autosaveName = autosaveName
        super.viewDidLoad()
    }

    /// Creates the items on first use; later calls only swap the SwiftUI content.
    public func setPanes(_ panes: [SplitPane]) {
        _ = view   // load
        if hosts.count != panes.count {
            for item in splitViewItems { removeSplitViewItem(item) }
            hosts = panes.map { NSHostingController(rootView: $0.content) }
            for (h, p) in zip(hosts, panes) {
                h.sizingOptions = []
                let item = NSSplitViewItem(viewController: h)
                item.minimumThickness = p.minimum
                item.holdingPriority = NSLayoutConstraint.Priority(p.holdingPriority)
                item.canCollapse = p.canCollapse
                item.isCollapsed = p.isCollapsed
                addSplitViewItem(item)
            }
            // Re-apply the autosave name now that the subviews exist, which restores saved positions.
            splitView.autosaveName = nil
            splitView.autosaveName = autosaveName
        } else {
            for (i, (h, p)) in zip(hosts, panes).enumerated() {
                h.rootView = p.content
                let item = splitViewItems[i]
                if item.canCollapse, item.isCollapsed != p.isCollapsed { item.animator().isCollapsed = p.isCollapsed }
            }
        }
    }

    /// The UserDefaults key AppKit uses for this split's frames.
    public static func defaultsKey(_ name: String) -> String { "NSSplitView Subview Frames \(name)" }
}
