#pragma once

#include "scope_types.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace scope {

enum class AudioSource { None, File, Microphone };

struct DeviceInfo {
    std::wstring id;
    std::wstring name;
};

struct AudioStatus {
    AudioSource source = AudioSource::None;
    std::wstring path;
    std::wstring message;
    std::wstring inputId;
    std::wstring outputId;
    std::uint32_t sampleRate = 0;
    int channels = 0;
    int availableChannels = 0;
    int channel1 = 0;
    int channel2 = -1;
    std::uint64_t positionFrame = 0;
    std::uint64_t totalFrames = 0;
    std::uint64_t epoch = 0;
    std::uint64_t droppedPackets = 0;
    std::uint64_t captureSession = 0;
    std::uint64_t captureFramesReceived = 0;
    std::uint64_t captureMissingFrames = 0;
    std::uint64_t captureDiscontinuities = 0;
    std::uint64_t captureTimestampErrors = 0;
    std::uint64_t capturePackets = 0;
    std::uint64_t captureUpdates = 0;
    std::uint64_t captureHeadFrame = 0;
    std::uint64_t captureDeviceFrame = 0; // First device frame of the latest timestamped packet.
    std::uint64_t captureQpc100ns = 0;    // QPC timestamp paired with captureDeviceFrame.
    bool captureEventDriven = false;
    bool captureExclusive = false;
    double capturePeriodMs = 0;
    std::wstring captureNotice;
    bool playing = false;
    bool monitoring = false;
    bool followMonitor = false;
    bool busy = false;
    bool loopEnabled = false;
    double loopStart = 0.0;
    double loopEnd = 0.0;
};

struct OverviewBucket {
    float min1 = 0;
    float max1 = 0;
    float min2 = 0;
    float max2 = 0;
    bool valid = false;
};

class AudioEngine {
public:
    AudioEngine();
    ~AudioEngine();
    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator=(const AudioEngine&) = delete;

    void loadFile(std::wstring path);
    void play();
    void pause();
    void seek(double seconds);
    void setLoop(bool enabled, double from, double to);
    void startMicrophone(std::wstring id = {}, bool exclusiveLowLatency = false);
    void setOutputDevice(std::wstring id);
    void setChannels(int first, int second);
    void setMonitor(bool enabled);
    void setFollowMonitor(bool enabled);
    void setVolume(float gain);
    void setMonitorVolume(float gain);
    void stop();

    std::vector<DeviceInfo> devices(bool input) const;
    AudioStatus status() const;
    SignalWindow window(std::size_t maxFrames) const;
    std::vector<OverviewBucket> overview(std::size_t count) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace scope
