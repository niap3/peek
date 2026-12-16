// Peek for macOS — ultra-fast native ScreenCaptureKit + VideoToolbox H.264 screen recorder.
//
// Cmd+Shift+R -> instant translucent live overlay (<2ms), drag an area (or Return / click
// for whole screen) -> GPU ScreenCaptureKit capture + hardware VideoToolbox H.264 +
// independent System Audio & Microphone toggles (mixed cleanly into one 48kHz AAC track) ->
// Cmd+Shift+R stops, finalizes fragmented MP4 (~20ms), and copies the file straight to
// the clipboard for Cmd+V.
//
// Zero external dependencies; builds with Apple Command Line Tools (`mac/build.sh`).

import AppKit
import AVFoundation
import Carbon.HIToolbox
import CoreAudio
import CoreGraphics
import CoreMedia
import Foundation
import QuartzCore
import ScreenCaptureKit

// MARK: - Logging & Timing

final class Logger {
    static let shared = Logger()
    private let queue = DispatchQueue(label: "peek.log")
    private let logURL: URL
    private let df: ISO8601DateFormatter

    private init() {
        let dir = FileManager.default.urls(for: .libraryDirectory, in: .userDomainMask).first?
            .appendingPathComponent("Logs", isDirectory: true)
            ?? FileManager.default.temporaryDirectory
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        logURL = dir.appendingPathComponent("Peek.log")
        df = ISO8601DateFormatter()
        df.formatOptions = [.withInternetDateTime, .withFractionalSeconds]
    }

    func log(_ message: String) {
        let line = "\(df.string(from: Date())) \(message)\n"
        queue.async { [logURL] in
            guard let data = line.data(using: .utf8) else { return }
            if FileManager.default.fileExists(atPath: logURL.path),
               let fh = try? FileHandle(forWritingTo: logURL) {
                defer { try? fh.close() }
                _ = try? fh.seekToEnd()
                try? fh.write(contentsOf: data)
            } else {
                try? data.write(to: logURL)
            }
        }
    }
}

@inline(__always)
func nowMs() -> Double {
    Double(DispatchTime.now().uptimeNanoseconds) / 1_000_000.0
}

// MARK: - Recording Folder & File Naming

func recordingsFolder() -> URL {
    let movies = FileManager.default.urls(for: .moviesDirectory, in: .userDomainMask).first
        ?? FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent("Movies")
    let dir = movies.appendingPathComponent("Peek", isDirectory: true)
    try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
    return dir
}

func nextRecordingURL() -> URL {
    let dir = recordingsFolder()
    let fmt = DateFormatter()
    fmt.dateFormat = "yyyy-MM-dd 'at' HH.mm.ss"
    let stem = "Peek \(fmt.string(from: Date()))"
    var url = dir.appendingPathComponent("\(stem).mp4")
    var dup = 2
    while FileManager.default.fileExists(atPath: url.path) && dup < 100 {
        url = dir.appendingPathComponent("\(stem) (\(dup)).mp4")
        dup += 1
    }
    return url
}

// MARK: - Display Helpers

extension NSScreen {
    var displayID: CGDirectDisplayID {
        (deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)
            .map { CGDirectDisplayID($0.uint32Value) } ?? CGMainDisplayID()
    }

    var refreshHz: Int {
        let hz = maximumFramesPerSecond
        return hz > 0 ? hz : 60
    }
}

func screenContaining(point: NSPoint) -> NSScreen {
    NSScreen.screens.first { NSMouseInRect(point, $0.frame, false) }
        ?? NSScreen.main
        ?? NSScreen.screens[0]
}

// MARK: - Real-Time 48kHz Stereo Float32 Audio Mixer (System Audio + Mic)

final class AudioMixer {
    private let sampleRate: Int64 = 48000
    private let maxRingFloats = 4800 * 2 // 100ms cap
    private var sysRing: [Float] = []
    private var micRing: [Float] = []
    private var emittedFrames: Int64 = 0
    private var startPTS: CMTime = .invalid
    private var formatDesc: CMAudioFormatDescription?

    init() {
        var asbd = AudioStreamBasicDescription(
            mSampleRate: 48000,
            mFormatID: kAudioFormatLinearPCM,
            mFormatFlags: kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
            mBytesPerPacket: 8,
            mFramesPerPacket: 1,
            mBytesPerFrame: 8,
            mChannelsPerFrame: 2,
            mBitsPerChannel: 32,
            mReserved: 0
        )
        CMAudioFormatDescriptionCreate(
            allocator: kCFAllocatorDefault,
            asbd: &asbd,
            layoutSize: 0,
            layout: nil,
            magicCookieSize: 0,
            magicCookie: nil,
            extensions: nil,
            formatDescriptionOut: &formatDesc
        )
    }

    func setStartPTSIfNeeded(_ pts: CMTime) {
        if !startPTS.isValid {
            startPTS = pts
        }
    }

    func push(sampleBuffer: CMSampleBuffer, isMic: Bool) {
        guard let fmt = CMSampleBufferGetFormatDescription(sampleBuffer),
              let asbdPtr = CMAudioFormatDescriptionGetStreamBasicDescription(fmt) else { return }
        let asbd = asbdPtr.pointee
        let numFrames = CMSampleBufferGetNumSamples(sampleBuffer)
        guard numFrames > 0 else { return }

        var blockBuffer: CMBlockBuffer?
        var ablSize = 0
        CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
            sampleBuffer,
            bufferListSizeNeededOut: &ablSize,
            bufferListOut: nil,
            bufferListSize: 0,
            blockBufferAllocator: nil,
            blockBufferMemoryAllocator: nil,
            flags: 0,
            blockBufferOut: nil
        )
        guard ablSize > 0 else { return }

