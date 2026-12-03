import SwiftUI
import NextermKit

struct DisplaySessionView<MenuContent: View>: View {
    let session: AppSession
    let menu: MenuContent?
    @State private var state: FlowState<ConnectionState>

    init(session: AppSession, @ViewBuilder menu: () -> MenuContent) {
        self.session = session
        self.menu = menu()
        _state = State(initialValue: FlowState(session.connectionState, or: ConnectionState.connecting))
    }

    var body: some View {
        ZStack {
            Color.black.ignoresSafeArea()
            if let display = session.display { RemoteDisplay(display: display, viewOnly: session.isViewOnly, menu: menu) }
        }
        .overlay(alignment: .bottomLeading) {
            if let message = session.viewOnlyMessage { ViewOnlyBanner(text: message) }
        }
        .overlay {
            if state.value == ConnectionState.disconnected {
                SessionStateOverlay(session: session, state: state.value, ready: false)
            }
        }
    }
}

extension DisplaySessionView where MenuContent == EmptyView {
    init(session: AppSession) {
        self.session = session
        self.menu = nil
        _state = State(initialValue: FlowState(session.connectionState, or: ConnectionState.connecting))
    }
}

private struct RemoteDisplay<MenuContent: View>: View {
    let display: DisplaySession
    let viewOnly: Bool
    let menu: MenuContent?
    @State private var hasFrame: FlowState<Bool>
    @State private var error: FlowState<String?>
    @State private var ctrl: FlowState<Bool>
    @State private var alt: FlowState<Bool>
    @State private var shift: FlowState<Bool>
    @State private var clipboard: FlowState<RemoteClipboard?>
    @State private var seenClipboard: Int32 = 0
    @State private var mouse: MouseMode
    @State private var bottom: CGFloat = 0
    @State private var keysTop: CGFloat = 0
    @Environment(\.displayScale) private var displayScale
    @State private var text = ""
    @FocusState private var typing: Bool

    init(display: DisplaySession, viewOnly: Bool, menu: MenuContent?) {
        self.display = display
        self.viewOnly = viewOnly
        self.menu = menu
        let state = display.viewport.state
        _hasFrame = State(initialValue: FlowState(state.hasFrame, or: false))
        _error = State(initialValue: FlowState(state.error, or: nil as String?))
        _ctrl = State(initialValue: FlowState(state.keyboard.ctrl, or: false))
        _alt = State(initialValue: FlowState(state.keyboard.alt, or: false))
        _shift = State(initialValue: FlowState(state.keyboard.shift, or: false))
        _clipboard = State(initialValue: FlowState(state.clipboard, or: nil as RemoteClipboard?))
        _seenClipboard = State(initialValue: (state.clipboard.value as? RemoteClipboard)?.serial ?? 0)
        _mouse = State(initialValue: display.viewport.mouseMode)
    }

    private var viewport: DisplayViewport { display.viewport }
    private var kb: DisplayKeyboard { viewport.state.keyboard }

    var body: some View {
        ZStack {
            ZStack {
                DisplayCanvasView(viewport: viewport).ignoresSafeArea(.container, edges: [.horizontal, .top])
                if !viewOnly { keyInput }
                if !hasFrame.value && error.value == nil { ConnectionLoader() }
            }
            .overlay(alignment: .top) {
                if hasFrame.value {
                    FloatingToolbar(menu: menu, writable: !viewOnly, typing: typing, mouse: mouse,
                                    onKeyboard: { typing.toggle() }, onMode: toggleMode, onFit: { viewport.fit() })
                }
            }
            .background { GeometryReader { g in Color.clear.onChange(of: g.frame(in: .global).maxY, initial: true) { _, y in bottom = y } } }
            .ignoresSafeArea(.keyboard)
        }
        .overlay(alignment: .bottom) {
            if hasFrame.value && typing && !viewOnly {
                keys.background { GeometryReader { g in Color.clear.onChange(of: g.frame(in: .global).minY, initial: true) { _, y in keysTop = y } } }
            }
        }
        .onChange(of: keysTop) { updateObscured() }
        .onChange(of: typing) { updateObscured() }
        .onChange(of: clipboard.value?.serial) { _, serial in
            guard let clip = clipboard.value, let serial, serial > seenClipboard else { return }
            seenClipboard = serial
            UIPasteboard.general.string = clip.text
        }
        .errorAlert(error.value.map { "Error: \($0)" }) { viewport.state.clearError() }
    }

    private func toggleMode() {
        mouse = mouse == .direct ? .virtualMouse : .direct
        viewport.mouseMode = mouse
    }

    private func updateObscured() {
        let obscured = typing && keysTop > 0 ? max(0, bottom - keysTop) : 0
        viewport.setObscuredBottom(pixels: Float(obscured * displayScale))
    }

