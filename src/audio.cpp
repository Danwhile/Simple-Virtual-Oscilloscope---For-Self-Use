#include "audio.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <iterator>
#include <limits>
#include <mutex>
#include <thread>
#include <utility>

namespace scope {
namespace {

using Microsoft::WRL::ComPtr;
using namespace std::chrono_literals;
constexpr DWORD AudioPollMs = 5;
constexpr DWORD CaptureWatchdogMs = 30;
constexpr auto ExclusiveCaptureTimeout = 500ms;
constexpr DWORD DeviceWatchdogMs = 250;
constexpr std::size_t OverviewSize = 4096;
constexpr std::uint64_t HundredNsPerSecond = 10'000'000;
constexpr DWORD AllStreams = static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS);
constexpr DWORD FirstAudioStream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM);
constexpr DWORD MediaSource = static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE);

struct AudioError {
    std::wstring text;
};

struct CloseHandleDeleter {
    void operator()(void* handle) const noexcept { CloseHandle(handle); }
};

using UniqueHandle = std::unique_ptr<void, CloseHandleDeleter>;

void check(HRESULT hr, const wchar_t* operation)
{
    if (SUCCEEDED(hr)) return;
    wchar_t code[16]{};
    swprintf_s(code, L"0x%08X", static_cast<unsigned>(hr));
    throw AudioError{std::wstring(operation) + L"（" + code + L"）"};
}

struct ComApartment {
    ComApartment() { check(CoInitializeEx(nullptr, COINIT_MULTITHREADED), L"COM 初始化失败"); }
    ~ComApartment() { CoUninitialize(); }
};

struct Foundation {
    Foundation() { check(MFStartup(MF_VERSION), L"Windows 音频解码组件初始化失败"); }
    ~Foundation() { MFShutdown(); }
};

std::uint64_t frameFromSeconds(double seconds, std::uint32_t rate)
{
    if (!std::isfinite(seconds) || seconds <= 0 || rate == 0) return 0;
    const auto maxFrames = static_cast<double>(std::numeric_limits<std::int64_t>::max() / 2);
    return static_cast<std::uint64_t>(std::min(seconds * rate, maxFrames) + 0.5);
}

std::uint64_t frameFromTicks(LONGLONG ticks, std::uint32_t rate)
{
    return frameFromSeconds(static_cast<double>(ticks) / HundredNsPerSecond, rate);
}

struct ChannelMap {
    int first = 0;
    int second = -1;
};

ChannelMap selectChannels(int available, int first = 0, int second = 1)
{
    if (available < 2) return {};
    first = std::clamp(first, 0, available - 1);
    second = std::clamp(second, 0, available - 1);
    if (first == second) second = first == 0 ? 1 : 0;
    return {first, second};
}

std::uint32_t encodeMap(ChannelMap channels)
{
    return static_cast<std::uint32_t>(channels.first) |
        (static_cast<std::uint32_t>(channels.second + 1) << 16);
}

ChannelMap decodeMap(std::uint32_t channels)
{
    return {static_cast<int>(channels & 0xffff), static_cast<int>(channels >> 16) - 1};
}

struct PcmFormat {
    std::uint32_t rate = 0;
    int channels = 0;
    int bits = 0;
    std::size_t blockBytes = 0;
    bool floating = false;

    bool valid() const
    {
        const bool widths = floating ? bits == 32 || bits == 64 :
            bits == 8 || bits == 16 || bits == 24 || bits == 32;
        return rate >= 1000 && rate <= 768000 && channels > 0 && channels <= 64 &&
            widths && blockBytes >= static_cast<std::size_t>(channels * (bits / 8));
    }
};

template <typename T>
T loadSample(const BYTE* bytes)
{
    T value{};
    std::memcpy(&value, bytes, sizeof(value));
    return value;
}

float pcmValue(const BYTE* bytes, const PcmFormat& format)
{
    if (format.floating) {
        const double value = format.bits == 32 ? loadSample<float>(bytes) : loadSample<double>(bytes);
        return std::isfinite(value) && std::abs(value) <= std::numeric_limits<float>::max()
            ? static_cast<float>(value) : 0.0f;
    }
    switch (format.bits) {
    case 8: return (static_cast<int>(*bytes) - 128) / 128.0f;
    case 16: return loadSample<std::int16_t>(bytes) / 32768.0f;
    case 24: {
        const auto raw = static_cast<std::int32_t>(bytes[0]) |
            (static_cast<std::int32_t>(bytes[1]) << 8) |
            (static_cast<std::int32_t>(bytes[2]) << 16);
        const auto signedValue = (raw & 0x800000) ? raw - 0x1000000 : raw;
        return signedValue / 8388608.0f;
    }
    default: return static_cast<float>(loadSample<std::int32_t>(bytes) / 2147483648.0);
    }
}

void convertPcm(std::vector<SampleFrame>& target, const BYTE* data, std::size_t frames,
    const PcmFormat& format, ChannelMap map)
{
    target.resize(frames);
    if (!data) return;
    const std::size_t bytes = format.bits / 8;
    for (auto& value : target) {
        value.ch1 = pcmValue(data + map.first * bytes, format);
        if (map.second >= 0) value.ch2 = pcmValue(data + map.second * bytes, format);
        data += format.blockBytes;
    }
}

struct FrameBlock {
    std::uint64_t first = 0;
    std::vector<SampleFrame> data;
    std::uint64_t end() const { return first + data.size(); }
};

class FrameStore {
public:
    struct Range {
        std::uint64_t first = 0;
        std::uint64_t end = 0;
        bool exhausted = false;
        bool broken = false;
    };

    void reset(std::uint64_t from, bool broken = false)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        blocks_.clear();
        range_ = {from, from, false, broken};
    }

    void finish()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        range_.exhausted = true;
    }

    void append(std::shared_ptr<FrameBlock> block, std::uint64_t oldest)
    {
        if (block->data.empty()) return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!blocks_.empty() && block->first != range_.end) {
            blocks_.clear();
            range_.broken = true;
        }
        range_.end = block->end();
        blocks_.push_back(std::move(block));
        while (blocks_.size() > 1 && blocks_.front()->end() <= oldest) blocks_.pop_front();
        range_.first = blocks_.front()->first;
    }

    Range range() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return range_;
    }

    // Capture immutable block pointers while holding the lock. Sample copies
    // for rendering and analysis take place after the producer can continue.
    void copy(std::uint64_t from, std::size_t count, std::vector<SampleFrame>& target) const
    {
        target.clear();
        std::vector<std::shared_ptr<const FrameBlock>> view;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (from < range_.first || from >= range_.end || count == 0) return;
            auto first = std::lower_bound(blocks_.begin(), blocks_.end(), from,
                [](const auto& block, std::uint64_t position) { return block->end() <= position; });
            const auto end = std::min<std::uint64_t>(from + count, range_.end);
            for (; first != blocks_.end() && (*first)->first < end; ++first) view.push_back(*first);
        }
        target.reserve(count);
        for (const auto& block : view) {
            const auto offset = static_cast<std::size_t>(from - block->first);
            const auto length = std::min(count - target.size(), block->data.size() - offset);
            target.insert(target.end(), block->data.begin() + offset, block->data.begin() + offset + length);
            from += length;
        }
    }

private:
    mutable std::mutex mutex_;
    std::deque<std::shared_ptr<const FrameBlock>> blocks_;
    Range range_;
};

void accumulateBucket(OverviewBucket& bucket, const SampleFrame& frame)
{
    if (!bucket.valid) {
        bucket = {frame.ch1, frame.ch1, frame.ch2, frame.ch2, true};
        return;
    }
    bucket.min1 = std::min(bucket.min1, frame.ch1);
    bucket.max1 = std::max(bucket.max1, frame.ch1);
    bucket.min2 = std::min(bucket.min2, frame.ch2);
    bucket.max2 = std::max(bucket.max2, frame.ch2);
}

void mergeBucket(OverviewBucket& bucket, const OverviewBucket& other)
{
    if (!other.valid) return;
    accumulateBucket(bucket, {other.min1, other.min2});
    accumulateBucket(bucket, {other.max1, other.max2});
}