        let rawABL = UnsafeMutableRawPointer.allocate(byteCount: ablSize, alignment: MemoryLayout<AudioBufferList>.alignment)
        defer { rawABL.deallocate() }
        let ablPtr = rawABL.assumingMemoryBound(to: AudioBufferList.self)

        let status = CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
            sampleBuffer,
            bufferListSizeNeededOut: nil,
            bufferListOut: ablPtr,
            bufferListSize: ablSize,
            blockBufferAllocator: kCFAllocatorDefault,
            blockBufferMemoryAllocator: kCFAllocatorDefault,
            flags: kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment,
            blockBufferOut: &blockBuffer
        )
        guard status == noErr else { return }

        let buffers = UnsafeMutableAudioBufferListPointer(ablPtr)
        let isFloat = (asbd.mFormatFlags & kAudioFormatFlagIsFloat) != 0
        let isNonInterleaved = (asbd.mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0
        let channels = Int(asbd.mChannelsPerFrame)

        var stereo = [Float]()
        stereo.reserveCapacity(numFrames * 2)

        if isFloat && asbd.mBitsPerChannel == 32 {
            if isNonInterleaved {
                guard let b0 = buffers.first?.mData?.assumingMemoryBound(to: Float.self) else { return }
                let b1 = (buffers.count > 1 ? buffers[1].mData : buffers[0].mData)?.assumingMemoryBound(to: Float.self) ?? b0
                for i in 0..<numFrames {
                    stereo.append(b0[i])
                    stereo.append(b1[i])
                }
            } else {
                guard let b0 = buffers.first?.mData?.assumingMemoryBound(to: Float.self) else { return }
                for i in 0..<numFrames {
                    let l = b0[i * max(1, channels)]
                    let r = channels > 1 ? b0[i * channels + 1] : l
                    stereo.append(l)
                    stereo.append(r)
                }
            }
        } else if !isFloat && asbd.mBitsPerChannel == 16 {
            guard let b0 = buffers.first?.mData?.assumingMemoryBound(to: Int16.self) else { return }
            for i in 0..<numFrames {
                let l = Float(b0[i * max(1, channels)]) / 32768.0
                let r = channels > 1 ? Float(b0[i * channels + 1]) / 32768.0 : l
                stereo.append(l)
                stereo.append(r)
            }
        } else {
            return
        }

        if isMic {
            micRing.append(contentsOf: stereo)
            if micRing.count > maxRingFloats {
                micRing.removeFirst(micRing.count - maxRingFloats)
            }
        } else {
            sysRing.append(contentsOf: stereo)
            if sysRing.count > maxRingFloats {
                sysRing.removeFirst(sysRing.count - maxRingFloats)
            }
        }
    }

    func popMixedSampleBuffer(upToPTS currentPTS: CMTime) -> CMSampleBuffer? {
        guard startPTS.isValid, let fmtDesc = formatDesc else { return nil }
        let elapsedSec = CMTimeGetSeconds(CMTimeSubtract(currentPTS, startPTS))
        guard elapsedSec > 0 else { return nil }
        let targetFrames = Int64(elapsedSec * Double(sampleRate))
        let deficit = targetFrames - emittedFrames
        guard deficit >= 480 else { return nil } // >= 10ms chunk

        let count = Int(min(deficit, 4800))
        var mixed = [Float](repeating: 0, count: count * 2)

        let sysAvail = sysRing.count / 2
        let micAvail = micRing.count / 2
        let sysTake = min(count, sysAvail)
        let micTake = min(count, micAvail)

        for i in 0..<count {
            let sL = i < sysTake ? sysRing[i * 2] : 0
            let sR = i < sysTake ? sysRing[i * 2 + 1] : 0
            let mL = i < micTake ? micRing[i * 2] : 0
            let mR = i < micTake ? micRing[i * 2 + 1] : 0
            mixed[i * 2] = softLimit(sL + mL)
            mixed[i * 2 + 1] = softLimit(sR + mR)
        }
        if sysTake > 0 { sysRing.removeFirst(sysTake * 2) }
        if micTake > 0 { micRing.removeFirst(micTake * 2) }

        let pts = CMTimeAdd(startPTS, CMTime(value: emittedFrames, timescale: CMTimeScale(sampleRate)))
        emittedFrames += Int64(count)

        let byteCount = mixed.count * MemoryLayout<Float>.size
        var blockBuf: CMBlockBuffer?
        let s1 = CMBlockBufferCreateWithMemoryBlock(
            allocator: kCFAllocatorDefault,
            memoryBlock: nil,
            blockLength: byteCount,
            blockAllocator: kCFAllocatorDefault,
            customBlockSource: nil,
            offsetToData: 0,
            dataLength: byteCount,
            flags: 0,
            blockBufferOut: &blockBuf
        )
        guard s1 == kCMBlockBufferNoErr, let bb = blockBuf else { return nil }

        let s2 = mixed.withUnsafeBytes { rawPtr -> OSStatus in
            guard let base = rawPtr.baseAddress else { return -1 }
            return CMBlockBufferReplaceDataBytes(with: base, blockBuffer: bb, offsetIntoDestination: 0, dataLength: byteCount)
        }
        guard s2 == kCMBlockBufferNoErr else { return nil }

        var outBuf: CMSampleBuffer?
        let s3 = CMAudioSampleBufferCreateReadyWithPacketDescriptions(
            allocator: kCFAllocatorDefault,
            dataBuffer: bb,
            formatDescription: fmtDesc,
            sampleCount: count,
            presentationTimeStamp: pts,
            packetDescriptions: nil,
            sampleBufferOut: &outBuf
        )
        return (s3 == noErr) ? outBuf : nil
    }

    @inline(__always)
    private func softLimit(_ v: Float) -> Float {
        if v > 0.92 { return 0.92 + 0.08 * tanh((v - 0.92) / 0.08) }
        if v < -0.92 { return -0.92 + 0.08 * tanh((v + 0.92) / 0.08) }
        return v
    }
}

