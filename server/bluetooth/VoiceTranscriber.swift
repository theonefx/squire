import Foundation

#if compiler(>=6.2)
import AVFoundation
import Speech
#endif

private enum VoiceTranscriptionError: LocalizedError {
    case unavailable
    case unsupportedLocale
    case invalidAudio

    var errorDescription: String? {
        switch self {
        case .unavailable: return "本地语音转写需要 macOS 26 和 Xcode 26 Command Line Tools。"
        case .unsupportedLocale: return "这台 Mac 不支持简体中文的本地语音转写。"
        case .invalidAudio: return "无法将 Dock 音频转换成语音识别所需的格式。"
        }
    }
}

func transcribeDockVoice(_ pcm: Data) async throws -> String {
    #if compiler(>=6.2)
    if #available(macOS 26, *) {
        return try await transcribeMandarin(pcm)
    }
    #endif
    throw VoiceTranscriptionError.unavailable
}

#if compiler(>=6.2)
@available(macOS 26, *)
private func transcribeMandarin(_ pcm: Data) async throws -> String {
    guard let locale = await SpeechTranscriber.supportedLocale(equivalentTo: Locale(identifier: "zh_CN")) else {
        throw VoiceTranscriptionError.unsupportedLocale
    }
    let transcriber = SpeechTranscriber(locale: locale, preset: .transcription)
    if let install = try await AssetInventory.assetInstallationRequest(supporting: [transcriber]) {
        try await install.downloadAndInstall()
    }
    guard let source = AVAudioFormat(commonFormat: .pcmFormatInt16, sampleRate: 16000,
                                     channels: 1, interleaved: false),
          let format = await SpeechAnalyzer.bestAvailableAudioFormat(compatibleWith: [transcriber],
                                                                      considering: source) else {
        throw VoiceTranscriptionError.invalidAudio
    }
    let buffer = try voiceBuffer(pcm, source: source, destination: format)
    let analyzer = SpeechAnalyzer(modules: [transcriber])
    async let transcript = transcriber.results.reduce(into: "") { text, result in
        if result.isFinal { text.append(contentsOf: result.text.characters) }
    }
    let input = AsyncStream<AnalyzerInput> { stream in
        stream.yield(AnalyzerInput(buffer: buffer))
        stream.finish()
    }
    do {
        if let end = try await analyzer.analyzeSequence(input) {
            try await analyzer.finalizeAndFinish(through: end)
        } else {
            await analyzer.cancelAndFinishNow()
        }
        return try await transcript.trimmingCharacters(in: .whitespacesAndNewlines)
    } catch {
        await analyzer.cancelAndFinishNow()
        throw error
    }
}

private func voiceBuffer(_ pcm: Data, source: AVAudioFormat, destination: AVAudioFormat) throws -> AVAudioPCMBuffer {
    let sampleBytes = MemoryLayout<Int16>.size
    guard !pcm.isEmpty, pcm.count.isMultiple(of: sampleBytes),
          let input = AVAudioPCMBuffer(pcmFormat: source, frameCapacity: AVAudioFrameCount(pcm.count / sampleBytes)),
          let samples = input.int16ChannelData?.pointee else {
        throw VoiceTranscriptionError.invalidAudio
    }
    input.frameLength = input.frameCapacity
    pcm.copyBytes(to: UnsafeMutableRawBufferPointer(start: samples, count: pcm.count))
    if source == destination { return input }

    let frames = Double(input.frameLength) * destination.sampleRate / source.sampleRate
    guard let converter = AVAudioConverter(from: source, to: destination),
          let output = AVAudioPCMBuffer(pcmFormat: destination, frameCapacity: AVAudioFrameCount(ceil(frames)) + 256) else {
        throw VoiceTranscriptionError.invalidAudio
    }
    var supplied = false
    var error: NSError?
    let status = converter.convert(to: output, error: &error) { _, inputStatus in
        inputStatus.pointee = supplied ? .endOfStream : .haveData
        if supplied { return nil }
        supplied = true
        return input
    }
    if let error { throw error }
    guard status != .error, output.frameLength > 0 else { throw VoiceTranscriptionError.invalidAudio }
    return output
}
#endif
