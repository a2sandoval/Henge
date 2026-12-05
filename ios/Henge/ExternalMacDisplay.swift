import SwiftUI

/// The accessory only presents the existing Mac's pixels. It never owns or
/// starts a VM, and hardware input continues through the phone's SessionView.
struct ExternalMacDisplay: View {
    let presentation: MacPresentation
    /// The id this display's view connects to the router under; a display scene passes its own.
    var surface = UUID()

    var body: some View {
        GeometryReader { geometry in
            let aspect = presentation.aspect
            let width = min(geometry.size.width, geometry.size.height * aspect)
            BootDisplay(display: presentation.display, role: .external, surface: surface)
                .frame(width: width, height: width / aspect)
                .frame(maxWidth: .infinity, maxHeight: .infinity)
        }
        .background(.black)
        .ignoresSafeArea()
        .allowsHitTesting(false)
        .preferredColorScheme(.dark)
    }
}

/// Puts the session's Mac on an external display. iOS 27 delivers that scene only to this
/// accessory; earlier iOS connects it to ExternalDisplaySceneDelegate (LegacyExternalDisplay),
/// which is told about the session either way and acts only where iOS gives it scenes.
struct ExternalMacDisplayModifier: ViewModifier {
    let presentation: MacPresentation

    @ViewBuilder
    func body(content: Content) -> some View {
        let session = content
            .onAppear { LegacyExternalDisplay.shared.begin(presentation) }
            .onDisappear { LegacyExternalDisplay.shared.end(presentation) }
        // sceneAccessory / ExternalNonInteractiveAccessory are iOS 27-only and
        // absent from the Xcode 26 SDK, so a runtime #available check is not
        // enough — the compiler needs this guard to skip the code entirely.
        // The guard keys on the compiler, which tracks the SDK: Xcode 27.x ships
        // Swift 6.4, but Xcode 26.4-26.6 already ship Swift 6.3 (26.6 = 6.3.3)
        // with the iOS 26.x SDK, so `compiler(>=6.3)` is true there and does NOT
        // skip this code (upstream's 96f430a used 6.3, written when Xcode 27 was
        // assumed to be 6.3; the Nov 7 merge then dropped the guard, which broke
        // the Xcode 26.6 build in CI run #12).
        #if compiler(>=6.4)
        if #available(iOS 27.0, *) { // the compiler requires this to call the iOS 27 sceneAccessory API
            session.sceneAccessory {
                ExternalNonInteractiveAccessory {
                    ExternalMacDisplay(presentation: presentation)
                }
            }
        } else {
            session
        }
        #else
        session
        #endif
    }
}