// MARK: - Capture Engine (ScreenCaptureKit + VideoToolbox Hardware H.264 + System Audio + Mic)

final class PeekRecorder: NSObject, SCStreamOutput, SCStreamDelegate, AVCaptureAudioDataOutputSampleBufferDelegate {
    private let videoQueue = DispatchQueue(label: "peek.video", qos: .userInteractive)
    private let audioQueue = DispatchQueue(label: "peek.audio", qos: .userInteractive)
    private let stateLock = NSLock()

    private var stream: SCStream?
    private var micSession: AVCaptureSession?
    private var writer: AVAssetWriter?
    private var videoInput: AVAssetWriterInput?
    private var audioInput: AVAssetWriterInput?

    private var recordSystemAudio = true
    private var recordMic = true
    private var useMixer = false
    private let mixer = AudioMixer()

    private var sessionStarted = false
    private var isStopping = false
    private var videoFrames: Int = 0
    private var audioBuffers: Int = 0
    private var outputURL: URL
    private var tStartMs: Double = 0
    private var tStopMs: Double = 0

    var onError: ((String) -> Void)?

    init(outputURL: URL) {
        self.outputURL = outputURL
        super.init()
    }

    func start(
        content: SCShareableContent,
        screen: NSScreen,
        screenRectAppKit: NSRect,
        fps: Int,
        wantSystemAudio: Bool,
        wantMic: Bool
    ) async throws {
        tStartMs = nowMs()
        recordSystemAudio = wantSystemAudio
        recordMic = wantMic

        let dispID = screen.displayID
        guard let scDisplay = content.displays.first(where: { $0.displayID == dispID })
            ?? content.displays.first else {
            throw NSError(domain: "Peek", code: 1, userInfo: [NSLocalizedDescriptionKey: "Display not found"])
        }

        let sf = screen.frame
        let clamped = screenRectAppKit.intersection(sf)
        guard clamped.width >= 16, clamped.height >= 16 else {
            throw NSError(domain: "Peek", code: 2, userInfo: [NSLocalizedDescriptionKey: "Selected area too small"])
        }

        let scale = screen.backingScaleFactor
        let pixelW = max(16, Int((clamped.width * scale).rounded()) & ~1)
        let pixelH = max(16, Int((clamped.height * scale).rounded()) & ~1)

        let localX = clamped.origin.x - sf.origin.x
        let localYTop = (sf.origin.y + sf.height) - (clamped.origin.y + clamped.height)
        let sourceRect = CGRect(x: localX, y: localYTop, width: clamped.width, height: clamped.height)

        let myPid = ProcessInfo.processInfo.processIdentifier
        let excludedApps = content.applications.filter { $0.processID == myPid }
        let filter = SCContentFilter(display: scDisplay, excludingApplications: excludedApps, exceptingWindows: [])

        // Start mic capture session if requested (and mic device + permission available)
        var micActive = false
        if wantMic {
            micActive = startMicCapture()
        }
        recordMic = micActive
        let anyAudio = recordSystemAudio || recordMic
        useMixer = recordSystemAudio && recordMic

        let config = SCStreamConfiguration()
        config.width = pixelW
        config.height = pixelH
        config.sourceRect = sourceRect
        config.scalesToFit = false
        config.showsCursor = true
        config.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange // native GPU NV12
        config.colorSpaceName = CGColorSpace.sRGB
        config.minimumFrameInterval = CMTime(value: 1, timescale: CMTimeScale(fps))
        config.queueDepth = 6
        config.capturesAudio = recordSystemAudio
        config.excludesCurrentProcessAudio = true
        config.sampleRate = 48000
        config.channelCount = 2

        let aw = try AVAssetWriter(outputURL: outputURL, fileType: .mp4)
        aw.movieFragmentInterval = CMTime(seconds: 2, preferredTimescale: 600)

        let pixelsPerSec = Double(pixelW) * Double(pixelH) * Double(fps)
        let targetBitrate = Int(min(40_000_000.0, max(4_000_000.0, pixelsPerSec / 12.0)))

        let videoSettings: [String: Any] = [
            AVVideoCodecKey: AVVideoCodecType.h264,
            AVVideoWidthKey: pixelW,
            AVVideoHeightKey: pixelH,
            AVVideoColorPropertiesKey: [
                AVVideoColorPrimariesKey: AVVideoColorPrimaries_ITU_R_709_2,
                AVVideoTransferFunctionKey: AVVideoTransferFunction_ITU_R_709_2,
                AVVideoYCbCrMatrixKey: AVVideoYCbCrMatrix_ITU_R_709_2
            ],
            AVVideoCompressionPropertiesKey: [
                AVVideoAverageBitRateKey: targetBitrate,
                AVVideoExpectedSourceFrameRateKey: fps,
                AVVideoMaxKeyFrameIntervalKey: fps * 2,
                AVVideoProfileLevelKey: AVVideoProfileLevelH264HighAutoLevel,
                AVVideoAllowFrameReorderingKey: false
            ]
        ]
        let vIn = AVAssetWriterInput(mediaType: .video, outputSettings: videoSettings)
        vIn.expectsMediaDataInRealTime = true
        guard aw.canAdd(vIn) else {
            throw NSError(domain: "Peek", code: 3, userInfo: [NSLocalizedDescriptionKey: "Cannot add H.264 video input"])
        }
        aw.add(vIn)

        var aIn: AVAssetWriterInput?
        if anyAudio {
            let audioSettings: [String: Any] = [
                AVFormatIDKey: kAudioFormatMPEG4AAC,
                AVSampleRateKey: 48000,
                AVNumberOfChannelsKey: 2,
                AVEncoderBitRateKey: 192_000
            ]
            let input = AVAssetWriterInput(mediaType: .audio, outputSettings: audioSettings)
            input.expectsMediaDataInRealTime = true
            if aw.canAdd(input) {
                aw.add(input)
                aIn = input
            }
        }

        guard aw.startWriting() else {
            throw aw.error ?? NSError(domain: "Peek", code: 4, userInfo: [NSLocalizedDescriptionKey: "AVAssetWriter failed to start"])
        }

        self.writer = aw
        self.videoInput = vIn
        self.audioInput = aIn

        let scStream = SCStream(filter: filter, configuration: config, delegate: self)
        try scStream.addStreamOutput(self, type: .screen, sampleHandlerQueue: videoQueue)
        if recordSystemAudio {
            try scStream.addStreamOutput(self, type: .audio, sampleHandlerQueue: audioQueue)
        }
        self.stream = scStream

        try await scStream.startCapture()
        Logger.shared.log(String(format: "live in %.1fms (%dx%d %dfps sys=%d mic=%d)",
                                 nowMs() - tStartMs, pixelW, pixelH, fps,
                                 recordSystemAudio ? 1 : 0, recordMic ? 1 : 0))
    }