class MediaReader {
public:
    explicit MediaReader(const std::wstring& path)
    {
        check(MFCreateSourceReaderFromURL(path.c_str(), nullptr, reader_.GetAddressOf()), L"无法打开音频文件");
        check(reader_->SetStreamSelection(AllStreams, FALSE), L"无法切换文件音轨");
        check(reader_->SetStreamSelection(FirstAudioStream, TRUE), L"文件没有可读音轨");
        ComPtr<IMFMediaType> requested;
        check(MFCreateMediaType(requested.GetAddressOf()), L"无法配置解码格式");
        check(requested->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio), L"无法配置音频类型");
        check(requested->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float), L"无法配置浮点格式");
        HRESULT hr = reader_->SetCurrentMediaType(FirstAudioStream, nullptr, requested.Get());
        if (FAILED(hr)) {
            check(requested->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM), L"无法配置 PCM 格式");
            check(reader_->SetCurrentMediaType(FirstAudioStream, nullptr, requested.Get()),
                L"当前系统无法解码此音频格式");
        }
        format = mediaFormat();
        if (!format.valid()) throw AudioError{L"音频文件的采样格式不受支持"};
        PROPVARIANT duration{};
        if (SUCCEEDED(reader_->GetPresentationAttribute(MediaSource, MF_PD_DURATION, &duration))) {
            if (duration.vt == VT_UI8) total = frameFromTicks(duration.uhVal.QuadPart, format.rate);
            if (duration.vt == VT_I8) total = frameFromTicks(duration.hVal.QuadPart, format.rate);
        }
        PropVariantClear(&duration);
    }

    void seek(std::uint64_t first)
    {
        PROPVARIANT position{};
        position.vt = VT_I8;
        position.hVal.QuadPart =
            static_cast<LONGLONG>(static_cast<double>(first) * HundredNsPerSecond / format.rate);
        check(reader_->SetCurrentPosition(GUID_NULL, position), L"文件定位失败");
    }

    std::shared_ptr<FrameBlock> next(ChannelMap map, bool& endOfStream)
    {
        while (!endOfStream) {
            DWORD flags = 0;
            LONGLONG time = 0;
            ComPtr<IMFSample> sample;
            check(reader_->ReadSample(FirstAudioStream, 0, nullptr, &flags, &time,
                sample.GetAddressOf()), L"音频解码失败");
            if (flags & MF_SOURCE_READERF_ERROR) throw AudioError{L"音频文件读取出现错误"};
            if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                auto updated = mediaFormat();
                if (!updated.valid() || updated.rate != format.rate || updated.channels != format.channels)
                    throw AudioError{L"音频文件中途更改了采样率或通道数"};
                format = updated;
            }
            endOfStream = (flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0;
            if (!sample) continue;
            ComPtr<IMFMediaBuffer> buffer;
            check(sample->ConvertToContiguousBuffer(buffer.GetAddressOf()), L"解码后的数据无法读取");
            BYTE* bytes = nullptr;
            DWORD length = 0;
            auto block = std::make_shared<FrameBlock>();
            block->first = frameFromTicks(time, format.rate);
            check(buffer->Lock(&bytes, nullptr, &length), L"无法锁定解码数据");
            try {
                convertPcm(block->data, bytes, length / format.blockBytes, format, map);
            } catch (...) {
                buffer->Unlock();
                throw;
            }
            buffer->Unlock();
            if (!block->data.empty()) return block;
        }
        return {};
    }

    PcmFormat format;
    std::uint64_t total = 0;

private:
    PcmFormat mediaFormat()
    {
        ComPtr<IMFMediaType> actual;
        check(reader_->GetCurrentMediaType(FirstAudioStream, actual.GetAddressOf()),
            L"无法获取解码格式");
        GUID subtype{};
        UINT32 channels = 0, rate = 0, bits = 0, alignment = 0;
        check(actual->GetGUID(MF_MT_SUBTYPE, &subtype), L"无法获取 PCM 类型");
        check(actual->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels), L"无法获取通道数");
        check(actual->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate), L"无法获取采样率");
        check(actual->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bits), L"无法获取采样位数");
        if (FAILED(actual->GetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, &alignment))) alignment = channels * (bits / 8);
        return {rate, static_cast<int>(channels), static_cast<int>(bits), alignment, subtype == MFAudioFormat_Float};
    }

    ComPtr<IMFSourceReader> reader_;
};

ComPtr<IMMDevice> deviceById(IMMDeviceEnumerator* enumerator, EDataFlow flow, const std::wstring& id)
{
    if (!enumerator) throw AudioError{L"Windows 音频设备服务不可用"};
    ComPtr<IMMDevice> device;
    const HRESULT hr = id.empty() ? enumerator->GetDefaultAudioEndpoint(flow, eMultimedia, device.GetAddressOf()) :
        enumerator->GetDevice(id.c_str(), device.GetAddressOf());
    check(hr, flow == eCapture ? L"没有可用的麦克风" : L"没有可用的音频输出设备");
    return device;
}

std::vector<DeviceInfo> enumerateDevices(IMMDeviceEnumerator* enumerator, EDataFlow flow)
{
    std::vector<DeviceInfo> result;
    ComPtr<IMMDeviceCollection> devices;
    if (!enumerator || FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, devices.GetAddressOf())))
        return result;
    UINT count = 0;
    if (FAILED(devices->GetCount(&count))) return result;
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> device;
        if (FAILED(devices->Item(i, device.GetAddressOf()))) continue;
        LPWSTR id = nullptr;
        if (FAILED(device->GetId(&id))) continue;
        DeviceInfo info{id, L"音频设备 " + std::to_wstring(i + 1)};
        CoTaskMemFree(id);
        ComPtr<IPropertyStore> properties;
        PROPVARIANT name{};
        if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, properties.GetAddressOf())) &&
            SUCCEEDED(properties->GetValue(PKEY_Device_FriendlyName, &name)) &&
            name.vt == VT_LPWSTR && name.pwszVal) {
            info.name = name.pwszVal;
        }
        PropVariantClear(&name);
        result.push_back(std::move(info));
    }
    return result;
}