    private var keys: some View {
        HStack(spacing: 0) {
            Button("Hide Keyboard", systemImage: "keyboard.chevron.compact.down") { typing = false }
                .buttonStyle(KeyCapStyle())
                .padding(.leading, 8).padding(.trailing, 6)
            ScrollView(.horizontal, showsIndicators: false) {
                HStack(spacing: 6) {
                    Button("CTRL") { kb.toggleCtrl() }.buttonStyle(KeyCapStyle(active: ctrl.value))
                    Button("ALT") { kb.toggleAlt() }.buttonStyle(KeyCapStyle(active: alt.value))
                    Button("SHIFT") { kb.toggleShift() }.buttonStyle(KeyCapStyle(active: shift.value))
                    ForEach(Keysym.shared.toolbar, id: \.label) { k in
                        Button(k.label.uppercased()) { kb.sendKeyPress(keysym: k.keysym) }
                            .buttonStyle(KeyCapStyle())
                            .buttonRepeatBehavior(.enabled)
                    }
                    Button("CTRL+ALT+DEL") { kb.sendCtrlAltDel() }.buttonStyle(KeyCapStyle())
                }
                .padding(.horizontal, 2).padding(.trailing, 8)
            }
        }
        .labelStyle(.iconOnly)
        .padding(.vertical, 7)
        .background(NX.surface)
        .hairline(.top)
    }

    private var keyInput: some View {
        TextField("", text: $text)
            .focused($typing)
            .textInputAutocapitalization(.never)
            .autocorrectionDisabled()
            .frame(width: 1, height: 1)
            .opacity(0.01)
            .accessibilityHidden(true)
            .onChange(of: text) { _, t in kb.onTextFieldChanged(text: t) }
            .onSubmit {
                kb.sendKeyPress(keysym: Keysym.shared.ENTER)
                kb.resetTextField()
                text = ""
                typing = true
            }
    }
}

private struct FloatingToolbar<MenuContent: View>: View {
    let menu: MenuContent?
    let writable: Bool
    let typing: Bool
    let mouse: MouseMode
    let onKeyboard: () -> Void
    let onMode: () -> Void
    let onFit: () -> Void
    @State private var offset = CGSize.zero
    @State private var dragStart = CGSize.zero

    var body: some View {
        pill
            .offset(offset)
            .padding(.top, 10)
    }

    private var pill: some View {
        HStack(spacing: 2) {
            if let menu {
                Menu { menu } label: {
                    NextermMark().fill(accentFill).frame(width: 22, height: 16).frame(width: 44, height: 44).contentShape(Rectangle())
                }
                .accessibilityLabel("Session menu")
                Rectangle().fill(.white.opacity(0.18)).frame(width: 1, height: 22)
            }
            if writable {
                ToolbarButton(symbol: typing ? "keyboard.chevron.compact.down" : "keyboard", label: typing ? "Hide keyboard" : "Show keyboard", active: typing, action: onKeyboard)
                ToolbarButton(symbol: mouse == .direct ? "hand.tap" : "computermouse", label: mouse == .direct ? "Switch to mouse mode" : "Switch to touch mode", active: false, action: onMode)
            }
            ToolbarButton(symbol: "arrow.up.left.and.arrow.down.right", label: "Fit to screen", active: false, action: onFit)
        }
        .padding(.horizontal, 6)
        .frame(height: 48)
        .foregroundStyle(.white)
        .background(Color(hex: 0x1B2027).opacity(0.9), in: Capsule())
        .overlay { Capsule().strokeBorder(.white.opacity(0.12)) }
        .shadow(color: .black.opacity(0.35), radius: 8, y: 3)
        .gesture(
            DragGesture(minimumDistance: 6)
                .onChanged { offset = CGSize(width: dragStart.width + $0.translation.width, height: max(0, dragStart.height + $0.translation.height)) }
                .onEnded { _ in dragStart = offset }
        )
    }
}

private struct ToolbarButton: View {
    let symbol: String
    let label: String
    let active: Bool
    let action: () -> Void

    var body: some View {
        Button(action: action) {
            Image(systemName: symbol)
                .font(.system(size: 18, weight: .semibold))
                .frame(width: 40, height: 40)
                .background(active ? AnyShapeStyle(accentFill) : AnyShapeStyle(.clear), in: Circle())
                .contentShape(Circle())
        }
        .buttonStyle(.plain)
        .accessibilityLabel(label)
    }
}

private struct DisplayCanvasView: UIViewControllerRepresentable {
    let viewport: DisplayViewport
    func makeUIViewController(context: Context) -> UIViewController {
        DisplayViewControllerKt.DisplayViewController(viewport: viewport)
    }
    func updateUIViewController(_ vc: UIViewController, context: Context) {}
}