    private func startMicCapture() -> Bool {
        guard let device = AVCaptureDevice.default(for: .audio),
              let input = try? AVCaptureDeviceInput(device: device) else {
            Logger.shared.log("no microphone available")
            return false
        }
        let session = AVCaptureSession()
        session.beginConfiguration()
        guard session.canAddInput(input) else { return false }
        session.addInput(input)

        let output = AVCaptureAudioDataOutput()
        output.audioSettings = [
            AVFormatIDKey: kAudioFormatLinearPCM,
            AVSampleRateKey: 48000,
            AVNumberOfChannelsKey: 2,
            AVLinearPCMBitDepthKey: 32,
            AVLinearPCMIsFloatKey: true,
            AVLinearPCMIsNonInterleaved: false
        ]
        output.setSampleBufferDelegate(self, queue: audioQueue)
        guard session.canAddOutput(output) else { return false }
        session.addOutput(output)
        session.commitConfiguration()
        session.startRunning()
        micSession = session
        return true
    }

    func stop() async -> (URL?, String?) {
        tStopMs = nowMs()
        stateLock.lock()
        isStopping = true
        stateLock.unlock()

        if let ms = micSession {
            ms.stopRunning()
            micSession = nil
        }
        if let scStream = stream {
            try? await scStream.stopCapture()
            stream = nil
        }

        await withCheckedContinuation { (cont: CheckedContinuation<Void, Never>) in
            videoQueue.async {
                self.audioQueue.async {
                    cont.resume()
                }
            }
        }

        guard let aw = writer else { return (nil, "No active writer") }
        let started = sessionStarted
        let frames = videoFrames
        let abufs = audioBuffers

        if !started || frames == 0 {
            aw.cancelWriting()
            try? FileManager.default.removeItem(at: outputURL)
            writer = nil
            return (nil, "No frames captured")
        }

        videoInput?.markAsFinished()
        audioInput?.markAsFinished()

        let tFin0 = nowMs()
        await withCheckedContinuation { (cont: CheckedContinuation<Void, Never>) in
            aw.finishWriting {
                cont.resume()
            }
        }
        let finMs = nowMs() - tFin0
        let totalStopMs = nowMs() - tStopMs
        let status = aw.status
        let err = aw.error?.localizedDescription
        writer = nil
        videoInput = nil
        audioInput = nil

        Logger.shared.log(String(format: "finalize=%.1fms stop_to_disk=%.1fms frames=%d audio=%d",
                                 finMs, totalStopMs, frames, abufs))

        if status == .completed {
            return (outputURL, nil)
        } else {
            return (nil, err ?? "Failed to finalize MP4")
        }
    }

    // MARK: SCStreamOutput

    func stream(_ stream: SCStream, didOutputSampleBuffer sampleBuffer: CMSampleBuffer, of type: SCStreamOutputType) {
        guard CMSampleBufferIsValid(sampleBuffer), CMSampleBufferDataIsReady(sampleBuffer) else { return }

        stateLock.lock()
        if isStopping {
            stateLock.unlock()
            return
        }
        guard let aw = writer, aw.status == .writing else {
            stateLock.unlock()
            return
        }

        switch type {
        case .screen:
            guard let attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, createIfNecessary: false) as? [[SCStreamFrameInfo: Any]],
                  let statusRaw = attachments.first?[.status] as? Int,
                  statusRaw == SCFrameStatus.complete.rawValue else {
                stateLock.unlock()
                return
            }
            let pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer)
            if !sessionStarted {
                aw.startSession(atSourceTime: pts)
                mixer.setStartPTSIfNeeded(pts)
                sessionStarted = true
            }
            if let vIn = videoInput, vIn.isReadyForMoreMediaData {
                if vIn.append(sampleBuffer) {
                    videoFrames += 1
                }
            }

