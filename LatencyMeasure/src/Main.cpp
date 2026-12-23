///////////////////////////////////////////////////////////
//
// LatencyMeasure — ASIO loopback latency utility
//
// Emits a 10-bit MLS (primitive polynomial x^10+x^7+1,
// period 1023 samples) on output channel 0, simultaneously
// records input channel 0, then cross-correlates to find
// the roundtrip hardware latency.
//
// Usage: LatencyMeasure.exe [bufferSize] [--panel]
//        LatencyMeasure.exe --self-test
//   bufferSize overrides the active rig selected by Jamma defaults; fallback 512
//   --panel opens the selected ASIO driver's control panel for 30 seconds
//
// Setup: patch output channel 0 to input channel 0 on the
//        interface with a physical cable before running.
//
///////////////////////////////////////////////////////////

#include <iostream>
#include <iomanip>
#include <fstream>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>
#include <atomic>
#include <cmath>
#include <algorithm>
#include <limits>
#include <optional>
#include <utility>
#include <cassert>
#include <cstdint>
#include <thread>
#include <chrono>
#include <Windows.h>

#include "rtaudio/RtAudio.h"
#include "rtaudio/include/asio.h"
#include "../../JammaLib/src/io/Json.h"

struct RigAudioSettings
{
    std::string device;
    unsigned int sampleRate = 44100u;
    unsigned int bufferSize = 512u;
};

static RigAudioSettings ReadRigAudioSettings()
{
    char* appData = nullptr;
    size_t appDataSize = 0u;
    if (_dupenv_s(&appData, &appDataSize, "APPDATA") || !appData)
    {
        std::free(appData);
        return {};
    }
    const auto configDirectory = std::string(appData) + "\\Jamma\\";
    std::free(appData);
    auto rigPath = configDirectory + "default.rig";
    char* defaultsOverride = nullptr;
    size_t defaultsOverrideSize = 0;
    _dupenv_s(&defaultsOverride, &defaultsOverrideSize, "JAMMA_DEFAULTS_PATH");
    const auto defaultsPath = defaultsOverride && *defaultsOverride ? std::string(defaultsOverride) : configDirectory + "defaults.json";
    std::free(defaultsOverride);
    std::ifstream defaultsFile(defaultsPath);
    std::stringstream defaultsJson; defaultsJson << defaultsFile.rdbuf();
    auto defaults = io::Json::FromStream(std::move(defaultsJson));
    if (const auto part = defaults ? std::get_if<io::Json::JsonPart>(&*defaults) : nullptr)
        if (const auto rig = io::Json::GetString(*part, "rig"); rig && !rig->empty()) rigPath = *rig;
    std::ifstream file(rigPath);
    std::stringstream json; json << file.rdbuf();
    auto root = io::Json::FromStream(std::move(json));
    const auto rootPart = root ? std::get_if<io::Json::JsonPart>(&*root) : nullptr;
    const auto findPart = [](const io::Json::JsonPart* part, const char* key) -> const io::Json::JsonPart* {
        if (!part) return nullptr;
        auto item = part->KeyValues.find(key);
        return item == part->KeyValues.end() ? nullptr : std::get_if<io::Json::JsonPart>(&item->second);
    };
    auto audioPart = findPart(findPart(rootPart, "devices"), "audio");
    if (!audioPart) audioPart = findPart(findPart(rootPart, "user"), "audio");
    RigAudioSettings settings;
    if (audioPart)
    {
        settings.device = io::Json::GetString(*audioPart, "name").value_or("");
        if (const auto rate = io::Json::GetUnsigned(*audioPart, "samplerate"); rate && *rate)
            settings.sampleRate = *rate;
        if (const auto size = io::Json::GetUnsigned(*audioPart, "bufsize"); size && *size)
            settings.bufferSize = *size;
    }
    return settings;
}