class OutputStream {
public:
    OutputStream(IMMDevice* device, std::uint32_t rate)
    {
        check(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
            reinterpret_cast<void**>(client_.GetAddressOf())), L"无法打开音频输出");
        WAVEFORMATEXTENSIBLE format{};
        format.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        format.Format.nChannels = 2;
        format.Format.nSamplesPerSec = rate;
        format.Format.wBitsPerSample = 32;
        format.Format.nBlockAlign = 2 * sizeof(float);
        format.Format.nAvgBytesPerSec = rate * format.Format.nBlockAlign;
        format.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        format.Samples.wValidBitsPerSample = 32;
        format.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
        format.SubFormat = MFAudioFormat_Float;
        check(client_->Initialize(AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
            400'000, 0, &format.Format, nullptr), L"无法以共享模式打开音频输出");
        check(client_->GetBufferSize(&capacity_), L"无法获取输出缓冲区");
        check(client_->GetService(IID_PPV_ARGS(render_.GetAddressOf())), L"无法设置音频输出");
        if (SUCCEEDED(client_->GetService(IID_PPV_ARGS(clock_.GetAddressOf()))))
            clock_->GetFrequency(&clockRate_);
        rate_ = rate;
    }

    ~OutputStream()
    {
        if (started_) client_->Stop();
    }

    std::uint32_t freeFrames() const { return capacity_ - padding(); }

    std::uint64_t played() const
    {
        UINT64 position = 0;
        if (clockRate_ && clock_ && SUCCEEDED(clock_->GetPosition(&position, nullptr))) {
            const auto frames = static_cast<std::uint64_t>(static_cast<double>(position) * rate_ / clockRate_);
            playedFrames_ = std::max(playedFrames_, std::min(frames, submitted));
        } else {
            playedFrames_ = std::max(playedFrames_, submitted - std::min<std::uint64_t>(submitted, padding()));
        }
        return playedFrames_;
    }

    void write(const std::vector<SampleFrame>& frames, bool mono, float gain)
    {
        if (frames.empty()) return;
        const auto count = static_cast<UINT32>(frames.size());
        BYTE* data = nullptr;
        check(render_->GetBuffer(count, &data), L"输出设备已断开或缓冲区不可用");
        auto* samples = reinterpret_cast<float*>(data);
        for (const auto& frame : frames) {
            *samples++ = std::clamp(frame.ch1 * gain, -1.0f, 1.0f);
            *samples++ = std::clamp((mono ? frame.ch1 : frame.ch2) * gain, -1.0f, 1.0f);
        }
        check(render_->ReleaseBuffer(count, gain == 0.0f ? AUDCLNT_BUFFERFLAGS_SILENT : 0),
            L"无法提交音频输出缓冲区");
        submitted += count;
        if (!started_) {
            check(client_->Start(), L"启动音频输出失败");
            started_ = true;
        }
    }

    std::uint64_t submitted = 0;

private:
    UINT32 padding() const
    {
        UINT32 value = 0;
        check(client_->GetCurrentPadding(&value), L"输出设备已断开或不可用");
        return std::min(value, capacity_);
    }

    ComPtr<IAudioClient> client_;
    ComPtr<IAudioRenderClient> render_;
    ComPtr<IAudioClock> clock_;
    UINT64 clockRate_ = 0;
    UINT32 capacity_ = 0;
    std::uint32_t rate_ = 0;
    bool started_ = false;
    mutable std::uint64_t playedFrames_ = 0;
};

PcmFormat captureFormat(const WAVEFORMATEX& wave)
{
    bool floating = wave.wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
    bool supported = floating || wave.wFormatTag == WAVE_FORMAT_PCM;
    if (wave.wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
        wave.cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
        const auto& ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(wave);
        floating = ext.SubFormat == MFAudioFormat_Float;
        supported = floating || ext.SubFormat == MFAudioFormat_PCM;
    }
    return supported ? PcmFormat{
        wave.nSamplesPerSec, wave.nChannels, wave.wBitsPerSample, wave.nBlockAlign, floating
    } : PcmFormat{};
}

WAVEFORMATEXTENSIBLE configuredCaptureFormat(IMMDevice* device)
{
    constexpr PROPERTYKEY audioEngineDeviceFormat{
        {0xf19f064d, 0x82c, 0x4e27, {0xbc, 0x73, 0x68, 0x82, 0xa1, 0xbb, 0x8e, 0x4c}}, 0
    }; // PKEY_AudioEngine_DeviceFormat
    WAVEFORMATEXTENSIBLE format{};
    ComPtr<IPropertyStore> properties;
    PROPVARIANT value{};
    if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, properties.GetAddressOf())) &&
        SUCCEEDED(properties->GetValue(audioEngineDeviceFormat, &value)) &&
        value.vt == VT_BLOB && value.blob.pBlobData &&
        value.blob.cbSize >= offsetof(WAVEFORMATEX, cbSize)) {
        std::memcpy(&format, value.blob.pBlobData,
            std::min<std::size_t>(value.blob.cbSize, sizeof(format)));
        if (format.Format.wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            constexpr WORD extensionBytes = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
            if (value.blob.cbSize < sizeof(format) || format.Format.cbSize < extensionBytes) {
                format = {};
            } else {
                format.Format.cbSize = extensionBytes;
            }
        } else {
            format.Format.cbSize = 0;
        }
    }
    PropVariantClear(&value);
    return format;
}

class InputStream {
    UniqueHandle ready_; // Released after both WASAPI interfaces.
    ComPtr<IAudioClient> client_;

public:
    InputStream(IMMDevice* device, bool exclusiveMode) : exclusive(exclusiveMode)
    {
        activate(device);
        WAVEFORMATEX* waveFormat = nullptr;
        check(client_->GetMixFormat(&waveFormat), L"无法获取麦克风采样格式");
        std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> wave(waveFormat, CoTaskMemFree);
        format = captureFormat(*wave);
        if (!format.valid()) throw AudioError{L"麦克风的采样格式不受支持"};
        if (exclusive) {
            initializeExclusive(device, *wave);
        } else {
            initializeShared(device, wave.get());
            periodMs = sharedPeriodMs();
        }
        check(client_->GetService(IID_PPV_ARGS(capture.GetAddressOf())), L"无法设置麦克风采集");
        check(client_->Start(), L"无法开始麦克风采集");
    }

    ~InputStream() { client_->Stop(); }

    HANDLE readyEvent() const { return ready_.get(); }

    const bool exclusive;
    double periodMs = 0;
    PcmFormat format;
    ComPtr<IAudioCaptureClient> capture;

private:
    void activate(IMMDevice* device)
    {
        check(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
            reinterpret_cast<void**>(client_.ReleaseAndGetAddressOf())), L"无法打开麦克风");
    }

    void initializeShared(IMMDevice* device, const WAVEFORMATEX* wave)
    {
        ready_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (ready_ && (FAILED(client_->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                         0, 0, wave, nullptr)) || FAILED(client_->SetEventHandle(ready_.get())))) {
            // An attempt to initialize a stream can leave the client in use. Open a fresh one for polling.
            activate(device);
            ready_.reset();
        }
        if (!ready_) {
            check(client_->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 350'000, 0, wave, nullptr),
                L"无法启动麦克风。请检查 Windows 麦克风权限");
        }
    }

    double sharedPeriodMs() const
    {
        ComPtr<IAudioClient3> client3;
        if (SUCCEEDED(client_.As(&client3))) {
            WAVEFORMATEX* wave = nullptr;
            UINT32 frames = 0;
            const auto hr = client3->GetCurrentSharedModeEnginePeriod(&wave, &frames);
            std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> periodFormat(wave, CoTaskMemFree);
            if (SUCCEEDED(hr) && periodFormat && periodFormat->nSamplesPerSec && frames)
                return 1000.0 * frames / periodFormat->nSamplesPerSec;
        }
        return 0.0;
    }

    bool supportsExclusive(const WAVEFORMATEX& wave) const
    {
        const auto candidate = captureFormat(wave);
        if (!candidate.valid() || candidate.rate != format.rate || candidate.channels != format.channels)
            return false;
        const auto hr = client_->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &wave, nullptr);
        if (hr == AUDCLNT_E_UNSUPPORTED_FORMAT) return false;
        check(hr, L"无法检查麦克风独占采样格式");
        return hr == S_OK;
    }

    WAVEFORMATEXTENSIBLE exclusiveFormat(IMMDevice* device, const WAVEFORMATEX& mix) const
    {
        auto selected = configuredCaptureFormat(device);
        if (supportsExclusive(selected.Format)) return selected;

        // GetMixFormat returns WAVEFORMATEXTENSIBLE. Keep its sample rate, channels and channel mask.
        selected = reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(mix);
        selected.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        if (supportsExclusive(selected.Format)) return selected;

        selected.SubFormat = MFAudioFormat_PCM;
        const WORD bitDepths[][2]{{32, 24}, {24, 24}, {32, 32}, {16, 16}};
        for (const auto& depth : bitDepths) {
            selected.Format.wBitsPerSample = depth[0];
            selected.Samples.wValidBitsPerSample = depth[1];
            selected.Format.nBlockAlign = static_cast<WORD>(selected.Format.nChannels * (depth[0] / 8));
            selected.Format.nAvgBytesPerSec = selected.Format.nSamplesPerSec * selected.Format.nBlockAlign;
            if (supportsExclusive(selected.Format)) return selected;
            if (format.channels <= 2 && depth[0] == depth[1]) {
                auto pcm = selected;
                pcm.Format.wFormatTag = WAVE_FORMAT_PCM;
                pcm.Format.cbSize = 0;
                if (supportsExclusive(pcm.Format)) return pcm;
            }
        }
        throw AudioError{L"设备不支持以当前采样率和通道数进行独占采集"};
    }

    void initializeExclusive(IMMDevice* device, const WAVEFORMATEX& mix)
    {
        const auto wave = exclusiveFormat(device, mix);
        REFERENCE_TIME period = 0;
        check(client_->GetDevicePeriod(nullptr, &period), L"无法读取独占采集的设备周期");
        if (period <= 0) throw AudioError{L"设备未报告有效的独占采集周期"};
        ready_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!ready_) throw AudioError{L"无法创建独占采集事件"};
        auto initialize = [&] {
            return client_->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                period, period, &wave.Format, nullptr);
        };
        auto hr = initialize();
        if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
            UINT32 alignedFrames = 0;
            check(client_->GetBufferSize(&alignedFrames), L"无法读取独占采集的对齐缓冲区大小");
            if (!alignedFrames) throw AudioError{L"设备未报告有效的独占采集对齐缓冲区"};
            period = static_cast<REFERENCE_TIME>((HundredNsPerSecond * alignedFrames + format.rate / 2) / format.rate);
            activate(device);
            hr = initialize();
        }
        if (hr == AUDCLNT_E_DEVICE_IN_USE) throw AudioError{L"麦克风正被其他程序占用"};
        if (hr == AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED) throw AudioError{L"Windows 未允许此麦克风独占采集"};
        check(hr, L"无法启动麦克风独占采集");
        check(client_->SetEventHandle(ready_.get()), L"无法设置独占采集事件");
        UINT32 bufferFrames = 0;
        check(client_->GetBufferSize(&bufferFrames), L"无法读取独占采集缓冲区大小");
        if (!bufferFrames) throw AudioError{L"设备返回了无效的独占采集缓冲区大小"};
        format = captureFormat(wave.Format);
        periodMs = 1000.0 * bufferFrames / format.rate;
    }
};

