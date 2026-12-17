#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <mmdeviceapi.h>
#include <wrl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>

using Microsoft::WRL::ComPtr;
constexpr size_t kFrameSamples = 480;
constexpr size_t kCapacity = 4800;
std::atomic<bool> stopping{false};
HANDLE main_thread = nullptr;

BOOL WINAPI StopHandler(DWORD event) {
    if (event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT || event == CTRL_CLOSE_EVENT) {
        stopping = true;
        if (main_thread) CancelSynchronousIo(main_thread);
        return TRUE;
    }
    return FALSE;
}

struct Handle {
    HANDLE value = nullptr;
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

// Keep at most 200 ms: delayed consumers must not turn stale music into a long tail.
class SampleQueue {
public:
    void Push(const int16_t* data, size_t count, bool silence) {
        for (size_t i = 0; i < count; ++i) {
            if (size_ == kCapacity) { head_ = (head_ + 1) % kCapacity; --size_; ++dropped; }
            samples_[(head_ + size_) % kCapacity] = silence ? 0 : data[i];
            ++size_;
        }
    }
    void Read(std::array<int16_t, kFrameSamples>& frame) {
        frame.fill(0);
        size_t count = std::min(size_, frame.size());
        for (size_t i = 0; i < count; ++i) frame[i] = samples_[(head_ + i) % kCapacity];
        head_ = (head_ + count) % kCapacity;
        size_ -= count;
        silence_samples += frame.size() - count;
    }
    void Clear() { dropped += size_; size_ = 0; head_ = 0; }
    size_t Size() const { return size_; }
    uint64_t dropped = 0;
    uint64_t silence_samples = 0;
private:
    std::array<int16_t, kCapacity> samples_{};
    size_t head_ = 0;
    size_t size_ = 0;
};

class Activation final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
    Microsoft::WRL::FtmBase, IActivateAudioInterfaceCompletionHandler> {
public:
    Activation() { completed.value = CreateEventW(nullptr, TRUE, FALSE, nullptr); }
    STDMETHOD(ActivateCompleted)(IActivateAudioInterfaceAsyncOperation* operation) override {
        HRESULT result = E_FAIL;
        ComPtr<IUnknown> unknown;
        status = operation->GetActivateResult(&result, &unknown);
        if (SUCCEEDED(status)) status = result;
        if (SUCCEEDED(status)) status = unknown.As(&client);
        SetEvent(completed.value);
        return S_OK;
    }
    Handle completed;
    HRESULT status = E_PENDING;
    ComPtr<IAudioClient> client;
};

int Fail(const char* stage, HRESULT status) {
    std::fprintf(stderr, "CAPTURE_ERROR stage=%s hr=0x%08lX\n", stage,
                 static_cast<unsigned long>(status));
    return 2;
}

bool WriteFrame(HANDLE output, const std::array<int16_t, kFrameSamples>& frame) {
    const BYTE* data = reinterpret_cast<const BYTE*>(frame.data());
    DWORD remaining = static_cast<DWORD>(frame.size() * sizeof(int16_t));
    while (remaining && !stopping) {
        DWORD written = 0;
        if (!WriteFile(output, data, remaining, &written, nullptr) || written == 0) return false;
        remaining -= written;
        data += written;
    }
    return remaining == 0;
}

bool ParsePositive(const wchar_t* text, uint32_t& value) {
    if (!text || !*text) return false;
    uint64_t number = 0;
    for (const wchar_t* p = text; *p; ++p) {
        if (*p < L'0' || *p > L'9') return false;
        number = number * 10 + (*p - L'0');
        if (number > std::numeric_limits<uint32_t>::max()) return false;
    }
    if (number == 0) return false;
    value = static_cast<uint32_t>(number);
    return true;
}

int SelfTest() {
    int failures = 0, checks = 0;
    auto check = [&](bool condition, const char* label) {
        ++checks;
        if (!condition) { ++failures; std::fprintf(stderr, "FAIL %s\n", label); }
    };
    SampleQueue q;
    std::array<int16_t, kFrameSamples> input{}, output{};
    for (size_t i = 0; i < input.size(); ++i) input[i] = static_cast<int16_t>(i - 240);
    q.Push(input.data(), 137, false);
    q.Push(input.data() + 137, input.size() - 137, false);
    q.Read(output);
    check(output == input, "split capture packets retain exact signed PCM samples");
    check(q.Size() == 0, "frame consumes exactly 480 samples");
    q.Push(nullptr, 480, true);
    q.Read(output);
    check(std::all_of(output.begin(), output.end(), [](int16_t x) { return x == 0; }),
          "silent WASAPI packets never dereference null input");
    q.Push(input.data(), 10, false);
    q.Read(output);
    check(std::equal(output.begin(), output.begin() + 10, input.begin()) &&
          std::all_of(output.begin() + 10, output.end(), [](int16_t x) { return x == 0; }),
          "partial underflow retains real samples and zero pads");
    check(q.silence_samples == 470, "underflow accounting");
    for (size_t i = 0; i < kCapacity / kFrameSamples + 1; ++i) q.Push(input.data(), 480, false);
    check(q.Size() == kCapacity && q.dropped == 480, "queue drops stale audio at fixed limit");
    q.Clear();
    q.Read(output);
    check(std::all_of(output.begin(), output.end(), [](int16_t x) { return x == 0; }),
          "clear removes pending audio");
    uint32_t parsed = 0;
    check(ParsePositive(L"123", parsed) && parsed == 123, "numeric PID accepted");
    check(!ParsePositive(L"0", parsed) && !ParsePositive(L"-1", parsed) &&
          !ParsePositive(L"4294967296", parsed) && !ParsePositive(L"12x", parsed),
          "invalid and overflowing arguments rejected");
    check(sizeof(output) == 960 && sizeof(int16_t) == 2, "20ms wire frame is exactly 960 bytes");
    std::fprintf(stderr, "SELF_TEST checks=%d failures=%d\n", checks, failures);
    return failures ? 1 : 0;
}

int Capture(DWORD target_pid, uint32_t seconds) {
    Handle target{OpenProcess(SYNCHRONIZE, FALSE, target_pid)};
    if (!target.value) return Fail("open_target", HRESULT_FROM_WIN32(GetLastError()));
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!output || output == INVALID_HANDLE_VALUE || GetFileType(output) == FILE_TYPE_CHAR)
        return Fail("stdout_must_be_redirected_binary_pipe_or_file", E_INVALIDARG);
    auto activation = Microsoft::WRL::Make<Activation>();
    if (!activation || !activation->completed.value) return Fail("activation_event", E_OUTOFMEMORY);
    AUDIOCLIENT_ACTIVATION_PARAMS params{};
    params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    params.ProcessLoopbackParams.TargetProcessId = target_pid;
    params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT variant{};
    variant.vt = VT_BLOB;
    variant.blob.cbSize = sizeof(params);
    variant.blob.pBlobData = reinterpret_cast<BYTE*>(&params);
    ComPtr<IActivateAudioInterfaceAsyncOperation> operation;
    HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
        __uuidof(IAudioClient), &variant, activation.Get(), &operation);
    if (FAILED(hr)) return Fail("activate", hr);
    if (WaitForSingleObject(activation->completed.value, 10000) != WAIT_OBJECT_0)
        return Fail("activation_timeout", HRESULT_FROM_WIN32(WAIT_TIMEOUT));
    if (FAILED(activation->status)) return Fail("activation_result", activation->status);
    ComPtr<IAudioClient> client = activation->client;
    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = 1;
    format.nSamplesPerSec = 24000;
    format.wBitsPerSample = 16;
    format.nBlockAlign = 2;
    format.nAvgBytesPerSec = 48000;
    // Windows' audio engine performs anti-aliased sample-rate/channel conversion.
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
        0, 0, &format, nullptr);
    if (FAILED(hr)) return Fail("initialize_24k_mono_pcm", hr);
    Handle available{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    if (!available.value) return Fail("sample_event", HRESULT_FROM_WIN32(GetLastError()));
    hr = client->SetEventHandle(available.value);
    if (FAILED(hr)) return Fail("set_event", hr);
    ComPtr<IAudioCaptureClient> capture;
    hr = client->GetService(IID_PPV_ARGS(&capture));
    if (FAILED(hr)) return Fail("capture_service", hr);
    hr = client->Start();
    if (FAILED(hr)) return Fail("start", hr);
    std::fprintf(stderr, "CAPTURE_READY rate=24000 channels=1 bits=16 frame_bytes=960 include_tree=1\n");

    using Clock = std::chrono::steady_clock;
    auto start = Clock::now();
    auto next_output = start + std::chrono::milliseconds(40);
    auto next_stats = start + std::chrono::seconds(1);
    SampleQueue queue;
    std::array<int16_t, kFrameSamples> frame{};
    uint64_t written_frames = 0, captured_samples = 0, discontinuities = 0;
    int peak = 0, exit_code = 0;
    while (!stopping) {
        if (seconds && Clock::now() - start >= std::chrono::seconds(seconds)) break;
        if (WaitForSingleObject(target.value, 0) == WAIT_OBJECT_0) {
            std::fprintf(stderr, "CAPTURE_TARGET_EXITED\n"); exit_code = 3; break;
        }
        WaitForSingleObject(available.value, 5);
        UINT32 count = 0;
        hr = capture->GetNextPacketSize(&count);
        if (FAILED(hr)) { exit_code = Fail("next_packet", hr); break; }
        while (count && !stopping) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            hr = capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
            if (FAILED(hr)) break;
            if (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) ++discontinuities;
            const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
            if (!silent && !data) { capture->ReleaseBuffer(frames); hr = E_UNEXPECTED; break; }
            queue.Push(reinterpret_cast<const int16_t*>(data), frames, silent);
            captured_samples += frames;
            hr = capture->ReleaseBuffer(frames);
            if (FAILED(hr)) break;
            hr = capture->GetNextPacketSize(&count);
            if (FAILED(hr)) break;
        }
        if (FAILED(hr)) { exit_code = Fail("read_packet", hr); break; }
        auto now = Clock::now();
        if (now - next_output > std::chrono::milliseconds(200)) {
            queue.Clear();
            next_output = now;
        }
        while (now >= next_output && !stopping) {
            queue.Read(frame);
            for (int16_t sample : frame) peak = std::max(peak, std::abs(static_cast<int>(sample)));
            if (!WriteFrame(output, frame)) {
                DWORD error = GetLastError();
                if (error != ERROR_BROKEN_PIPE && error != ERROR_OPERATION_ABORTED)
                    exit_code = Fail("stdout_write", HRESULT_FROM_WIN32(error));
                stopping = true;
                break;
            }
            ++written_frames;
            next_output += std::chrono::milliseconds(20);
        }
        if (now >= next_stats) {
            std::fprintf(stderr, "CAPTURE_STATS frames=%llu samples=%llu peak=%d underrun=%llu dropped=%llu discontinuities=%llu\n",
                written_frames, captured_samples, peak, queue.silence_samples, queue.dropped, discontinuities);
            peak = 0;
            next_stats = now + std::chrono::seconds(1);
        }
    }
    client->Stop();
    std::fprintf(stderr, "CAPTURE_STOP frames=%llu bytes=%llu captured_samples=%llu underrun=%llu dropped=%llu\n",
        written_frames, written_frames * 960, captured_samples, queue.silence_samples, queue.dropped);
    return exit_code;
}