// ============================================================
// MLS configuration
//
// Degree 10, primitive polynomial x^10 + x^7 + 1.
// Right-shifting register: outgoing bit 0 XOR bit 3 feeds bit 9.
// Period: 2^10 - 1 = 1023 samples (~23 ms at 44100 Hz).
// ============================================================
static constexpr int   MlsDegree = 10;
static constexpr int   MlsLength = (1 << MlsDegree) - 1;  // 1023
static constexpr int   MlsMask   = (1 << MlsDegree) - 1;  // 0x3FF
static constexpr float MlsAmp    = 0.05f; // leave headroom for laptop speaker/microphone loopback

// Search up to this many samples for the correlation peak (~185 ms at 44100)
static constexpr int MaxLag = 8192;

// ============================================================
// Generate one period of the MLS
// ============================================================
static std::vector<float> GenerateMls()
{
    std::vector<float> seq(MlsLength);
    uint32_t reg = MlsMask;  // non-zero seed

    for (int i = 0; i < MlsLength; ++i)
    {
        seq[i] = (reg & 1u) ? MlsAmp : -MlsAmp;
        uint32_t fb = (reg ^ (reg >> 3)) & 1u;
        reg = ((reg >> 1) | (fb << 9)) & MlsMask;
    }

    return seq;
}

// ============================================================
// Measurement state — pre-allocated before stream start;
// emitPos/captureCount are callback-thread-private,
// phase is the only field shared with the main thread.
// ============================================================
enum class Phase { Warmup, Record, Done };

struct MeasureState
{
    const float*       reference    = nullptr;
    int                referenceLen = 0;
    float*             captured     = nullptr;
    int                captureTarget = 0;   // = referenceLen + MaxLag

    int                emitPos      = 0;    // callback-thread only
    int                captureCount = 0;    // callback-thread only

    std::atomic<Phase> phase{ Phase::Warmup };
    int                warmupLeft   = 0;    // set from the accepted buffer size before stream start

    int                numInChannels  = 1;
    int                numOutChannels = 1;
};

// ============================================================
// RtAudio callback
//
// WARMUP: silence output, wait for stream to stabilise.
// RECORD: emit reference on output ch0; simultaneously
//         record input ch0 into captured[]; stop when
//         captureTarget samples accumulated.
// DONE:   silence output; return 1 to stop the stream.
// ============================================================
static int AudioCallback(
    void*               outBuf,
    void*               inBuf,
    unsigned int        nFrames,
    double              /*streamTime*/,
    RtAudioStreamStatus /*status*/,
    void*               userData)
{
    auto* s   = static_cast<MeasureState*>(userData);
    auto* out = static_cast<float*>(outBuf);
    auto* in  = static_cast<float*>(inBuf);

    Phase current = s->phase.load(std::memory_order_relaxed);

    // Zero the output unconditionally; fill selectively below.
    for (unsigned int i = 0; i < nFrames * (unsigned int)s->numOutChannels; ++i)
        out[i] = 0.0f;

    switch (current)
    {
    case Phase::Warmup:
        if (--s->warmupLeft <= 0)
            s->phase.store(Phase::Record, std::memory_order_release);
        break;

    case Phase::Record:
    {
        // Write reference to output ch0 (interleaved; other channels stay 0)
        for (unsigned int i = 0; i < nFrames; ++i)
        {
            if (s->emitPos < s->referenceLen)
                out[i * (unsigned int)s->numOutChannels] = s->reference[s->emitPos++];
        }

        // Capture input ch0 into the pre-allocated buffer
        if (in)
        {
            for (unsigned int i = 0; i < nFrames && s->captureCount < s->captureTarget; ++i)
                s->captured[s->captureCount++] = in[i * (unsigned int)s->numInChannels];
        }

        if (s->captureCount >= s->captureTarget)
            s->phase.store(Phase::Done, std::memory_order_release);

        break;
    }

    case Phase::Done:
        return 1;  // signal RtAudio to stop the stream
    }

    return 0;
}

