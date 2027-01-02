// Offline on-device translation bridge using Apple's Translation framework (macOS 26+).
// Checks LanguageAvailability for an already-installed pair and runs
// TranslationSession(installedSource:target:), which never downloads language packs or uses the network.

import Foundation
#if canImport(Translation) && compiler(>=6.2)
import Translation
#endif

private let kStatusOk: UInt32 = 0
private let kStatusNotInstalled: UInt32 = 1
private let kStatusUnsupported: UInt32 = 2
private let kStatusUnavailable: UInt32 = 3
private let kStatusError: UInt32 = 4
private let kStatusCancelled: UInt32 = 5

public typealias SbTranslateDoneFn = @convention(c) (UInt64, UInt32, UnsafePointer<UInt8>?, UInt64) -> Void

private final class TranslateBridgeState: @unchecked Sendable {
    private let lock = NSLock()
    private var epoch: UInt64 = 0
    private var task: Task<Void, Never>?

    func begin(epoch newEpoch: UInt64) -> Task<Void, Never>? {
        lock.lock()
        let prev = task
        task = nil
        epoch = newEpoch
        lock.unlock()
        return prev
    }

    func install(epoch expected: UInt64, task newTask: Task<Void, Never>) -> Bool {
        lock.lock()
        let ok = epoch == expected
        if ok { task = newTask }
        lock.unlock()
        return ok
    }

    func cancel() {
        lock.lock()
        let prev = task
        task = nil
        epoch &+= 1
        lock.unlock()
        prev?.cancel()
    }

    func isCurrent(_ expected: UInt64) -> Bool {
        lock.lock()
        let ok = epoch == expected
        lock.unlock()
        return ok
    }

    func complete(_ expected: UInt64) -> Bool {
        lock.lock()
        let ok = epoch == expected
        if ok { task = nil }
        lock.unlock()
        return ok
    }
}

private let gState = TranslateBridgeState()

private func decodeUtf8(_ ptr: UnsafePointer<UInt8>?, _ len: UInt64) -> String? {
    guard let ptr, len > 0, len <= 6000 else { return nil }
    let buf = UnsafeBufferPointer(start: ptr, count: Int(len))
    return String(bytes: buf, encoding: .utf8)
}

private func emitDone(_ epoch: UInt64, _ status: UInt32, _ text: String?, _ done: SbTranslateDoneFn) {
    guard gState.complete(epoch) else { return }
    guard let text, !text.isEmpty else {
        done(epoch, status, nil, 0)
        return
    }
    var utf8 = Array(text.utf8)
    let count = UInt64(utf8.count)
    utf8.withUnsafeMutableBufferPointer { buf in
        done(epoch, status, buf.baseAddress, count)
    }
}

#if canImport(Translation) && compiler(>=6.2)
@available(macOS 26.0, *)
private final class SessionBox: @unchecked Sendable {
    let session: TranslationSession
    init(_ session: TranslationSession) { self.session = session }
}

@available(macOS 26.0, *)
private func runAppleTranslation(epoch: UInt64, src: String, dst: String, text: String, done: SbTranslateDoneFn) async {
    let srcLang = Locale.Language(identifier: src)
    let dstLang = Locale.Language(identifier: dst)
    let availability = LanguageAvailability()
    let status = await availability.status(from: srcLang, to: dstLang)
    if Task.isCancelled || !gState.isCurrent(epoch) { return }

    switch status {
    case .installed:
        break
    case .supported:
        emitDone(epoch, kStatusNotInstalled, nil, done)
        return
    case .unsupported:
        emitDone(epoch, kStatusUnsupported, nil, done)
        return
    @unknown default:
        emitDone(epoch, kStatusUnsupported, nil, done)
        return
    }

    let session = TranslationSession(installedSource: srcLang, target: dstLang)
    if session.canRequestDownloads {
        emitDone(epoch, kStatusUnavailable, nil, done)
        return
    }
    let box = SessionBox(session)
    do {
        let response = try await withTaskCancellationHandler {
            try await session.translate(text)
        } onCancel: {
            box.session.cancel()
        }
        if Task.isCancelled || !gState.isCurrent(epoch) { return }
        let out = response.targetText
        if out.isEmpty {
            emitDone(epoch, kStatusError, nil, done)
        } else {
            emitDone(epoch, kStatusOk, out, done)
        }
    } catch is CancellationError {
        emitDone(epoch, kStatusCancelled, nil, done)
    } catch TranslationError.alreadyCancelled {
        emitDone(epoch, kStatusCancelled, nil, done)
    } catch TranslationError.notInstalled {
        emitDone(epoch, kStatusNotInstalled, nil, done)
    } catch TranslationError.unsupportedSourceLanguage,
            TranslationError.unsupportedTargetLanguage,
            TranslationError.unsupportedLanguagePairing {
        emitDone(epoch, kStatusUnsupported, nil, done)
    } catch {
        emitDone(epoch, kStatusError, nil, done)
    }
}
#endif

@_cdecl("sb_apple_translate_available")
public func sb_apple_translate_available() -> UInt64 {
    #if canImport(Translation) && compiler(>=6.2)
    if #available(macOS 26.0, *) {
        return 1
    }
    #endif
    return 0
}

@_cdecl("sb_apple_translate_cancel")
public func sb_apple_translate_cancel() {
    gState.cancel()
}

@_cdecl("sb_apple_translate_start")
public func sb_apple_translate_start(
    _ epoch: UInt64,
    _ srcPtr: UnsafePointer<UInt8>?, _ srcLen: UInt64,
    _ dstPtr: UnsafePointer<UInt8>?, _ dstLen: UInt64,
    _ textPtr: UnsafePointer<UInt8>?, _ textLen: UInt64,
    _ done: SbTranslateDoneFn
) {
    let prev = gState.begin(epoch: epoch)
    prev?.cancel()

    guard let src = decodeUtf8(srcPtr, srcLen),
          let dst = decodeUtf8(dstPtr, dstLen),
          let text = decodeUtf8(textPtr, textLen) else {
        emitDone(epoch, kStatusError, nil, done)
        return
    }

    #if canImport(Translation) && compiler(>=6.2)
    if #available(macOS 26.0, *) {
        let task = Task.detached(priority: .userInitiated) {
            await runAppleTranslation(epoch: epoch, src: src, dst: dst, text: text, done: done)
        }
        if !gState.install(epoch: epoch, task: task) {
            task.cancel()
        }
        return
    }
    #endif
    emitDone(epoch, kStatusUnavailable, nil, done)
}