        case .audio:
            guard sessionStarted else {
                stateLock.unlock()
                return
            }
            if useMixer {
                mixer.push(sampleBuffer: sampleBuffer, isMic: false)
                let pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer)
                if let mixed = mixer.popMixedSampleBuffer(upToPTS: pts),
                   let aIn = audioInput, aIn.isReadyForMoreMediaData {
                    if aIn.append(mixed) { audioBuffers += 1 }
                }
            } else if let aIn = audioInput, aIn.isReadyForMoreMediaData {
                if aIn.append(sampleBuffer) { audioBuffers += 1 }
            }

        @unknown default:
            break
        }
        stateLock.unlock()
    }

    // MARK: AVCaptureAudioDataOutputSampleBufferDelegate (Microphone)

    func captureOutput(_ output: AVCaptureOutput, didOutput sampleBuffer: CMSampleBuffer, from connection: AVCaptureConnection) {
        guard CMSampleBufferIsValid(sampleBuffer), CMSampleBufferDataIsReady(sampleBuffer) else { return }

        stateLock.lock()
        if isStopping || !sessionStarted {
            stateLock.unlock()
            return
        }
        guard let aw = writer, aw.status == .writing else {
            stateLock.unlock()
            return
        }

        if useMixer {
            mixer.push(sampleBuffer: sampleBuffer, isMic: true)
            let pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer)
            if let mixed = mixer.popMixedSampleBuffer(upToPTS: pts),
               let aIn = audioInput, aIn.isReadyForMoreMediaData {
                if aIn.append(mixed) { audioBuffers += 1 }
            }
        } else if let aIn = audioInput, aIn.isReadyForMoreMediaData {
            if aIn.append(sampleBuffer) { audioBuffers += 1 }
        }
        stateLock.unlock()
    }

    // MARK: SCStreamDelegate

    func stream(_ stream: SCStream, didStopWithError error: Error) {
        stateLock.lock()
        let alreadyStopping = isStopping
        stateLock.unlock()
        if !alreadyStopping {
            Logger.shared.log("stream error: \(error.localizedDescription)")
            DispatchQueue.main.async { [weak self] in
                self?.onError?(error.localizedDescription)
            }
        }
    }
}

// MARK: - UI: Click-through Red Recording Border (excluded from capture)

final class BorderOverlayWindow: NSWindow {
    private let borderLayer = CAShapeLayer()

    init() {
        super.init(contentRect: .zero, styleMask: [.borderless], backing: .buffered, defer: false)
        isOpaque = false
        backgroundColor = .clear
        hasShadow = false
        ignoresMouseEvents = true
        level = .floating
        collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .stationary]
        sharingType = .none

        let root = NSView(frame: .zero)
        root.wantsLayer = true
        root.layer?.addSublayer(borderLayer)
        borderLayer.fillColor = NSColor.clear.cgColor
        borderLayer.lineWidth = 2.0
        contentView = root
    }

    func show(around screenRect: NSRect, on screen: NSScreen, color: NSColor) {
        let padded = screenRect.insetBy(dx: -3, dy: -3).intersection(screen.frame)
        setFrame(padded, display: false)
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        borderLayer.frame = NSRect(origin: .zero, size: padded.size)
        borderLayer.strokeColor = color.cgColor
        borderLayer.path = CGPath(rect: NSRect(origin: .zero, size: padded.size).insetBy(dx: 1, dy: 1), transform: nil)
        CATransaction.commit()
        orderFrontRegardless()
    }

    func hide() {
        orderOut(nil)
    }
}

// MARK: - UI: Instant Live Translucent Area Selector (<2ms open, 120Hz GPU cutout)

final class SelectorView: NSView {
    var onComplete: ((Bool, NSRect) -> Void)?

    private let dimLayer = CAShapeLayer()
    private let boxBorderLayer = CAShapeLayer()
    private let pillLabel = NSTextField(labelWithString: "")

    private var dragStart: NSPoint?
    private var selectionRect: NSRect = .zero

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true

        dimLayer.fillRule = .evenOdd
        dimLayer.fillColor = NSColor(white: 0.0, alpha: 0.43).cgColor
        layer?.addSublayer(dimLayer)

        boxBorderLayer.fillColor = NSColor.clear.cgColor
        boxBorderLayer.strokeColor = NSColor.white.cgColor
        boxBorderLayer.lineWidth = 2.0
        layer?.addSublayer(boxBorderLayer)

        pillLabel.font = NSFont.systemFont(ofSize: 13, weight: .semibold)
        pillLabel.textColor = .white
        pillLabel.drawsBackground = false
        pillLabel.wantsLayer = true
        pillLabel.layer?.backgroundColor = NSColor(white: 0.08, alpha: 0.85).cgColor
        pillLabel.layer?.cornerRadius = 6
        pillLabel.alignment = .center
        addSubview(pillLabel)