// ============================================================
// Cross-correlation
//
// corr[lag] = sum_{i=0}^{N-1} ref[i] * captured[i + lag]
//
// The peak lag equals the roundtrip hardware latency because
// captured[t] = ref[t - L] where L is the latency:
//   corr[L] = sum ref[i] * ref[i+L-L] = sum ref[i]^2  (max)
// ============================================================
struct CorrResult
{
    int   lagSamples;
    float peakNormalized;  // 1.0 = perfect correlation
};

static CorrResult CrossCorrelate(
    const std::vector<float>& ref,
    const std::vector<float>& captured,
    int maxLag)
{
    float refEnergy = 0.0f;
    for (float v : ref)
        refEnergy += v * v;

    if (refEnergy == 0.0f)
        return { -1, 0.0f };

    float bestCorr = -std::numeric_limits<float>::max();
    int   bestLag  = 0;
    int   refLen   = (int)ref.size();
    int   capLen   = (int)captured.size();

    for (int lag = 0; lag < maxLag; ++lag)
    {
        float corr = 0.0f;
        int   count = std::min(refLen, capLen - lag);
        if (count <= 0)
            break;
        for (int i = 0; i < count; ++i)
            corr += ref[i] * captured[i + lag];
        if (std::abs(corr) > bestCorr)
        {
            bestCorr = std::abs(corr);
            bestLag  = lag;
        }
    }

    float captureEnergy = 0.0f;
    for (int i = 0; i < refLen; ++i)
        captureEnergy += captured[i + bestLag] * captured[i + bestLag];
    return { bestLag, captureEnergy > 0.0f ? bestCorr / std::sqrt(refEnergy * captureEnergy) : 0.0f };
}

