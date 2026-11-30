// Scans one page through macOS's ImageCaptureCore framework, the same path
// Image Capture and Preview use, to check the eSCL bridge end to end.
//
//   swift ica-scan-test.swift [output-dir] [dpi]
//
// It looks for a scanner whose name contains "MP560", scans the full
// flatbed, and saves the result into output-dir (default: current dir).

import Foundation
import ImageCaptureCore

let args = CommandLine.arguments
let outDir = URL(fileURLWithPath: args.count > 1 ? args[1] : FileManager.default.currentDirectoryPath)
let dpi = args.count > 2 ? Int(args[2]) ?? 150 : 150

func say(_ s: String) { FileHandle.standardError.write((s + "\n").data(using: .utf8)!) }

final class Tester: NSObject, ICDeviceBrowserDelegate, ICScannerDeviceDelegate {
    let browser = ICDeviceBrowser()
    var scanner: ICScannerDevice?

    func start() {
        browser.delegate = self
        browser.browsedDeviceTypeMask = ICDeviceTypeMask(rawValue:
            ICDeviceTypeMask.scanner.rawValue |
            ICDeviceLocationTypeMask.local.rawValue |
            ICDeviceLocationTypeMask.bonjour.rawValue |
            ICDeviceLocationTypeMask.shared.rawValue)!
        browser.start()
        say("browsing for scanners…")
    }

    func deviceBrowser(_ browser: ICDeviceBrowser, didAdd device: ICDevice, moreComing: Bool) {
        say("found: \(device.name ?? "?") [\(device.transportType ?? "?")]")
        guard scanner == nil, let s = device as? ICScannerDevice,
              (s.name ?? "").contains("MP560") else { return }
        scanner = s
        s.delegate = self
        s.requestOpenSession()
    }

    func deviceBrowser(_ browser: ICDeviceBrowser, didRemove device: ICDevice, moreGoing: Bool) {}
    func didRemove(_ device: ICDevice) { say("device removed"); exit(1) }

    func device(_ device: ICDevice, didOpenSessionWithError error: Error?) {
        if let error = error { say("open session failed: \(error)"); exit(1) }
        say("session open")
    }

    func device(_ device: ICDevice, didCloseSessionWithError error: Error?) {}

    func deviceDidBecomeReady(_ device: ICDevice) {
        guard let s = scanner else { return }
        say("ready; units: \(s.availableFunctionalUnitTypes)")
        s.requestSelect(.flatbed)
    }

    func scannerDevice(_ scanner: ICScannerDevice, didSelect functionalUnit: ICScannerFunctionalUnit, error: Error?) {
        if let error = error { say("select failed: \(error)"); exit(1) }
        guard let fu = functionalUnit as? ICScannerFunctionalUnitFlatbed else { return }
        say("flatbed: \(fu.physicalSize) resolutions \(Array(fu.supportedResolutions))")
        fu.resolution = fu.supportedResolutions.integerGreaterThanOrEqualTo(dpi) ?? fu.supportedResolutions.last ?? 150
        fu.pixelDataType = .RGB
        fu.bitDepth = .depth8Bits
        fu.measurementUnit = .inches
        fu.scanArea = NSRect(x: 0, y: 0, width: fu.physicalSize.width, height: fu.physicalSize.height)
        scanner.transferMode = .fileBased
        scanner.downloadsDirectory = outDir
        scanner.documentName = "ica-test"
        scanner.documentUTI = "public.jpeg"
        say("scanning at \(fu.resolution) dpi…")
        scanner.requestScan()
    }

    func scannerDevice(_ scanner: ICScannerDevice, didScanTo url: URL) {
        say("saved: \(url.path)")
    }

    func scannerDevice(_ scanner: ICScannerDevice, didCompleteScanWithError error: Error?) {
        if let error = error { say("scan failed: \(error)"); exit(1) }
        say("scan complete")
        scanner.requestCloseSession()
        DispatchQueue.main.asyncAfter(deadline: .now() + 1) { exit(0) }
    }
}

let t = Tester()
t.start()
DispatchQueue.main.asyncAfter(deadline: .now() + 300) { say("timed out"); exit(2) }
RunLoop.main.run()
