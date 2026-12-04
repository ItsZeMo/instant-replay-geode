#pragma once

#include <Geode/Geode.hpp>

#ifdef GEODE_IS_WINDOWS

#include "../config/BitrateMath.hpp"
#include "../config/CodecUtils.hpp"
#include "../config/ReplayConfig.hpp"
#include "SegmentAudioLayout.hpp"
#include "VideoEncoderTypes.hpp"
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>
#include <icodecapi.h>
#include <filesystem>
#include <string>
#include <vector>
#include <memory>
#include <atomic>
#include <mutex>
#include <functional>

namespace replay {

class MediaFoundationEncoder {
public:
    MediaFoundationEncoder();
    ~MediaFoundationEncoder();

    static void globalInitialize();
    static void resetCodecCache();
    static bool isFatalStorageError(HRESULT hr) noexcept;
    static std::string formatHr(HRESULT hr);

    EncoderOpResult start(
        const std::filesystem::path& outputPath,
        int width,
        int height,
        int fps,
        int bitrateMbps,
        int maxBitrateMbps,
        int qualityLevel,
        RateControlMode rateControl,
        bool splitAudio,
        CodecType codec,
        bool hardwareAcceleration = true,
        const std::string& customCodec = "",
        int gameSampleRate = 48000,
        const std::function<void()>& onBeforeFallback = nullptr,
        bool allowFallback = true,
        bool hasForcedCodec = false,
        VideoCodecFamily forcedFamily = VideoCodecFamily::H264,
        bool forcedHardware = true
    );

    // Per-family session bitrates used by the fallback cascade in start() (W1). When unset, every
    // attempt uses the bitrate passed to start().
    void setFamilyBitrateTable(const CodecBitrateTable& table) noexcept { m_familyBitrates = table; }

    EncoderOpResult writeVideoFrame(IMFMediaBuffer* videoBuffer, int width, int height, int64_t timestampHns);
    EncoderOpResult writeGameAudio(const float* pcmFloat, int numSamples, int channels, int sampleRate, int64_t timestampHns);
    EncoderOpResult writeMicAudio(const float* pcmFloat, int numSamples, int channels, int sampleRate, int64_t timestampHns);

    bool finish();
    bool isRecording() const noexcept { return m_recording; }
    bool isVideoQueueSaturated(size_t maxPendingFrames, size_t maxQueuedBytes) const;
    // Sink writer video backlog (frames received but not yet encoded, bytes queued) for drop diagnostics (W11).
    bool videoQueueStats(uint64_t& outPendingFrames, uint64_t& outQueuedBytes) const;
    int encodedGameSampleRate() const noexcept { return m_gameSampleRate; }
    bool hasActiveCodec() const noexcept { return m_activeSubtype != GUID_NULL; }
    VideoCodecFamily activeCodecFamily() const noexcept;
    const GUID& activeSubtype() const noexcept { return m_activeSubtype; }
    bool activeHardware() const noexcept { return m_activeHardware; }
    int activeBitrateMbps() const noexcept { return m_activeBitrateMbps; }
    int activeMaxBitrateMbps() const noexcept { return m_activeMaxBitrateMbps; }
    std::string activeCodecName() const;

    // Identifies the stream layout of the current segment. Segments with different keys
    // cannot be remuxed into one file without re-encoding.
    const std::string& formatKey() const noexcept { return m_formatKey; }

    struct SegmentDesc {
        std::filesystem::path path;
        double durationSeconds = 0.0;  // used for export progress only
        int64_t gameAudioFrames = -1;  // real (non-padding) frames written to the game track, -1 = unknown
        int64_t micAudioFrames = -1;   // real frames written to the split microphone track, -1 = unknown
    };

    // Merges the segments (oldest first) into finalOutputPath: video is remuxed without
    // re-encoding, audio tracks are decoded, stripped of the segment pre-roll / AAC padding
    // and re-encoded as one continuous AAC stream per track (W2). trimStartSeconds drops that
    // much from the beginning of the first segment (cut aligned to the nearest video keyframe).
    // Any read/write/finalize failure is reported and the partial output file is deleted.
    static ConcatResult concatenateSegments(
        const std::vector<SegmentDesc>& segments,
        const std::filesystem::path& finalOutputPath,
        double trimStartSeconds = 0.0,
        std::atomic<int>* progressPermille = nullptr
    );
    static ConcatResult concatenateSegments(
        const std::vector<std::filesystem::path>& segmentPaths,
        const std::filesystem::path& finalOutputPath,
        double trimStartSeconds = 0.0
    );

private:
    struct StartParams {
        int width = 0;
        int height = 0;
        int fps = 60;
        int bitrateMbps = 0;
        int maxBitrateMbps = 0;
        int qualityLevel = 80;
        RateControlMode rateControl = RateControlMode::ADAPTIVE_VBR;
        bool splitAudio = false;
        int gameSampleRate = 48000;
        // Optional media type extensions: BT.709 / limited-range signalling (W12) and, for H.264,
        // High profile with an explicit level (W13). Dropped together on the compatibility retry.
        bool typeExtensions = true;
    };

    bool tryStartLocked(const std::wstring& outputPath, const GUID& subtype, bool hardware,
                        const StartParams& params, HRESULT& outHr, std::string& error);
    bool finishLocked();
    bool createVideoSample(IMFMediaBuffer* videoBuffer, int64_t timestampHns, IMFSample** ppSample, HRESULT& outHr);
    bool createAudioSample(const float* pcmFloat, int numSamples, int channels, int sampleRate,
                           int64_t timestampHns, IMFSample** ppSample, HRESULT& outHr);
    EncoderOpResult writeAudioLocked(bool isGameAudio, const float* pcmFloat, int numSamples, int channels,
                                     int sampleRate, int64_t timestampHns);

    IMFByteStream* m_byteStream = nullptr;
    IMFSinkWriter* m_sinkWriter = nullptr;
    DWORD m_videoStreamIndex = 0;
    DWORD m_gameAudioStreamIndex = 1;
    DWORD m_micAudioStreamIndex = 2;

    int m_width = 1920;
    int m_height = 1080;
    int m_fps = 60;
    int m_gameSampleRate = 48000;
    bool m_splitAudio = true;
    bool m_recording = false;
    std::string m_formatKey;
    GUID m_activeSubtype = GUID_NULL;
    bool m_activeHardware = true;
    int m_activeBitrateMbps = 0;
    int m_activeMaxBitrateMbps = 0;
    bool m_gamePrerollWritten = false;
    bool m_micPrerollWritten = false;
    int m_readbackMeanMbps = 0; // encoder-reported bitrates after configuration (0 = unavailable, W13)
    int m_readbackMaxMbps = 0;
    CodecBitrateTable m_familyBitrates{};

    int64_t m_videoFrameDurationHns = 0;

    mutable std::mutex m_mutex;
};

} // namespace replay

#endif // GEODE_IS_WINDOWS