        resetState()
    }

    required init?(coder: NSCoder) { fatalError() }

    override var acceptsFirstResponder: Bool { true }

    func resetState() {
        dragStart = nil
        selectionRect = .zero
        updateLayers()
        showHintPill()
    }

    private func showHintPill() {
        pillLabel.stringValue = "  Drag to record an area  ·  Return or click for the whole screen  ·  Esc to cancel  "
        pillLabel.sizeToFit()
        let h = pillLabel.frame.height + 10
        let w = pillLabel.frame.width + 8
        pillLabel.frame = NSRect(x: 24, y: bounds.height - h - 24, width: w, height: h)
        pillLabel.isHidden = false
    }

    private func updateLayers() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        dimLayer.frame = bounds
        boxBorderLayer.frame = bounds

        let path = CGMutablePath()
        path.addRect(bounds)
        if selectionRect.width > 2 && selectionRect.height > 2 {
            path.addRect(selectionRect)
            boxBorderLayer.path = CGPath(rect: selectionRect.insetBy(dx: -1, dy: -1), transform: nil)

            let scale = window?.screen?.backingScaleFactor ?? 2.0
            let pw = Int((selectionRect.width * scale).rounded()) & ~1
            let ph = Int((selectionRect.height * scale).rounded()) & ~1
            pillLabel.stringValue = "  \(pw) × \(ph)  "
            pillLabel.sizeToFit()
            let h = pillLabel.frame.height + 8
            let w = pillLabel.frame.width + 8
            let py = min(bounds.height - h - 8, selectionRect.maxY + 8)
            pillLabel.frame = NSRect(x: selectionRect.minX, y: py, width: w, height: h)
            pillLabel.isHidden = false
        } else {
            boxBorderLayer.path = nil
        }
        dimLayer.path = path
        CATransaction.commit()
    }

    override func resetCursorRects() {
        addCursorRect(bounds, cursor: .crosshair)
    }

    override func mouseDown(with event: NSEvent) {
        dragStart = convert(event.locationInWindow, from: nil)
        selectionRect = .zero
        updateLayers()
    }

    override func mouseDragged(with event: NSEvent) {
        guard let start = dragStart else { return }
        let cur = convert(event.locationInWindow, from: nil)
        selectionRect = NSRect(
            x: min(start.x, cur.x),
            y: min(start.y, cur.y),
            width: abs(cur.x - start.x),
            height: abs(cur.y - start.y)
        )
        updateLayers()
    }

    override func mouseUp(with event: NSEvent) {
        guard dragStart != nil, let win = window else { return }
        dragStart = nil
        if selectionRect.width < 8 || selectionRect.height < 8 {
            let full = win.screen?.frame ?? win.frame
            onComplete?(true, full)
        } else {
            let screenRect = win.convertToScreen(selectionRect)
            onComplete?(true, screenRect)
        }
    }

    override func rightMouseDown(with event: NSEvent) {
        onComplete?(false, .zero)
    }

    override func keyDown(with event: NSEvent) {
        if event.keyCode == UInt16(kVK_Escape) {
            onComplete?(false, .zero)
        } else if event.keyCode == UInt16(kVK_Return) || event.keyCode == UInt16(kVK_ANSI_KeypadEnter) {
            let screen = screenContaining(point: NSEvent.mouseLocation)
            onComplete?(true, screen.frame)
        }
    }
}

final class SelectorWindow: NSWindow {
    let selectorView: SelectorView

    init(screen: NSScreen) {
        selectorView = SelectorView(frame: NSRect(origin: .zero, size: screen.frame.size))
        super.init(contentRect: screen.frame, styleMask: [.borderless], backing: .buffered, defer: false)
        isOpaque = false
        backgroundColor = .clear
        hasShadow = false
        level = .screenSaver
        collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary]
        sharingType = .none
        contentView = selectorView
    }

    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { true }
}

// MARK: - Subtle Floating Toast

final class ToastWindow: NSWindow {
    private let titleLabel = NSTextField(labelWithString: "")
    private let subLabel = NSTextField(labelWithString: "")
    private var hideWork: DispatchWorkItem?
    var onClick: (() -> Void)?

    init() {
        super.init(contentRect: NSRect(x: 0, y: 0, width: 320, height: 64),
                   styleMask: [.borderless], backing: .buffered, defer: false)
        isOpaque = false
        backgroundColor = .clear
        hasShadow = true
        level = .floating
        collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary]
        sharingType = .none

        let box = NSView(frame: NSRect(x: 0, y: 0, width: 320, height: 64))
        box.wantsLayer = true
        box.layer?.backgroundColor = NSColor(white: 0.11, alpha: 0.94).cgColor
        box.layer?.cornerRadius = 12
        box.layer?.borderColor = NSColor(white: 1.0, alpha: 0.12).cgColor
        box.layer?.borderWidth = 1

        titleLabel.font = NSFont.systemFont(ofSize: 13, weight: .semibold)
        titleLabel.textColor = .white
        titleLabel.frame = NSRect(x: 16, y: 34, width: 288, height: 18)
        box.addSubview(titleLabel)

        subLabel.font = NSFont.systemFont(ofSize: 11.5, weight: .regular)
        subLabel.textColor = NSColor(white: 0.78, alpha: 1.0)
        subLabel.lineBreakMode = .byTruncatingMiddle
        subLabel.frame = NSRect(x: 16, y: 12, width: 288, height: 18)
        box.addSubview(subLabel)

        contentView = box
    }

    func show(title: String, subtitle: String, duration: TimeInterval = 3.2) {
        hideWork?.cancel()
        titleLabel.stringValue = title
        subLabel.stringValue = subtitle
        if let screen = NSScreen.main ?? NSScreen.screens.first {
            let vf = screen.visibleFrame
            setFrameOrigin(NSPoint(x: vf.maxX - frame.width - 18, y: vf.maxY - frame.height - 18))
        }
        alphaValue = 1.0
        orderFrontRegardless()

        let work = DispatchWorkItem { [weak self] in
            NSAnimationContext.runAnimationGroup({ ctx in
                ctx.duration = 0.25
                self?.animator().alphaValue = 0.0
            }, completionHandler: {
                self?.orderOut(nil)
            })
        }
        hideWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + duration, execute: work)
    }

    override func mouseDown(with event: NSEvent) {
        hideWork?.cancel()
        orderOut(nil)
        onClick?()
    }
}

// MARK: - Menu Bar Dot Icon

func makeMenuBarIcon(color: NSColor) -> NSImage {
    let size = NSSize(width: 18, height: 18)
    let img = NSImage(size: size, flipped: false) { rect in
        NSColor.white.withAlphaComponent(0.9).setFill()
        NSBezierPath(ovalIn: rect.insetBy(dx: 2.5, dy: 2.5)).fill()
        color.setFill()
        NSBezierPath(ovalIn: rect.insetBy(dx: 4.5, dy: 4.5)).fill()
        return true
    }
    img.isTemplate = false
    return img
}

// MARK: - Carbon Global Hotkey (Cmd+Shift+R)

private var gHotKeyRef: EventHotKeyRef?

private func hotKeyHandler(
    nextHandler: EventHandlerCallRef?,
    event: EventRef?,
    userData: UnsafeMutableRawPointer?
) -> OSStatus {
    DispatchQueue.main.async {
        AppDelegate.shared?.toggle()
    }
    return noErr
}

