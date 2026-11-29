// SPDX-License-Identifier: GPL-3.0-or-later
import Combine
import QuartzCore
import SwiftUI
import UIKit

/// M5: the game on the screen. A view backed by a CAMetalLayer, which the Unity engine (through Husk
/// and ANGLE) presents into instead of writing BMP frames, and whose touches go to the engine.
final class GameLayerView: UIView {
    override class var layerClass: AnyClass { CAMetalLayer.self }

    /// One view for the whole session: the engine keeps presenting into its layer after the game
    /// screen is closed, and "Show game" puts the same view back.
    static let shared = GameLayerView(frame: .zero)

    /// Called once, with the layer and its size in pixels, when the view is laid out in landscape
    /// (or, if the screen does not turn, when `reportNow` is called).
    var onReady: ((CAMetalLayer, Int32, Int32) -> Void)?
    private var reported = false
    private var fingers: [ObjectIdentifier: Int32] = [:]
    private var nextFinger: Int32 = 0

    override init(frame: CGRect) {
        super.init(frame: frame)
        isMultipleTouchEnabled = true
        backgroundColor = .black
    }

    required init?(coder: NSCoder) { fatalError("not used") }

    /// The game renders at this share of the screen's pixels; Core Animation scales the drawable up.
    /// Run 119: late drops were the GPU's (the GL worker waiting for drawables), at 2202x1119.
    static let renderScale: CGFloat = 0.85

    override func layoutSubviews() {
        super.layoutSubviews()
        let scale = (window?.screen.scale ?? UIScreen.main.scale) * GameLayerView.renderScale
        contentScaleFactor = scale
        layer.contentsScale = scale
        (layer as? CAMetalLayer)?.drawableSize = CGSize(width: (bounds.width * scale).rounded(), height: (bounds.height * scale).rounded())
        if bounds.width > bounds.height { report() }  // Unity's games are landscape
    }

    /// Hands the layer over in whatever orientation the screen has now.
    func reportNow() { report() }

    private func report() {
        guard !reported, bounds.width > 0, bounds.height > 0, let metal = layer as? CAMetalLayer else { return }
        reported = true
        let scale = contentScaleFactor
        let width = Int32(bounds.width * scale), height = Int32(bounds.height * scale)
        DispatchQueue.main.async { [weak self] in self?.onReady?(metal, width, height) }  // not inside a layout pass
    }

    // Each finger keeps its number from down to up; positions in the layer's pixels, y down.
    private func send(_ touches: Set<UITouch>, phase: Int32) {
        let scale = contentScaleFactor
        for touch in touches {
            let key = ObjectIdentifier(touch)
            let finger: Int32
            if let known = fingers[key] {
                finger = known
            } else {
                finger = nextFinger
                nextFinger = (nextFinger + 1) % 10
                fingers[key] = finger
            }
            let p = touch.location(in: self)
            ub_unity_touch(phase, finger, Float(p.x * scale), Float(p.y * scale))
            if phase == 2 { fingers[key] = nil }
        }
    }

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) { send(touches, phase: 0) }
    override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) { send(touches, phase: 1) }
    override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) { send(touches, phase: 2) }
    override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) { send(touches, phase: 2) }
}

struct GameView: UIViewRepresentable {
    let onReady: (CAMetalLayer, Int32, Int32) -> Void

    func makeUIView(context: Context) -> GameLayerView {
        let view = GameLayerView.shared
        if view.onReady == nil { view.onReady = onReady }
        // If the screen does not turn to landscape (rotation is refused), start in what it has.
        DispatchQueue.main.asyncAfter(deadline: .now() + 2) { view.reportNow() }
        return view
    }

    func updateUIView(_ uiView: GameLayerView, context: Context) {}
}

/// The full-screen game: the view, and a small button back to the probe's log (the game keeps running).
struct GameScreen: View {
    let onReady: (CAMetalLayer, Int32, Int32) -> Void
    let onClose: () -> Void

    var body: some View {
        ZStack(alignment: .topLeading) {
            // Inside the safe area (run 109: menus' close buttons sat under the rounded corners and the
            // Dynamic Island, out of reach); the black background still fills the rest.
            GameView(onReady: onReady)
            HStack(spacing: 6) {
                Button(action: onClose) {
                    Image(systemName: "xmark.circle.fill")
                        .font(.title2)
                        .foregroundStyle(.white.opacity(0.35))
                }
                FPSCounter()
            }
            .padding(10)
        }
        .background(Color.black.ignoresSafeArea())
        .statusBarHidden(true)
        .persistentSystemOverlays(.hidden)
        .onAppear { Orientation.request(.landscape) }
        .onDisappear { Orientation.request(.allButUpsideDown) }
    }
}

/// Frames per second the screen got, over the last half second, from the engine's presents.
struct FPSCounter: View {
    @State private var fps: Double = 0
    @State private var last: (frames: UInt, time: CFTimeInterval) = (0, 0)
    private let timer = Timer.publish(every: 0.5, on: .main, in: .common).autoconnect()

    var body: some View {
        Text(String(format: "%.0f FPS", fps))
            .font(.system(size: 12, weight: .semibold, design: .monospaced))
            .foregroundStyle(.white.opacity(0.8))
            .padding(.horizontal, 6)
            .padding(.vertical, 2)
            .background(.black.opacity(0.45), in: RoundedRectangle(cornerRadius: 4))
            .onReceive(timer) { _ in
                let frames = UInt(ub_unity_frames_presented())
                let now = CACurrentMediaTime()
                if last.time > 0, now > last.time, frames >= last.frames {
                    fps = Double(frames - last.frames) / (now - last.time)
                }
                last = (frames, now)
            }
    }
}

enum Orientation {
    /// Allows only `mask` and turns the screen to it: the app delegate's answer changes first, then
    /// every view controller on screen is told to ask again, then the scene is asked to rotate.
    static func request(_ mask: UIInterfaceOrientationMask) {
        guard let scene = UIApplication.shared.connectedScenes.first(where: { $0 is UIWindowScene }) as? UIWindowScene
        else { return }
        AppDelegate.orientations = mask
        for window in scene.windows {
            var controller = window.rootViewController
            while let current = controller {
                current.setNeedsUpdateOfSupportedInterfaceOrientations()
                controller = current.presentedViewController
            }
        }
        scene.requestGeometryUpdate(.iOS(interfaceOrientations: mask)) { error in
            ProbeLog.write("orientation request refused: \(error.localizedDescription)")
        }
    }
}