struct CapturePacketClock {
    std::uint64_t nextDeviceFrame = 0;
    bool hasAnchor = false;

    // A packet with an invalid timestamp still contains real sample frames. Advance the last valid
    // anchor using the received frame count so the next timestamp can detect a provable gap.
    std::uint64_t advance(AudioStatus& state, UINT32 frames, DWORD flags,
                          UINT64 devicePosition, UINT64 qpcPosition)
    {
        const bool timestampOk = (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) == 0;
        const bool driverBreak = (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0;
        const auto missing = timestampOk && hasAnchor && devicePosition > nextDeviceFrame
            ? devicePosition - nextDeviceFrame : 0;
        const bool rewound = timestampOk && hasAnchor && devicePosition < nextDeviceFrame;
        if (state.capturePackets && (driverBreak || rewound || missing)) {
            ++state.captureDiscontinuities;
            ++state.droppedPackets;
        }
        if (timestampOk) {
            nextDeviceFrame = devicePosition + frames;
            hasAnchor = true;
            state.captureDeviceFrame = devicePosition;
            state.captureQpc100ns = qpcPosition;
        } else {
            ++state.captureTimestampErrors;
            if (hasAnchor) nextDeviceFrame += frames;
        }
        ++state.capturePackets;
        state.captureFramesReceived += frames;
        state.captureMissingFrames += missing;
        return missing;
    }
};

struct Clip {
    Clip(std::wstring filePath, const MediaReader& reader)
        : path(std::move(filePath)), rate(reader.format.rate), available(reader.format.channels),
          total(reader.total), channelMap(encodeMap(selectChannels(available)))
    {
    }

    const std::wstring path;
    const std::uint32_t rate;
    const int available;
    FrameStore samples;
    std::atomic<std::uint64_t> total;
    std::atomic<std::uint32_t> channelMap;
    std::mutex overviewMutex;
    std::vector<OverviewBucket> overview;
};

struct DecodeRequest {
    std::wstring path;
    std::uint64_t job = 0;
    std::uint64_t command = 0;
    std::uint64_t position = 0;
    std::uint64_t priorityPosition = 0;
};

struct DecodeResult {
    std::shared_ptr<Clip> clip;
    std::uint64_t job = 0;
    std::wstring error;
    bool failure = false;
};

struct MonitorSpan {
    std::uint64_t firstOutputFrame = 0;
    std::uint64_t endOutputFrame = 0;
    double firstSourceFrame = 0;
    double step = 1;
};

std::uint64_t earlier(std::uint64_t frame, std::uint64_t count)
{
    return frame > count ? frame - count : 0;
}

} // namespace