// MARK: - App Controller

struct TestArgs {
    var enabled = false
    var seconds = 3
    var customRect: NSRect?
    var sysAudio = true
    var micAudio = true
}

final class AppDelegate: NSObject, NSApplicationDelegate {
    static weak var shared: AppDelegate?

    private static let kPrefSysAudio = "PeekSystemAudio"
    private static let kPrefMicAudio = "PeekMicrophone"

    private var statusItem: NSStatusItem!
    private let idleIcon = makeMenuBarIcon(color: NSColor(red: 0.59, green: 0.59, blue: 0.61, alpha: 1))
    private let recIcon  = makeMenuBarIcon(color: NSColor(red: 0.92, green: 0.20, blue: 0.20, alpha: 1))
    private let busyIcon = makeMenuBarIcon(color: NSColor(red: 0.94, green: 0.71, blue: 0.16, alpha: 1))

    private var recordSystemAudio = true
    private var recordMic = true

    private var selectorWindows: [SelectorWindow] = []
    private let borderWindow = BorderOverlayWindow()
    private let toastWindow = ToastWindow()

    private var cachedContent: SCShareableContent?
    private var prefetchTask: Task<SCShareableContent?, Never>?
    private var recorder: PeekRecorder?
    private var isFinishing = false
    private var lastFileURL: URL?

    var testArgs = TestArgs()

