#pragma once

#include <cstdint>
#include <vector>

namespace scope {

struct SampleFrame {
    float ch1 = 0;
    float ch2 = 0;
};

struct SignalWindow {
    std::vector<SampleFrame> frames;
    uint64_t firstFrame = 0;
    uint64_t epoch = 0;
    uint32_t sampleRate = 48000;
    int channels = 0;
    bool discontinuity = false;
};

} // namespace scope