struct AudioEngine::Impl {
    Impl()
    {
        commandReady.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!commandReady) throw AudioError{L"无法创建音频线程通知"};
        try {
            decodeThread = std::thread([this] { decodeLoop(); });
            overviewThread = std::thread([this] { overviewLoop(); });
            audioThread = std::thread([this] { audioLoop(); });
        } catch (...) {
            shutdown();
            throw;
        }
    }

    ~Impl() { shutdown(); }

    void shutdown()
    {
        quitting = true;
        SetEvent(commandReady.get());
        decodeChanged.notify_all();
        overviewChanged.notify_all();
        if (audioThread.joinable()) audioThread.join();
        if (decodeThread.joinable()) decodeThread.join();
        if (overviewThread.joinable()) overviewThread.join();
    }

    void post(std::function<void()> fn)
    {
        {
            std::lock_guard<std::mutex> lock(commandsMutex);
            commands.push_back(std::move(fn));
        }
        SetEvent(commandReady.get());
    }

    void publish()
    {
        std::lock_guard<std::mutex> lock(publicMutex);
        publicState = state;
        publicClip = clip;
        publicCapture = capture;
    }

    void refreshDevices()
    {
        auto inputs = enumerateDevices(enumerator.Get(), eCapture);
        auto outputs = enumerateDevices(enumerator.Get(), eRender);
        std::lock_guard<std::mutex> lock(publicMutex);
        inputDevices.swap(inputs);
        outputDevices.swap(outputs);
    }

    void changeOverview(std::shared_ptr<Clip> selected)
    {
        {
            std::lock_guard<std::mutex> lock(overviewRequestMutex);
            overviewClip = std::move(selected);
            ++overviewJob;
        }
        overviewChanged.notify_one();
    }

    void requestFile(std::wstring path)
    {
        {
            std::lock_guard<std::mutex> lock(decodeMutex);
            decodeRequest.path = std::move(path);
            activeJob = ++decodeRequest.job;
            ++decodeRequest.command;
            decodeRequest.position = 0;
            decodeRequest.priorityPosition = 0;
        }
        decodeChanged.notify_one();
    }

    void requestPosition(std::uint64_t requested, bool immediate = false)
    {
        bool notify = false;
        {
            std::lock_guard<std::mutex> lock(decodeMutex);
            if (immediate) {
                decodeRequest.priorityPosition = requested;
                ++decodeRequest.command;
                notify = true;
            }
            const auto threshold = state.sampleRate / 20;
            if (immediate || requested < decodeRequest.position ||
                requested - decodeRequest.position >= threshold) {
                decodeRequest.position = requested;
                notify = true;
            }
        }
        if (notify) decodeChanged.notify_one();
    }

    void publishDecode(DecodeResult result)
    {
        std::lock_guard<std::mutex> lock(decodeMutex);
        if (decodeRequest.job == result.job) {
            decodeResult = std::move(result);
            SetEvent(commandReady.get());
        }
    }

    void releaseRender()
    {
        output.reset();
        continuousFileLoop = false;
        countedFileLoops = 0;
        monitorSpans.clear();
        monitorNext = 0;
        monitorSourceFrame = 0;
    }

    void stopSource()
    {
        releaseRender();
        input.reset();
        clip.reset();
        capture.reset();
        captureEnd = 0;
        captureClock = {};
        captureActivity = {};
        autoplay = false;
        requestFile({});
        changeOverview({});
        const auto epoch = state.epoch + 1;
        const auto outputId = std::move(state.outputId);
        const auto inputId = std::move(state.inputId);
        state = {};
        state.epoch = epoch;
        state.outputId = outputId;
        state.inputId = inputId;
    }

    void load(std::wstring path)
    {
        stopSource();
        state.path = path;
        state.busy = true;
        state.message = L"正在读取音频文件";
        requestFile(std::move(path));
    }

    void pollDecode()
    {
        DecodeResult result;
        {
            std::lock_guard<std::mutex> lock(decodeMutex);
            if (state.busy && !decodeUnavailable.empty()) {
                state.busy = false;
                state.message = decodeUnavailable;
                return;
            }
            if (!decodeResult.job || decodeResult.job != activeJob) return;
            result = std::move(decodeResult);
            decodeResult = {};
        }
        if (result.failure) {
            state.message = std::move(result.error);
            state.busy = false;
            state.playing = false;
            releaseRender();
            if (clip) clip->samples.finish();
            return;
        }
        if (!result.clip) return;
        clip = std::move(result.clip);
        state.path = clip->path;
        state.source = AudioSource::File;
        state.sampleRate = clip->rate;
        applyChannelState(clip->available, decodeMap(clip->channelMap));
        state.totalFrames = clip->total;
        state.loopEnd = static_cast<double>(state.totalFrames) / state.sampleRate;
        state.busy = false;
        state.message.clear();
        changeOverview(clip);
        if (autoplay) playFile();
    }

    void applyChannelState(int available, ChannelMap selected)
    {
        state.availableChannels = available;
        state.channels = selected.second < 0 ? 1 : 2;
        state.channel1 = selected.first;
        state.channel2 = selected.second;
    }

    void configureChannels(int first, int second)
    {
        if (!clip && !input) return;
        const auto map = selectChannels(state.availableChannels, first, second);
        if (map.first == state.channel1 && map.second == state.channel2) return;
        applyChannelState(state.availableChannels, map);
        if (clip) {
            if (output) {
                try {
                    state.positionFrame = outputPosition();
                } catch (const AudioError&) {
                    // The existing file position is still usable if output was removed.
                }
            }
            releaseRender();
            fileAnchor = state.positionFrame;
            ++state.epoch;
            {
                std::lock_guard<std::mutex> lock(decodeMutex);
                clip->channelMap = encodeMap(map);
                clip->samples.reset(state.positionFrame, true);
                decodeRequest.priorityPosition = state.positionFrame;
                decodeRequest.position = state.positionFrame;
                ++decodeRequest.command;
            }
            {
                std::lock_guard<std::mutex> lock(clip->overviewMutex);
                clip->overview.clear();
            }
            decodeChanged.notify_one();
            changeOverview(clip);
        } else {
            ++state.epoch;
            capture->reset(captureEnd, true);
            releaseRender();
        }
    }

    void startCapture(std::wstring id, bool exclusiveLowLatency, std::wstring exclusiveFailure = {})
    {
        const bool sameDevice = input && state.inputId == id;
        const bool monitoring = sameDevice && state.monitoring;
        const bool followMonitor = sameDevice && state.followMonitor;
        const ChannelMap channels = sameDevice ? ChannelMap{state.channel1, state.channel2} : ChannelMap{0, 1};
        stopSource();
        state.inputId = std::move(id);
        try {
            auto selected = deviceById(enumerator.Get(), eCapture, state.inputId);
            if (exclusiveLowLatency) {
                try {
                    input = std::make_unique<InputStream>(selected.Get(), true);
                } catch (const AudioError& error) {
                    exclusiveFailure = error.text;
                }
            }
            if (!input) input = std::make_unique<InputStream>(selected.Get(), false);
        } catch (const AudioError& error) {
            if (exclusiveFailure.empty()) throw;
            state.captureNotice = L"独占低延迟失败，切回共享采集也失败。独占原因：" +
                exclusiveFailure + L"。共享原因：" + error.text;
            throw AudioError{state.captureNotice};
        }
        capture = std::make_shared<FrameStore>();
        state.source = AudioSource::Microphone;
        state.sampleRate = input->format.rate;
        state.captureSession = ++nextCaptureSession;
        state.captureEventDriven = input->readyEvent() != nullptr;
        state.captureExclusive = input->exclusive;
        state.capturePeriodMs = input->periodMs;
        state.monitoring = monitoring;
        state.followMonitor = followMonitor;
        applyChannelState(input->format.channels, selectChannels(input->format.channels,
            channels.first, channels.second < 0 ? 1 : channels.second));
        captureActivity = std::chrono::steady_clock::now();
        if (!exclusiveFailure.empty()) {
            state.captureNotice = L"独占低延迟不可用，已切回共享采集。原因：" + exclusiveFailure;
            state.message = state.captureNotice;
        }
    }

    void recoverCapture(const AudioError& error)
    {
        if (state.captureExclusive) {
            try {
                startCapture(state.inputId, false, error.text);
            } catch (const AudioError& fallbackError) {
                state.message = fallbackError.text;
            }
        } else {
            stopSource();
            state.message = error.text;
        }
    }

    void updateOutput(std::wstring id)
    {
        // Selecting the default again can pick up a changed endpoint.
        if (!id.empty() && id == state.outputId) return;
        if (state.playing && output) {
            try {
                state.positionFrame = outputPosition();
            } catch (const AudioError&) {
                // Keep the last valid clock position if the device was removed.
            }
        }
        releaseRender();
        state.outputId = std::move(id);
        fileAnchor = state.positionFrame;
        state.message.clear();
    }

    void setLoopBounds(bool enabled, double from, double to)
    {
        if (!clip || !std::isfinite(from) || !std::isfinite(to)) return;
        const auto duration = static_cast<double>(state.totalFrames) / clip->rate;
        if (duration > 0) {
            from = std::clamp(from, 0.0, duration);
            to = std::clamp(to, from, duration);
        } else {
            from = std::max(0.0, from);
            to = std::max(from, to);
        }
        if (enabled && to - from < 0.005) {
            state.message = L"A/B 循环需要至少 5 ms 的区间";
            return;
        }
        auto cursor = state.positionFrame;
        if (state.playing && output) {
            try {
                cursor = outputPosition();
            } catch (const AudioError&) {
                // The last published position remains available for restarting.
            }
        }
        state.loopStart = from;
        state.loopEnd = to;
        state.loopEnabled = enabled;
        if (state.playing) {
            const auto a = frameFromSeconds(from, clip->rate);
            const auto b = frameFromSeconds(to, clip->rate);
            jump(state.loopEnabled && (cursor < a || cursor >= b) ? a : cursor);
        }
        state.message.clear();
    }

    void jump(std::uint64_t at)
    {
        if (!clip) return;
        const auto total = clip->total.load();
        if (total) at = std::min(at, total);
        if (state.playing && state.loopEnabled) {
            const auto from = frameFromSeconds(state.loopStart, clip->rate);
            const auto to = frameFromSeconds(state.loopEnd, clip->rate);
            at = std::clamp(at, from, to ? to - 1 : from);
        }
        releaseRender();
        state.positionFrame = at;
        state.message.clear();
        fileAnchor = at;
        ++state.epoch;
        requestPosition(at, true);
    }

    void playFile()
    {
        if (state.busy && !clip) {
            autoplay = true;
            return;
        }
        if (!clip || state.playing) return;
        if ((state.totalFrames && state.positionFrame >= state.totalFrames) ||
            (state.loopEnabled && (state.positionFrame < frameFromSeconds(state.loopStart, clip->rate) ||
                state.positionFrame >= frameFromSeconds(state.loopEnd, clip->rate)))) {
            jump(frameFromSeconds(state.loopEnabled ? state.loopStart : 0.0, clip->rate));
        } else {
            // The offline preview may have shown samples the device has not played yet.
            ++state.epoch;
        }
        fileAnchor = state.positionFrame;
        state.playing = true;
        state.message.clear();
    }

    void pauseFile()
    {
        autoplay = false;
        if (!state.playing) return;
        state.playing = false;
        if (output) {
            try {
                state.positionFrame = outputPosition();
            } catch (const AudioError&) {
                // Last confirmed position is still valid for examining the file.
            }
        }
        releaseRender();
        fileAnchor = state.positionFrame;
        requestPosition(state.positionFrame);
    }

    void updateMonitor(bool enable)
    {
        if (!input || state.monitoring == enable) return;
        releaseRender();
        state.monitoring = enable;
        state.message.clear();
    }

    void ensureOutput()
    {
        if (output) return;
        auto selected = deviceById(enumerator.Get(), eRender, state.outputId);
        output = std::make_unique<OutputStream>(selected.Get(), state.sampleRate);
    }

    std::uint64_t filePosition(std::uint64_t outputFrames, std::uint64_t* loops = nullptr) const
    {
        if (loops) *loops = 0;
        if (!continuousFileLoop) return fileAnchor + outputFrames;
        const auto a = frameFromSeconds(state.loopStart, clip->rate);
        const auto b = frameFromSeconds(state.loopEnd, clip->rate);
        const auto firstRun = b - fileAnchor;
        if (outputFrames < firstRun) return fileAnchor + outputFrames;
        const auto repeatFrames = outputFrames - firstRun;
        if (loops) *loops = 1 + repeatFrames / (b - a);
        return a + repeatFrames % (b - a);
    }

    std::uint64_t outputPosition() const { return filePosition(output->played()); }

    void tickFile()
    {
        state.totalFrames = clip->total.load();
        if (!state.playing) return;
        const auto range = clip->samples.range();
        if (!output && fileAnchor < range.first && range.end > range.first) {
            fileAnchor = range.first;
            ++state.epoch;
        }
        const auto start = output ? outputPosition() : fileAnchor;
        state.positionFrame = start;
        requestPosition(start);
        if (!output && (start < range.first || start >= range.end)) {
            if (range.exhausted && start >= range.end) state.playing = false;
            return;
        }
        ensureOutput();
        std::uint64_t limit = range.end;
        if (state.loopEnabled) {
            const auto from = frameFromSeconds(state.loopStart, clip->rate);
            const auto to = frameFromSeconds(state.loopEnd, clip->rate);
            limit = std::min(limit, to);
            // Loops that fit the cache can be queued across B without
            // stopping the endpoint or resetting its playback clock.
            if (from >= range.first && to <= range.end && to - from <= static_cast<std::uint64_t>(clip->rate) * 12)
                continuousFileLoop = true;
        }
        const auto available = output->freeFrames();
        auto next = filePosition(output->submitted);
        if (limit > next && available) {
            if (continuousFileLoop) {
                renderBuffer.clear();
                renderBuffer.reserve(available);
                while (renderBuffer.size() < available && limit > next) {
                    const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(
                        limit - next, available - renderBuffer.size()));
                    clip->samples.copy(next, count, loopBuffer);
                    if (loopBuffer.empty()) break;
                    renderBuffer.insert(renderBuffer.end(), loopBuffer.begin(), loopBuffer.end());
                    next = filePosition(output->submitted + renderBuffer.size());
                }
            } else {
                const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(limit - next, available));
                clip->samples.copy(next, count, renderBuffer);
            }
            output->write(renderBuffer, state.channels == 1, volume);
        }
        std::uint64_t loops = 0;
        const auto playhead = filePosition(output->played(), &loops);
        state.positionFrame = playhead;
        if (continuousFileLoop) {
            state.epoch += loops - countedFileLoops;
            countedFileLoops = loops;
            return;
        }
        if (state.loopEnabled && playhead >= frameFromSeconds(state.loopEnd, clip->rate)) {
            jump(frameFromSeconds(state.loopStart, clip->rate));
        } else if (range.exhausted && playhead >= range.end) {
            pauseFile();
        } else if (next >= range.end && playhead >= range.end) {
            // The decoder has not reached the next samples. Restart the
            // hardware clock from this source position when they arrive.
            releaseRender();
            fileAnchor = playhead;
        }
    }

    bool readCapturePacket()
    {
        auto* client = input->capture.Get();
        BYTE* bytes = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        UINT64 devicePosition = 0;
        UINT64 qpcPosition = 0;
        const HRESULT hr = client->GetBuffer(&bytes, &frames, &flags, &devicePosition, &qpcPosition);
        if (hr == AUDCLNT_S_BUFFER_EMPTY || (input->exclusive && hr == AUDCLNT_E_BUFFER_ERROR)) return false;
        check(hr, L"麦克风采集缓冲区不可用");
        std::shared_ptr<FrameBlock> block;
        try {
            block = std::make_shared<FrameBlock>();
            convertPcm(block->data, flags & AUDCLNT_BUFFERFLAGS_SILENT ? nullptr : bytes, frames,
                input->format, {state.channel1, state.channel2});
        } catch (...) {
            client->ReleaseBuffer(frames);
            throw;
        }
        check(client->ReleaseBuffer(frames), L"无法释放麦克风缓冲区");
        const auto previousDiscontinuities = state.captureDiscontinuities;
        const auto missing = captureClock.advance(state, frames, flags, devicePosition, qpcPosition);
        if (state.captureDiscontinuities != previousDiscontinuities) {
            ++state.epoch;
            captureEnd += missing;
            capture->reset(captureEnd, true);
            releaseRender();
        }
        block->first = captureEnd;
        captureEnd += frames;
        capture->append(std::move(block), earlier(captureEnd, static_cast<std::uint64_t>(state.sampleRate) * 12));
        return true;
    }

    void tickCapture(bool captureSignaled)
    {
        if (input->exclusive) {
            // An exclusive event owns one buffer. GetNextPacketSize is only supported in shared mode.
            const auto now = std::chrono::steady_clock::now();
            if (captureSignaled && readCapturePacket()) {
                captureActivity = now;
            } else {
                if (now - captureActivity >= ExclusiveCaptureTimeout)
                    throw AudioError{L"独占采集在 500 ms 内未交付新的采样"};
                return;
            }
        } else {
            const auto packetsBefore = state.capturePackets;
            while (true) {
                UINT32 available = 0;
                check(input->capture->GetNextPacketSize(&available), L"麦克风已断开或不可用");
                if (!available || !readCapturePacket()) break;
            }
            if (state.capturePackets == packetsBefore) return;
        }
        ++state.captureUpdates;
        state.captureHeadFrame = captureEnd;
        state.positionFrame = captureEnd;
    }

    void tickMonitor()
    {
        const auto rate = state.sampleRate;
        const auto range = capture->range();
        const auto targetLatency = std::max<std::uint32_t>(32, rate / 22);
        if (range.end - range.first < targetLatency) return;
        if (!output) {
            ensureOutput();
            monitorNext = static_cast<double>(range.end - targetLatency);
            monitorSourceFrame = static_cast<std::uint64_t>(monitorNext);
        }
        const auto played = output->played();
        while (monitorSpans.size() > 1 && played >= monitorSpans.front().endOutputFrame) monitorSpans.pop_front();
        if (!monitorSpans.empty()) {
            const auto& span = monitorSpans.front();
            auto offset = std::clamp(played, span.firstOutputFrame, span.endOutputFrame) - span.firstOutputFrame;
            monitorSourceFrame = static_cast<std::uint64_t>(span.firstSourceFrame + offset * span.step);
        }
        if (state.followMonitor) state.positionFrame = monitorSourceFrame;
        const double ahead = static_cast<double>(range.end) - monitorNext;
        if (monitorNext < range.first || ahead < 2.0) {
            if (output->submitted == played) releaseRender();
            return;
        }
        const double step = std::clamp(1.0 + (ahead - static_cast<double>(targetLatency) * 0.6) / rate * 0.02,
            0.995, 1.005);
        const auto desired = std::min<std::size_t>(output->freeFrames(), static_cast<std::size_t>((ahead - 1) / step));
        if (desired == 0) return;
        const auto first = static_cast<std::uint64_t>(monitorNext);
        const double offset = monitorNext - first;
        capture->copy(first, static_cast<std::size_t>(offset + (desired - 1) * step) + 2, monitorBuffer);
        if (monitorBuffer.size() < 2) return;
        renderBuffer.clear();
        renderBuffer.reserve(desired);
        for (std::size_t i = 0; i < desired; ++i) {
            const double position = offset + i * step;
            const auto j = static_cast<std::size_t>(position);
            if (j + 1 >= monitorBuffer.size()) break;
            const auto fraction = static_cast<float>(position - j);
            const auto& a = monitorBuffer[j];
            const auto& b = monitorBuffer[j + 1];
            renderBuffer.push_back({a.ch1 + (b.ch1 - a.ch1) * fraction, a.ch2 + (b.ch2 - a.ch2) * fraction});
        }
        const auto wasSubmitted = output->submitted;
        output->write(renderBuffer, state.channels == 1, monitorVolume);
        if (!renderBuffer.empty()) {
            monitorSpans.push_back({wasSubmitted, output->submitted, monitorNext, step});
            monitorNext += renderBuffer.size() * step;
        }
    }

    void audioLoop()
    {
        try {
            ComApartment com;
            CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(enumerator.GetAddressOf()));
            UniqueHandle pollTimer(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                TIMER_MODIFY_STATE | SYNCHRONIZE));
            bool pollTimerActive = false;
            auto nextRefresh = std::chrono::steady_clock::time_point{};
            while (!quitting) {
                const HANDLE captureReady = input ? input->readyEvent() : nullptr;
                const auto captureSession = state.captureSession;
                const bool needsPolling = state.playing || (input && (!captureReady || state.monitoring));
                if (pollTimer && needsPolling != pollTimerActive) {
                    if (needsPolling) {
                        LARGE_INTEGER due{};
                        due.QuadPart = -static_cast<LONGLONG>(AudioPollMs) * 10000;
                        if (!SetWaitableTimer(pollTimer.get(), &due, static_cast<LONG>(AudioPollMs), nullptr, nullptr, FALSE))
                            pollTimer.reset();
                    } else {
                        CancelWaitableTimer(pollTimer.get());
                    }
                    pollTimerActive = needsPolling && pollTimer != nullptr;
                }
                HANDLE events[3]{commandReady.get()};
                DWORD eventCount = 1;
                if (captureReady) events[eventCount++] = captureReady;
                if (pollTimerActive) events[eventCount++] = pollTimer.get();
                // The watchdog also detects a device unplug on drivers that stop signaling the capture event.
                const DWORD timeout = needsPolling && !pollTimerActive ? AudioPollMs :
                    captureReady ? CaptureWatchdogMs : DeviceWatchdogMs;
                const auto wake = WaitForMultipleObjects(eventCount, events, FALSE, timeout);
                if (wake == WAIT_FAILED)
                    throw AudioError{L"音频线程等待失败"};
                if (quitting) break;
                std::deque<std::function<void()>> pending;
                {
                    std::lock_guard<std::mutex> lock(commandsMutex);
                    pending.swap(commands);
                }
                if (quitting) break;
                for (auto& action : pending) {
                    try {
                        action();
                    } catch (const AudioError& error) {
                        state.message = error.text;
                    }
                }
                pollDecode();
                if (clip) {
                    try {
                        tickFile();
                    } catch (const AudioError& error) {
                        pauseFile();
                        state.message = error.text;
                    }
                }
                if (input) {
                    try {
                        const bool captureSignaled = captureReady && wake == WAIT_OBJECT_0 + 1 &&
                            state.captureSession == captureSession;
                        tickCapture(captureSignaled);
                    } catch (const AudioError& error) {
                        recoverCapture(error);
                    }
                    if (state.monitoring && input) {
                        try {
                            tickMonitor();
                        } catch (const AudioError& error) {
                            updateMonitor(false);
                            state.message = error.text;
                        }
                    }
                }
                publish();
                if (std::chrono::steady_clock::now() >= nextRefresh) {
                    refreshDevices();
                    nextRefresh = std::chrono::steady_clock::now() + 2s;
                }
            }
            releaseRender();
            input.reset();
            enumerator.Reset();
        } catch (const AudioError& error) {
            state.message = error.text;
            publish();
        } catch (...) {
            state.message = L"Windows 音频线程意外停止";
            publish();
        }
    }

    void decodeLoop()
    {
        try {
            ComApartment com;
            Foundation foundation;
            std::unique_ptr<MediaReader> reader;
            std::shared_ptr<Clip> reading;
            std::uint64_t job = 0, command = 0;
            std::uint64_t nextFrame = 0;
            std::uint64_t oldest = 0;
            ChannelMap map;
            bool end = false, firstAfterSeek = true;
            while (!quitting) {
                DecodeRequest wanted;
                {
                    std::unique_lock<std::mutex> lock(decodeMutex);
                    decodeChanged.wait_for(lock, 8ms, [&] {
                        return quitting || job != decodeRequest.job || command != decodeRequest.command ||
                            (reading && !end && nextFrame < decodeRequest.position +
                                static_cast<std::uint64_t>(reading->rate) * 11);
                    });
                    wanted = decodeRequest;
                }
                if (quitting) break;
                try {
                    if (job != wanted.job) {
                        job = wanted.job;
                        command = wanted.command;
                        reader.reset();
                        reading.reset();
                        if (wanted.path.empty()) continue;
                        reader = std::make_unique<MediaReader>(wanted.path);
                        reading = std::make_shared<Clip>(wanted.path, *reader);
                        map = decodeMap(reading->channelMap);
                        oldest = nextFrame = 0;
                        end = false;
                        firstAfterSeek = true;
                        publishDecode({reading, job, {}, false});
                    }
                    if (!reader || !reading) continue;
                    if (command != wanted.command) {
                        command = wanted.command;
                        const auto range = reading->samples.range();
                        const auto position = wanted.priorityPosition;
                        const auto requestedMap = decodeMap(reading->channelMap);
                        const bool changedMap = encodeMap(map) != encodeMap(requestedMap);
                        if (changedMap || position < range.first || position >= range.end) {
                            map = requestedMap;
                            // Decode a short history before a new playhead.
                            // The source reader may seek to an earlier packet.
                            nextFrame = earlier(position, reading->rate / 4);
                            reader->seek(nextFrame);
                            reading->samples.reset(nextFrame, true);
                            oldest = nextFrame;
                            end = false;
                            firstAfterSeek = true;
                        }
                    }
                    if (end || nextFrame >= wanted.position + static_cast<std::uint64_t>(reading->rate) * 11) continue;
                    auto block = reader->next(map, end);
                    std::lock_guard<std::mutex> lock(decodeMutex);
                    if (decodeRequest.job != job || encodeMap(map) != reading->channelMap) continue;
                    if (block && (!firstAfterSeek || block->end() > nextFrame)) {
                        if (firstAfterSeek && block->first < nextFrame) {
                            const auto skip = static_cast<std::size_t>(nextFrame - block->first);
                            block->data.erase(block->data.begin(), block->data.begin() + skip);
                            block->first = nextFrame;
                        } else if (!firstAfterSeek) {
                            // Decoder timestamps are rounded to 100 ns and
                            // some compressed streams report per-packet offsets.
                            block->first = nextFrame;
                        } else if (block->first > nextFrame) {
                            const auto missing = block->first - nextFrame;
                            if (missing <= reading->rate) {
                                auto prefix = std::make_shared<FrameBlock>();
                                prefix->first = nextFrame;
                                prefix->data.resize(static_cast<std::size_t>(missing));
                                reading->samples.append(std::move(prefix), oldest);
                            }
                        }
                        firstAfterSeek = false;
                        nextFrame = block->end();
                        oldest = earlier(wanted.position, static_cast<std::uint64_t>(reading->rate) * 12);
                        reading->samples.append(std::move(block), oldest);
                    }
                    if (end) {
                        reading->samples.finish();
                        if (!firstAfterSeek) reading->total = nextFrame;
                    }
                } catch (const AudioError& error) {
                    publishDecode({{}, job, error.text, true});
                    reader.reset();
                    reading.reset();
                }
            }
        } catch (const AudioError& error) {
            std::lock_guard<std::mutex> lock(decodeMutex);
            decodeUnavailable = error.text;
            SetEvent(commandReady.get());
        } catch (...) {
            std::lock_guard<std::mutex> lock(decodeMutex);
            decodeUnavailable = L"音频文件解码线程意外停止";
            SetEvent(commandReady.get());
        }
    }

    void overviewLoop()
    {
        try {
            ComApartment com;
            Foundation foundation;
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            std::uint64_t seen = 0;
            while (!quitting) {
                std::shared_ptr<Clip> active;
                {
                    std::unique_lock<std::mutex> lock(overviewRequestMutex);
                    overviewChanged.wait(lock, [&] { return quitting || seen != overviewJob; });
                    if (quitting) break;
                    seen = overviewJob;
                    active = overviewClip;
                }
                const auto length = active ? active->total.load() : 0;
                if (!length) continue;
                try {
                    MediaReader reader(active->path);
                    const auto map = decodeMap(active->channelMap);
                    std::vector<OverviewBucket> bins(OverviewSize);
                    std::uint64_t position = 0;
                    auto nextPublish = std::chrono::steady_clock::time_point{};
                    bool end = false;
                    while (!end && !quitting) {
                        {
                            std::lock_guard<std::mutex> lock(overviewRequestMutex);
                            if (seen != overviewJob) break;
                        }
                        auto block = reader.next(map, end);
                        if (block) {
                            for (const auto& frame : block->data) {
                                const auto index = static_cast<std::size_t>(
                                    static_cast<double>(position++) * OverviewSize / length);
                                accumulateBucket(bins[std::min(index, OverviewSize - 1)], frame);
                            }
                        }
                        const auto now = std::chrono::steady_clock::now();
                        if (end || now >= nextPublish) {
                            std::lock_guard<std::mutex> requestLock(overviewRequestMutex);
                            if (seen != overviewJob) break;
                            std::lock_guard<std::mutex> cacheLock(active->overviewMutex);
                            if (encodeMap(map) != active->channelMap) break;
                            active->overview = bins;
                            nextPublish = now + 150ms;
                        }
                    }
                } catch (const AudioError&) {
                    // File inspection remains available if the overview fails.
                }
            }
        } catch (...) {
            // A separate, optional overview worker must not stop playback.
        }
    }

    std::atomic<bool> quitting{false};
    std::atomic<float> volume{0.65f};
    std::atomic<float> monitorVolume{0.12f};
    std::thread audioThread;
    std::thread decodeThread;
    std::thread overviewThread;
    std::mutex commandsMutex;
    UniqueHandle commandReady;
    std::deque<std::function<void()>> commands;

    std::mutex publicMutex;
    AudioStatus publicState;
    std::shared_ptr<Clip> publicClip;
    std::shared_ptr<FrameStore> publicCapture;
    std::vector<DeviceInfo> inputDevices, outputDevices;

    std::mutex decodeMutex;
    std::condition_variable decodeChanged;
    DecodeRequest decodeRequest;
    DecodeResult decodeResult;
    std::wstring decodeUnavailable;

    std::mutex overviewRequestMutex;
    std::condition_variable overviewChanged;
    std::shared_ptr<Clip> overviewClip;
    std::uint64_t overviewJob = 0;

    AudioStatus state;
    std::shared_ptr<Clip> clip;
    std::shared_ptr<FrameStore> capture;
    ComPtr<IMMDeviceEnumerator> enumerator;
    std::unique_ptr<InputStream> input;
    std::unique_ptr<OutputStream> output;

    std::uint64_t activeJob = 0;
    bool autoplay = false;
    std::uint64_t fileAnchor = 0;
    bool continuousFileLoop = false;
    std::uint64_t countedFileLoops = 0;
    std::uint64_t captureEnd = 0, nextCaptureSession = 0;
    CapturePacketClock captureClock;
    std::chrono::steady_clock::time_point captureActivity;
    std::uint64_t monitorSourceFrame = 0;
    double monitorNext = 0;
    std::deque<MonitorSpan> monitorSpans;
    std::vector<SampleFrame> renderBuffer, monitorBuffer, loopBuffer;
};