    func applicationDidFinishLaunching(_ notification: Notification) {
        AppDelegate.shared = self
        NSApp.setActivationPolicy(.accessory)

        UserDefaults.standard.register(defaults: [
            Self.kPrefSysAudio: true,
            Self.kPrefMicAudio: true
        ])
        recordSystemAudio = testArgs.enabled ? testArgs.sysAudio : UserDefaults.standard.bool(forKey: Self.kPrefSysAudio)
        recordMic = testArgs.enabled ? testArgs.micAudio : UserDefaults.standard.bool(forKey: Self.kPrefMicAudio)

        toastWindow.onClick = { [weak self] in
            if let url = self?.lastFileURL {
                NSWorkspace.shared.activateFileViewerSelecting([url])
            }
        }

        if testArgs.enabled {
            runTestMode()
            return
        }

        setupMenuBar()
        registerGlobalHotKey()

        Task {
            let t0 = nowMs()
            if let content = try? await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true) {
                self.cachedContent = content
                Logger.shared.log(String(format: "startup warmup %.1fms (%d displays)", nowMs() - t0, content.displays.count))
            }
        }
    }

    private func setupMenuBar() {
        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
        statusItem.button?.image = idleIcon
        statusItem.button?.toolTip = "Peek: Cmd+Shift+R"
        rebuildMenu()
    }

    private func rebuildMenu() {
        let menu = NSMenu()
        menu.autoenablesItems = false

        let recTitle = recorder != nil ? "Stop recording   (⌘⇧R)" : "Record   (⌘⇧R)"
        let recItem = NSMenuItem(title: recTitle, action: #selector(menuToggle), keyEquivalent: "")
        recItem.target = self
        recItem.isEnabled = !isFinishing
        menu.addItem(recItem)

        menu.addItem(.separator())

        let sysItem = NSMenuItem(title: "System audio", action: #selector(menuToggleSysAudio), keyEquivalent: "")
        sysItem.target = self
        sysItem.state = recordSystemAudio ? .on : .off
        sysItem.isEnabled = (recorder == nil && !isFinishing)
        menu.addItem(sysItem)

        let micItem = NSMenuItem(title: "Microphone", action: #selector(menuToggleMic), keyEquivalent: "")
        micItem.target = self
        micItem.state = recordMic ? .on : .off
        micItem.isEnabled = (recorder == nil && !isFinishing)
        menu.addItem(micItem)

        menu.addItem(.separator())

        let openItem = NSMenuItem(title: "Open recordings folder", action: #selector(menuOpenFolder), keyEquivalent: "")
        openItem.target = self
        menu.addItem(openItem)

        menu.addItem(.separator())

        let quitItem = NSMenuItem(title: "Quit Peek", action: #selector(menuQuit), keyEquivalent: "q")
        quitItem.target = self
        menu.addItem(quitItem)

        statusItem.menu = menu
    }

    private func registerGlobalHotKey() {
        var eventType = EventTypeSpec(eventClass: OSType(kEventClassKeyboard), eventKind: UInt32(kEventHotKeyPressed))
        InstallEventHandler(GetApplicationEventTarget(), hotKeyHandler, 1, &eventType, nil, nil)

        let hotKeyID = EventHotKeyID(signature: OSType(0x5045454B), id: 1) // 'PEEK'
        let status = RegisterEventHotKey(
            UInt32(kVK_ANSI_R),
            UInt32(cmdKey | shiftKey),
            hotKeyID,
            GetApplicationEventTarget(),
            0,
            &gHotKeyRef
        )
        Logger.shared.log("hotkey Cmd+Shift+R status=\(status)")
        if status != noErr {
            toastWindow.show(title: "Cmd+Shift+R is taken", subtitle: "Use the menu bar Peek icon to record.")
        }
    }

    @objc private func menuToggle() { toggle() }

    @objc private func menuToggleSysAudio() {
        guard recorder == nil && !isFinishing else { return }
        recordSystemAudio.toggle()
        UserDefaults.standard.set(recordSystemAudio, forKey: Self.kPrefSysAudio)
        rebuildMenu()
    }

    @objc private func menuToggleMic() {
        guard recorder == nil && !isFinishing else { return }
        recordMic.toggle()
        UserDefaults.standard.set(recordMic, forKey: Self.kPrefMicAudio)
        rebuildMenu()
    }

    @objc private func menuOpenFolder() {
        NSWorkspace.shared.open(recordingsFolder())
    }

    @objc private func menuQuit() {
        if recorder != nil {
            Task {
                await stopRecording()
                NSApp.terminate(nil)
            }
        } else {
            NSApp.terminate(nil)
        }
    }

    func toggle() {
        if isFinishing { return }
        if !selectorWindows.isEmpty {
            closeSelector()
            return
        }
        if recorder != nil {
            Task { await stopRecording() }
            return
        }
        openSelector()
    }

    private func openSelector() {
        let t0 = nowMs()
        prefetchTask?.cancel()
        prefetchTask = Task {
            try? await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true)
        }

        selectorWindows = NSScreen.screens.map { screen in
            let win = SelectorWindow(screen: screen)
            win.selectorView.onComplete = { [weak self] accepted, rect in
                self?.closeSelector()
                if accepted {
                    self?.startRecording(rect: rect)
                }
            }
            win.orderFrontRegardless()
            return win
        }

        let mouseScreen = screenContaining(point: NSEvent.mouseLocation)
        if let active = selectorWindows.first(where: { $0.screen == mouseScreen }) ?? selectorWindows.first {
            NSApp.activate(ignoringOtherApps: true)
            active.makeKeyAndOrderFront(nil)
        }
        Logger.shared.log(String(format: "selector open %.1fms", nowMs() - t0))
    }

    private func closeSelector() {
        for win in selectorWindows {
            win.orderOut(nil)
        }
        selectorWindows.removeAll()
    }

    private func startRecording(rect: NSRect) {
        let screen = screenContaining(point: NSPoint(x: rect.midX, y: rect.midY))
        let fps = screen.refreshHz
        let url = nextRecordingURL()
        let wantSys = recordSystemAudio
        let wantMic = recordMic

        borderWindow.show(around: rect, on: screen, color: NSColor(red: 0.92, green: 0.20, blue: 0.20, alpha: 1))
        statusItem?.button?.image = recIcon
        statusItem?.button?.toolTip = "Recording at \(fps) fps. Cmd+Shift+R to stop"

        let rec = PeekRecorder(outputURL: url)
        rec.onError = { [weak self] msg in
            Task { await self?.handleFailure(msg) }
        }
        self.recorder = rec
        rebuildMenu()

        Task {
            do {
                let content: SCShareableContent
                if let prefetched = await prefetchTask?.value {
                    content = prefetched
                    self.cachedContent = prefetched
                } else if let cached = self.cachedContent {
                    content = cached
                } else {
                    content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true)
                    self.cachedContent = content
                }
                try await rec.start(
                    content: content,
                    screen: screen,
                    screenRectAppKit: rect,
                    fps: fps,
                    wantSystemAudio: wantSys,
                    wantMic: wantMic
                )
            } catch {
                await handleFailure(error.localizedDescription)
            }
        }
    }

    private func stopRecording() async {
        guard let rec = recorder, !isFinishing else { return }
        isFinishing = true
        borderWindow.hide()
        statusItem?.button?.image = busyIcon
        statusItem?.button?.toolTip = "Saving…"
        rebuildMenu()

        let (url, err) = await rec.stop()
        recorder = nil
        isFinishing = false
        statusItem?.button?.image = idleIcon
        statusItem?.button?.toolTip = "Peek: Cmd+Shift+R"
        rebuildMenu()

        if let err = err {
            Logger.shared.log("failed: \(err)")
            if testArgs.enabled { exit(1) }
            toastWindow.show(title: "Recording failed", subtitle: err)
            return
        }

        guard let savedURL = url else { return }
        lastFileURL = savedURL

        let pb = NSPasteboard.general
        pb.clearContents()
        let copied = pb.writeObjects([savedURL as NSURL])
        Logger.shared.log("saved \(savedURL.path) (clipboard=\(copied ? 1 : 0))")

        if testArgs.enabled {
            exit(0)
        }
        toastWindow.show(
            title: copied ? "Copied: paste it anywhere" : "Saved",
            subtitle: "\(savedURL.lastPathComponent) — click to reveal"
        )
    }

    private func handleFailure(_ message: String) async {
        borderWindow.hide()
        if let rec = recorder {
            _ = await rec.stop()
            recorder = nil
        }
        isFinishing = false
        statusItem?.button?.image = idleIcon
        statusItem?.button?.toolTip = "Peek: Cmd+Shift+R"
        rebuildMenu()
        Logger.shared.log("failed: \(message)")
        if testArgs.enabled { exit(1) }
        toastWindow.show(title: "Recording failed", subtitle: message)
    }

    private func runTestMode() {
        let screen = NSScreen.main ?? NSScreen.screens[0]
        let rect = testArgs.customRect ?? screen.frame
        startRecording(rect: rect)
        DispatchQueue.main.asyncAfter(deadline: .now() + .seconds(testArgs.seconds)) { [weak self] in
            Task { await self?.stopRecording() }
        }
    }
}

// MARK: - Entry Point

let args = CommandLine.arguments
var testArgs = TestArgs()
if args.count >= 3 && args[1] == "--test" {
    testArgs.enabled = true
    testArgs.seconds = max(1, Int(args[2]) ?? 3)
    if args.count >= 7,
       let x = Double(args[3]), let y = Double(args[4]),
       let w = Double(args[5]), let h = Double(args[6]) {
        testArgs.customRect = NSRect(x: x, y: y, width: w, height: h)
    }
    if args.contains("--nosys") { testArgs.sysAudio = false }
    if args.contains("--nomic") { testArgs.micAudio = false }
}

let app = NSApplication.shared
let delegate = AppDelegate()
delegate.testArgs = testArgs
app.delegate = delegate
app.run()