int wmain(int argc, wchar_t** argv) {
    if (argc == 2 && std::wcscmp(argv[1], L"--self-test") == 0) return SelfTest();
    uint32_t pid = 0, seconds = 0;
    for (int i = 1; i < argc; ++i) {
        if (std::wcscmp(argv[i], L"--pid") == 0 && i + 1 < argc) {
            if (!ParsePositive(argv[++i], pid)) return Fail("invalid_pid", E_INVALIDARG);
        } else if (std::wcscmp(argv[i], L"--seconds") == 0 && i + 1 < argc) {
            if (!ParsePositive(argv[++i], seconds) || seconds > 86400) return Fail("invalid_seconds", E_INVALIDARG);
        } else {
            std::fprintf(stderr, "Usage: MusicCapture.exe --pid PID [--seconds 1..86400] | --self-test\n");
            return 2;
        }
    }
    if (!pid) return Fail("pid_required", E_INVALIDARG);
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) return Fail("com_initialize", hr);
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &main_thread,
                    THREAD_TERMINATE, FALSE, 0);
    SetConsoleCtrlHandler(StopHandler, TRUE);
    int result = Capture(pid, seconds);
    SetConsoleCtrlHandler(StopHandler, FALSE);
    if (main_thread) CloseHandle(main_thread);
    main_thread = nullptr;
    CoUninitialize();
    return result;
}