AudioEngine::AudioEngine() : impl_(std::make_unique<Impl>()) {}
AudioEngine::~AudioEngine() = default;

void AudioEngine::loadFile(std::wstring path)
{
    impl_->post([engine = impl_.get(), path = std::move(path)] { engine->load(path); });
}

void AudioEngine::play()
{
    impl_->post([engine = impl_.get()] { engine->playFile(); });
}

void AudioEngine::pause()
{
    impl_->post([engine = impl_.get()] { engine->pauseFile(); });
}

void AudioEngine::seek(double seconds)
{
    impl_->post([engine = impl_.get(), seconds] { engine->jump(frameFromSeconds(seconds, engine->state.sampleRate)); });
}

void AudioEngine::setLoop(bool enabled, double from, double to)
{
    impl_->post([engine = impl_.get(), enabled, from, to] { engine->setLoopBounds(enabled, from, to); });
}

void AudioEngine::startMicrophone(std::wstring id, bool exclusiveLowLatency)
{
    impl_->post([engine = impl_.get(), id = std::move(id), exclusiveLowLatency] {
        engine->startCapture(id, exclusiveLowLatency);
    });
}

void AudioEngine::setOutputDevice(std::wstring id)
{
    impl_->post([engine = impl_.get(), id = std::move(id)] { engine->updateOutput(id); });
}