// ============================================================
// main
// ============================================================
int main(int argc, char* argv[])
{
    if (argc == 2 && std::string(argv[1]) == "--self-test")
    {
        const auto reference = GenerateMls();
        for (int shift = 1; shift < MlsLength; ++shift)
        {
            float correlation = 0.0f;
            for (int i = 0; i < MlsLength; ++i)
                correlation += reference[i] * reference[(i + shift) % MlsLength];
            if (std::abs(correlation + MlsAmp * MlsAmp) > 0.0001f) return 1;
        }
        for (int lag : { 0, 2500, MaxLag - 1 })
        {
            std::vector<float> capture(MlsLength + MaxLag, 0.0f);
            for (int i = 0; i < MlsLength; ++i) capture[i + lag] = -0.01f * reference[i];
            const auto result = CrossCorrelate(reference, capture, MaxLag);
            if (result.lagSamples != lag || result.peakNormalized < 0.99f) return 1;
        }
        const auto silence = CrossCorrelate(reference, std::vector<float>(MlsLength + MaxLag), MaxLag);
        if (silence.peakNormalized != 0.0f) return 1;
        std::cout << "Self-test passed: full-period signal, known delays, inversion, attenuation and silence.\n";
        return 0;
    }
    const auto rig = ReadRigAudioSettings();
    auto bufSize = rig.bufferSize;
    bool showPanel = false;
    bool bufferOverride = false;
    for (int arg = 1; arg < argc; ++arg)
    {
        const std::string value = argv[arg];
        if (value == "--panel") { showPanel = true; continue; }
        if (!bufferOverride && !value.empty() && value.find_first_not_of("0123456789") == std::string::npos)
        {
            try
            {
                if (const auto samples = std::stoul(value); samples > 0u)
                {
                    bufSize = static_cast<unsigned int>(samples);
                    bufferOverride = true;
                    continue;
                }
            }
            catch (const std::out_of_range&) {}
        }
        std::cerr << "Usage: LatencyMeasure.exe [bufferSize] [--panel] or --self-test\n";
        return 1;
    }

    std::cout << "=== Jamma Loopback Latency Measurement ===\n";
    std::cout << "Requested buffer size : " << bufSize << " samples\n";
    std::cout << "SETUP: patch output ch0 to input ch0 before running.\n\n";

    // Generate reference and pre-allocate capture buffer
    auto reference = GenerateMls();
    std::vector<float> captured(MlsLength + MaxLag, 0.0f);

    // Initialise state
    MeasureState state;
    state.reference     = reference.data();
    state.referenceLen  = (int)reference.size();
    state.captured      = captured.data();
    state.captureTarget = MlsLength + MaxLag;

    // Open ASIO stream
    RtAudio rtAudio(RtAudio::WINDOWS_ASIO);

    std::optional<unsigned int> deviceId;
    RtAudio::DeviceInfo device;
    const auto deviceCount = rtAudio.getDeviceCount();
    for (unsigned int id = 0; id < deviceCount; ++id)
    {
        auto info = rtAudio.getDeviceInfo(id);
        if (!info.probed || !info.inputChannels || !info.outputChannels || info.sampleRates.empty()) continue;
        const bool configured = info.name == rig.device;
        if (configured || !deviceId || info.name == "ASIO4ALL v2")
        {
            deviceId = id;
            device = std::move(info);
            if (configured) break;
        }
    }
    if (!deviceId)
    {
        std::cerr << "No duplex ASIO device available.\n";
        return 1;
    }
    if (!rig.device.empty() && rig.device != "default" && rig.device != device.name)
        std::cout << "Rig device unavailable for duplex measurement: " << rig.device << '\n';
    const auto supportsRigRate = std::find(device.sampleRates.begin(), device.sampleRates.end(), rig.sampleRate) != device.sampleRates.end();
    const auto requestedRate = supportsRigRate ? rig.sampleRate : device.sampleRates.front();
    std::cout << "ASIO device           : " << device.name << '\n';
    if (!supportsRigRate)
        std::cout << "Rig rate " << rig.sampleRate << " Hz unavailable; using " << requestedRate << " Hz\n";

    state.numInChannels  = (std::min)(2u, device.inputChannels);
    state.numOutChannels = (std::min)(2u, device.outputChannels);
    RtAudio::StreamParameters inParams;
    inParams.deviceId = *deviceId;
    inParams.nChannels = state.numInChannels;
    RtAudio::StreamParameters outParams;
    outParams.deviceId = *deviceId;
    outParams.nChannels = state.numOutChannels;

    RtAudio::StreamOptions opts;
    opts.numberOfBuffers = 2;

    try
    {
        rtAudio.openStream(
            &outParams, &inParams,
            RTAUDIO_FLOAT32,
            requestedRate,
            &bufSize,
            AudioCallback,
            &state,
            &opts,
            nullptr);
    }
    catch (RtAudioError& err)
    {
        std::cerr << "Failed to open stream: " << err.getMessage() << "\n";
        return 1;
    }

    if (showPanel)
    {
        ASIOControlPanel();
        const auto panelDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (std::chrono::steady_clock::now() < panelDeadline)
        {
            MSG message;
            while (PeekMessage(&message, nullptr, 0, 0, PM_REMOVE))
            { TranslateMessage(&message); DispatchMessage(&message); }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    const auto sampleRate = rtAudio.getStreamSampleRate();
    const auto milliseconds = [sampleRate](long long samples) { return samples * 1000.0 / sampleRate; };
    long long reportedIn  = rtAudio.getInputStreamLatency();
    long long reportedOut = rtAudio.getOutputStreamLatency();

    std::cout << "Actual sample rate       : " << sampleRate << " Hz\n";
    std::cout << "Actual buffer size       : " << bufSize << " samples\n";
    std::cout << "MLS length               : " << MlsLength << " samples ("
              << std::fixed << std::setprecision(1) << milliseconds(MlsLength) << " ms)\n";
    std::cout << "Max lag searched         : " << MaxLag << " samples (" << milliseconds(MaxLag) << " ms)\n";
    std::cout << "Reported input latency   : " << std::setw(5) << reportedIn
              << " samples  (" << std::fixed << std::setprecision(2)
              << milliseconds(reportedIn) << " ms)\n";
    std::cout << "Reported output latency  : " << std::setw(5) << reportedOut
              << " samples  (" << std::fixed << std::setprecision(2)
              << milliseconds(reportedOut) << " ms)\n";
    std::cout << "Reported roundtrip (sum) : " << std::setw(5) << (reportedIn + reportedOut)
              << " samples  (" << std::fixed << std::setprecision(2)
              << milliseconds(reportedIn + reportedOut) << " ms)\n\n";

    std::cout << "Running measurement...\n";

    state.warmupLeft = static_cast<int>((sampleRate * 3u + bufSize - 1u) / bufSize);
    rtAudio.startStream();

    // Wait for the callback to finish — poll, yielding the CPU between checks.
    // This is a one-shot utility; a spin-sleep is appropriate here.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (state.phase.load(std::memory_order_acquire) != Phase::Done &&
        std::chrono::steady_clock::now() < deadline)
    {
        // ASIO4ALL laptop endpoints can need owner-thread COM/window dispatch.
        MSG message;
        while (PeekMessage(&message, nullptr, 0, 0, PM_REMOVE))
        { TranslateMessage(&message); DispatchMessage(&message); }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    const bool completed = state.phase.load(std::memory_order_acquire) == Phase::Done;
    long liveIn = 0, liveOut = 0;
    const auto query = ASIOGetLatencies(&liveIn, &liveOut);
    std::cout << "Live ASIO query status   : " << query << " input=" << liveIn << " output=" << liveOut << " samples\n";
    if (query == ASE_OK) { reportedIn = liveIn; reportedOut = liveOut; }
    if (rtAudio.isStreamRunning())
        rtAudio.stopStream();
    if (rtAudio.isStreamOpen())
        rtAudio.closeStream();
    if (!completed) { std::cerr << "ERROR: Capture timed out.\n"; return 1; }

    std::cout << "Capture complete. Computing cross-correlation...\n\n";

    auto result = CrossCorrelate(reference, captured, MaxLag);
    float capturePeak = 0.0f;
    for (float sample : captured) capturePeak = (std::max)(capturePeak, std::abs(sample));
    std::cout << std::setprecision(6) << "Capture peak=" << capturePeak << " correlation=" << result.peakNormalized
              << " candidate lag=" << result.lagSamples << " samples\n";

    if (result.lagSamples < 0 || result.peakNormalized < 0.3f)
    {
        std::cerr << "ERROR: No signal detected in capture buffer.\n"
                  << "Check cable connection, gain levels, and that the\n"
                  << "input channel is not muted or locked by the ASIO driver.\n";
        return 1;
    }

    double measuredMs = milliseconds(result.lagSamples);

    std::cout << "=== Results ===\n";
    std::cout << "Measured roundtrip       : " << std::setw(5) << result.lagSamples
              << " samples  (" << std::fixed << std::setprecision(2)
              << measuredMs << " ms)\n";
    std::cout << "Correlation peak         : " << std::fixed << std::setprecision(4)
              << result.peakNormalized
              << "  (1.0 = perfect; >0.5 is good)\n";

    long long delta = result.lagSamples - (reportedIn + reportedOut);
    std::cout << "Measured - reported      : " << std::showpos << delta
              << std::noshowpos << " samples  ("
              << std::fixed << std::setprecision(2)
              << milliseconds(delta) << " ms)"
              << "  [unexplained roundtrip difference; one-way split is not measured]\n";

    if (capturePeak >= 0.999f)
    {
        std::cout << "\nWARNING: Capture reached full scale; lower loopback gain and repeat.\n";
    }

    return 0;
}