void AudioEngine::setChannels(int first, int second)
{
    impl_->post([engine = impl_.get(), first, second] { engine->configureChannels(first, second); });
}

void AudioEngine::setMonitor(bool enabled)
{
    impl_->post([engine = impl_.get(), enabled] { engine->updateMonitor(enabled); });
}

void AudioEngine::setFollowMonitor(bool enabled)
{
    impl_->post([engine = impl_.get(), enabled] {
        if (engine->state.followMonitor != enabled && engine->input) ++engine->state.epoch;
        engine->state.followMonitor = enabled;
    });
}

void AudioEngine::setVolume(float value)
{
    impl_->volume = std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) : 0.0f;
}

void AudioEngine::setMonitorVolume(float value)
{
    impl_->monitorVolume = std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) : 0.0f;
}

void AudioEngine::stop()
{
    impl_->post([engine = impl_.get()] { engine->stopSource(); });
}

std::vector<DeviceInfo> AudioEngine::devices(bool input) const
{
    std::lock_guard<std::mutex> lock(impl_->publicMutex);
    return input ? impl_->inputDevices : impl_->outputDevices;
}

AudioStatus AudioEngine::status() const
{
    std::lock_guard<std::mutex> lock(impl_->publicMutex);
    return impl_->publicState;
}

SignalWindow AudioEngine::window(std::size_t maxFrames) const
{
    AudioStatus status;
    std::shared_ptr<Clip> clip;
    std::shared_ptr<FrameStore> capture;
    {
        std::lock_guard<std::mutex> lock(impl_->publicMutex);
        status = impl_->publicState;
        clip = impl_->publicClip;
        capture = impl_->publicCapture;
    }
    SignalWindow window;
    window.epoch = status.epoch;
    window.sampleRate = status.sampleRate ? status.sampleRate : 48000;
    window.channels = status.channels;
    const auto* samples = clip ? &clip->samples : capture.get();
    if (!samples || maxFrames == 0) return window;
    const auto range = samples->range();
    const auto position = status.positionFrame;
    if (position < range.first || position > range.end || range.first == range.end) return window;
    auto first = std::max(range.first, earlier(position, maxFrames));
    auto end = position;
    if (clip && status.playing && status.loopEnabled) {
        first = std::max(first, std::min(end, frameFromSeconds(status.loopStart, status.sampleRate)));
    } else if (clip && !status.playing && end == first) {
        // At the file origin, a stopped transport can preview the first samples.
        // Otherwise the paused waveform ends at the last confirmed playhead.
        end = std::min(range.end, first + maxFrames);
    }
    window.firstFrame = first;
    window.discontinuity = range.broken && first == range.first;
    samples->copy(first, static_cast<std::size_t>(end - first), window.frames);
    return window;
}

std::vector<OverviewBucket> AudioEngine::overview(std::size_t count) const
{
    if (!count) return {};
    std::shared_ptr<Clip> clip;
    {
        std::lock_guard<std::mutex> lock(impl_->publicMutex);
        clip = impl_->publicClip;
    }
    if (!clip) return {};
    std::vector<OverviewBucket> bins;
    {
        std::lock_guard<std::mutex> lock(clip->overviewMutex);
        bins = clip->overview;
    }
    if (bins.empty()) return {};
    std::vector<OverviewBucket> result(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto first = i * bins.size() / count;
        const auto end = std::min(bins.size(), std::max(first + 1, (i + 1) * bins.size() / count));
        for (auto bin = first; bin < end; ++bin) mergeBucket(result[i], bins[bin]);
    }
    return result;
}

} // namespace scope
