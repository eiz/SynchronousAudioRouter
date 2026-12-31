// SynchronousAudioRouter
// Copyright (C) 2026 Mackenzie Straight
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with SynchronousAudioRouter.  If not, see <http://www.gnu.org/licenses/>.

#include "latency.h"
#include "control.h"
#include "install.h"
#include "wasapi.h"

#include <audioclient.h>
#include <ks.h>
#include <ksmedia.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <thread>

#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "gdi32.lib")

namespace SarTest {
namespace {

// Milliseconds on the performance counter, the timebase IAudioClock reports.
double qpcMs()
{
    static LARGE_INTEGER frequency = {};
    LARGE_INTEGER now;

    if (!frequency.QuadPart) {
        QueryPerformanceFrequency(&frequency);
    }

    QueryPerformanceCounter(&now);
    return (double)now.QuadPart * 1000.0 / (double)frequency.QuadPart;
}

struct Onset
{
    double time;        // ms
    long long frame;    // counted in the frames the host has got
};

// Finds where a sound starts after at least 200 ms of near silence.
class OnsetDetector
{
public:
    void feed(const int32_t *samples, long frames, double sampleRate)
    {
        double now = qpcMs();

        for (long i = 0; i < frames; ++i) {
            // -30 dB: above dither and a codec's pre-echo.
            if (samples[i] > 0x04000000 || samples[i] < -0x04000000) {
                if (_quiet > sampleRate * 0.2) {
                    std::lock_guard<std::mutex> guard(_lock);

                    _onsets.push_back({ now + i * 1000.0 / sampleRate, _frames + i });
                }

                _quiet = 0;
                _lastLoud = now;
            } else {
                _quiet++;
            }
        }

        _frames += frames;
    }

    std::vector<Onset> take()
    {
        std::lock_guard<std::mutex> guard(_lock);
        std::vector<Onset> result;

        result.swap(_onsets);
        return result;
    }

    // When the host last got anything but silence, on the performance counter.
    double lastLoud() const { return _lastLoud; }

private:
    std::mutex _lock;
    std::vector<Onset> _onsets;
    std::atomic<double> _lastLoud{ 0.0 };
    long long _quiet = 0;
    long long _frames = 0;
};

double median(std::vector<double> values)
{
    if (values.empty()) {
        return 0.0;
    }

    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

template <typename T>
void release(T *&p)
{
    if (p) {
        p->Release();
        p = nullptr;
    }
}

enum class Mode { SharedEvent, SharedTimer, ExclusiveEvent, ExclusiveTimer };

const char *modeName(Mode mode)
{
    switch (mode) {
    case Mode::SharedEvent: return "shared-event";
    case Mode::SharedTimer: return "shared-timer";
    case Mode::ExclusiveEvent: return "exclusive-event";
    default: return "exclusive-timer";
    }
}

struct Measurement
{
    bool opened = false;
    std::string failure;
    std::vector<double> delays;     // ms, one per click
    long long clicksPlayed = 0;
    long long clicksHeard = 0;
    long long glitches = 0;
    long long wentBackwards = 0;
    UINT32 bufferFrames = 0;

    double middle() const { return median(delays); }
    // The last second or so: where a stream that drifts has got to.
    double last() const
    {
        return median(std::vector<double>(
            delays.end() - std::min<size_t>(5, delays.size()), delays.end()));
    }
    double low() const { return delays.empty() ? 0.0 : *std::min_element(delays.begin(), delays.end()); }
    double high() const { return delays.empty() ? 0.0 : *std::max_element(delays.begin(), delays.end()); }
};

struct ClockSample
{
    double position;    // frames
    double time;        // ms
};

// Plays clicks a quarter of a second apart on one stream. For each, compares
// when the stream's clock says it is heard with when the host got it, which
// is expected to be `expected` milliseconds earlier.
Measurement measureStream(
    IMMDevice *device, Mode mode, double sampleRate, int clickCount, double expected,
    OnsetDetector& detector)
{
    bool exclusive = mode == Mode::ExclusiveEvent || mode == Mode::ExclusiveTimer;
    bool eventDriven = mode == Mode::SharedEvent || mode == Mode::ExclusiveEvent;
    IAudioClient *client = nullptr;
    IAudioRenderClient *render = nullptr;
    IAudioClock *clock = nullptr;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    WAVEFORMATEX *mix = nullptr;
    WAVEFORMATEXTENSIBLE native = {};
    const WAVEFORMATEX *format = &native.Format;
    REFERENCE_TIME defaultPeriod = 0, minimumPeriod = 0;
    UINT32 bufferFrames = 0;
    UINT64 frequency = 0;
    const char *stage = "Activate";
    Measurement result;

    native.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    native.Format.nChannels = 2;
    native.Format.nSamplesPerSec = (DWORD)sampleRate;
    native.Format.wBitsPerSample = 32;
    native.Format.nBlockAlign = 8;
    native.Format.nAvgBytesPerSec = 8 * (DWORD)sampleRate;
    native.Format.cbSize = 22;
    native.Samples.wValidBitsPerSample = 32;
    native.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    native.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;

    HRESULT hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **)&client);

    if (SUCCEEDED(hr)) {
        stage = "GetDevicePeriod";
        hr = client->GetDevicePeriod(&defaultPeriod, &minimumPeriod);
    }

    if (SUCCEEDED(hr) && !exclusive) {
        stage = "GetMixFormat";
        hr = client->GetMixFormat(&mix);
        format = mix;
    }

    if (SUCCEEDED(hr)) {
        DWORD flags = eventDriven ? AUDCLNT_STREAMFLAGS_EVENTCALLBACK : 0;
        REFERENCE_TIME duration =
            mode == Mode::ExclusiveEvent ? defaultPeriod :
            mode == Mode::SharedEvent ? 0 : 1000000;
        REFERENCE_TIME period = mode == Mode::ExclusiveEvent ? defaultPeriod : 0;

        stage = "Initialize";
        hr = client->Initialize(
            exclusive ? AUDCLNT_SHAREMODE_EXCLUSIVE : AUDCLNT_SHAREMODE_SHARED,
            flags, duration, period, format, nullptr);

        if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
            // The usual second attempt: exactly the size the device aligned
            // the buffer to.
            client->GetBufferSize(&bufferFrames);
            release(client);
            duration = (REFERENCE_TIME)(10000000.0 * bufferFrames / sampleRate + 0.5);
            hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **)&client);

            if (SUCCEEDED(hr)) {
                hr = client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, flags,
                    duration, period ? duration : 0, format, nullptr);
            }
        }
    }

    if (SUCCEEDED(hr) && eventDriven) {
        stage = "SetEventHandle";
        hr = client->SetEventHandle(event);
    }

    if (SUCCEEDED(hr)) {
        stage = "GetBufferSize";
        hr = client->GetBufferSize(&bufferFrames);
    }

    if (SUCCEEDED(hr)) {
        stage = "GetService";
        hr = client->GetService(__uuidof(IAudioRenderClient), (void **)&render);
    }

    if (SUCCEEDED(hr)) {
        hr = client->GetService(__uuidof(IAudioClock), (void **)&clock);
    }

    if (SUCCEEDED(hr)) {
        hr = clock->GetFrequency(&frequency);
    }

    std::vector<ClockSample> samples;
    std::vector<double> clicks;     // the frame each click starts at
    long long written = 0;
    long long spacing = (long long)(sampleRate / 4);
    long long length = (long long)(sampleRate / 200);
    long long half = (long long)(sampleRate / 2000);
    int channels = format ? format->nChannels : 0;

    auto fill = [&](UINT32 frames) -> HRESULT {
        BYTE *data = nullptr;
        HRESULT r = render->GetBuffer(frames, &data);

        if (FAILED(r)) {
            return r;
        }

        for (UINT32 i = 0; i < frames; ++i) {
            long long frame = written + i;
            bool in = frame >= spacing && frame < spacing * (clickCount + 1);
            bool on = in && frame % spacing < length;

            if (in && frame % spacing == 0) {
                clicks.push_back((double)frame);
            }

            // A square wave, so that its first sample is at full level.
            bool high = (frame % spacing / half) % 2 == 0;

            for (int c = 0; c < channels; ++c) {
                if (exclusive) {
                    ((int32_t *)data)[i * channels + c] = !on ? 0 : high ? 0x40000000 : -0x40000000;
                } else {
                    ((float *)data)[i * channels + c] = !on ? 0.0f : high ? 0.5f : -0.5f;
                }
            }
        }

        written += frames;
        return render->ReleaseBuffer(frames, 0);
    };

    detector.take();

    if (SUCCEEDED(hr)) {
        stage = "the first GetBuffer";
        hr = fill(bufferFrames);
    }

    // A client may have its first buffer ready well ahead of the start. In
    // exclusive mode Windows tells the driver of it then.
    if (exclusive) {
        Sleep(20);
    }

    if (SUCCEEDED(hr)) {
        stage = "Start";
        hr = client->Start();
    }

    double end = qpcMs() + 250.0 * (clickCount + 1) + 550.0;

    while (SUCCEEDED(hr) && qpcMs() < end) {
        stage = "streaming";

        if (eventDriven) {
            if (WaitForSingleObject(event, 1000) != WAIT_OBJECT_0) {
                hr = HRESULT_FROM_WIN32(WAIT_TIMEOUT);
                break;
            }
        } else {
            Sleep(5);
        }

        UINT32 frames = bufferFrames;

        if (mode != Mode::ExclusiveEvent) {
            UINT32 padding = 0;

            hr = client->GetCurrentPadding(&padding);

            if (FAILED(hr)) {
                break;
            }

            frames = bufferFrames - padding;
        }

        if (frames) {
            hr = fill(frames);
        }

        UINT64 position = 0, qpc = 0;

        if (SUCCEEDED(hr) && clock->GetPosition(&position, &qpc) == S_OK) {
            ClockSample sample = {
                (double)position / (double)frequency * sampleRate, (double)qpc / 10000.0
            };

            if (!samples.empty() && sample.position < samples.back().position) {
                result.wentBackwards++;
            }

            samples.push_back(sample);
        }
    }

    if (client) {
        client->Stop();
    }

    release(clock);
    release(render);
    release(client);
    CloseHandle(event);
    CoTaskMemFree(mix);
    result.bufferFrames = bufferFrames;

    if (FAILED(hr)) {
        result.failure = std::string(stage) + ": " + hresultText(hr);
        return result;
    }

    result.opened = true;

    std::vector<Onset> onsets = detector.take();

    result.clicksPlayed = (long long)clicks.size();
    result.clicksHeard = (long long)onsets.size();

    // The clicks are exactly this far apart unless audio was lost or repeated.
    for (size_t c = 1; c < onsets.size(); ++c) {
        result.glitches += onsets[c].frame - onsets[c - 1].frame != spacing;
    }

    // When the clock says each click is heard.
    std::vector<double> heard;
    size_t at = 0;

    for (double click : clicks) {
        while (at < samples.size() && samples[at].position < click) {
            at++;
        }

        if (at == samples.size()) {
            break;
        }

        heard.push_back(samples[at].time - (samples[at].position - click) * 1000.0 / sampleRate);
    }

    // A click that was lost must not shift those after it, so each onset is
    // compared with the click it is closest to.
    for (const Onset& onset : onsets) {
        double best = 1e9;

        for (double time : heard) {
            if (fabs(time - onset.time - expected) < fabs(best - expected)) {
                best = time - onset.time;
            }
        }

        if (fabs(best - expected) < 125.0) {
            result.delays.push_back(best);
        }
    }

    return result;
}

// Plays a tone for half a second and stops in the middle of it. Returns for
// how many milliseconds the host went on getting sound, or a negative number
// if the stream failed. A stream that is not followed to its end would leave
// the host playing the last of its buffer over and over.
double measureTail(IMMDevice *device, bool exclusive, double sampleRate, OnsetDetector& detector)
{
    IAudioClient *client = nullptr;
    IAudioRenderClient *render = nullptr;
    WAVEFORMATEX *mix = nullptr;
    WAVEFORMATEXTENSIBLE native = {};
    REFERENCE_TIME period = 0;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT32 bufferFrames = 0;
    double tail = -1.0;

    native.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    native.Format.nChannels = 2;
    native.Format.nSamplesPerSec = (DWORD)sampleRate;
    native.Format.wBitsPerSample = 32;
    native.Format.nBlockAlign = 8;
    native.Format.nAvgBytesPerSec = 8 * (DWORD)sampleRate;
    native.Format.cbSize = 22;
    native.Samples.wValidBitsPerSample = 32;
    native.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    native.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;

    HRESULT hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **)&client);

    if (SUCCEEDED(hr)) {
        hr = client->GetDevicePeriod(&period, nullptr);
    }

    if (SUCCEEDED(hr) && !exclusive) {
        hr = client->GetMixFormat(&mix);
    }

    if (SUCCEEDED(hr)) {
        hr = client->Initialize(exclusive ? AUDCLNT_SHAREMODE_EXCLUSIVE : AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_EVENTCALLBACK, exclusive ? period : 0, exclusive ? period : 0,
            exclusive ? &native.Format : mix, nullptr);
    }

    if (SUCCEEDED(hr)) { hr = client->SetEventHandle(event); }
    if (SUCCEEDED(hr)) { hr = client->GetBufferSize(&bufferFrames); }
    if (SUCCEEDED(hr)) { hr = client->GetService(__uuidof(IAudioRenderClient), (void **)&render); }

    int channels = exclusive ? 2 : mix ? mix->nChannels : 0;
    auto fill = [&](UINT32 frames) {
        BYTE *data = nullptr;
        HRESULT r = render->GetBuffer(frames, &data);

        if (FAILED(r)) {
            return r;
        }

        for (UINT32 i = 0; i < frames * channels; ++i) {
            if (exclusive) {
                ((int32_t *)data)[i] = 0x40000000;
            } else {
                ((float *)data)[i] = 0.5f;
            }
        }

        return render->ReleaseBuffer(frames, 0);
    };

    if (SUCCEEDED(hr)) { hr = fill(bufferFrames); }
    if (SUCCEEDED(hr)) { hr = client->Start(); }

    double end = qpcMs() + 500.0;

    while (SUCCEEDED(hr) && qpcMs() < end) {
        UINT32 padding = 0;

        if (WaitForSingleObject(event, 1000) != WAIT_OBJECT_0) {
            hr = HRESULT_FROM_WIN32(WAIT_TIMEOUT);
            break;
        }

        if (!exclusive) {
            hr = client->GetCurrentPadding(&padding);
        }

        if (SUCCEEDED(hr) && bufferFrames > padding) {
            hr = fill(bufferFrames - padding);
        }
    }

    if (SUCCEEDED(hr)) {
        client->Stop();

        double stopped = qpcMs();

        // Long enough to tell a loop from what was still in the buffers, and
        // with the stream still open: that is when it would be heard.
        Sleep(600);
        tail = detector.lastLoud() < stopped - 1000.0 ? -1.0 :
            detector.lastLoud() > stopped ? detector.lastLoud() - stopped : 0.0;
    }

    release(render);
    release(client);
    CloseHandle(event);
    CoTaskMemFree(mix);
    detector.take();
    return tail;
}

// How many packets Windows has written at the wrong time to the first
// endpoint of the host running in this process; -1 if that can't be told.
// SarAsio.dll is loaded here, and so is its view of the section: the only
// mapping of exactly 16 MiB of audio area and two cells of tables.
long long latePackets()
{
    const size_t audio = 16 * 1024 * 1024;
    const size_t whole = audio + 2 * 65536;
    MEMORY_BASIC_INFORMATION info = {};
    void *base = nullptr;
    size_t size = 0;

    // A view can be reported in several regions: add up those of one view.
    for (char *at = nullptr; VirtualQuery(at, &info, sizeof(info));
         at = (char *)info.BaseAddress + info.RegionSize) {
        bool mapped = info.State != MEM_FREE && info.Type == MEM_MAPPED;

        if (base && size == whole && (!mapped || info.AllocationBase != base)) {
            return ((volatile RegisterRecord *)((char *)base + audio))->latePackets;
        }

        if (mapped) {
            size = info.AllocationBase == base ? size + info.RegionSize : info.RegionSize;
            base = info.AllocationBase;
        } else {
            base = nullptr;
        }
    }

    return -1;
}

// Keeps every processor busy for a while once a second, above the priority
// of Windows' audio thread and below the host's: what a machine under load
// does, but on purpose. Windows is then late with its audio and the host is
// not. Needs the realtime priority class.
class Hog
{
public:
    explicit Hog(int milliseconds)
    {
        SYSTEM_INFO info = {};

        GetSystemInfo(&info);

        for (DWORD i = 0; milliseconds > 0 && i < info.dwNumberOfProcessors; ++i) {
            _threads.emplace_back([this, i, milliseconds] {
                SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)1 << i);
                SetThreadPriority(GetCurrentThread(), 6);

                while (!_stop) {
                    // All at the same moment, whenever each was started.
                    double now = qpcMs();

                    Sleep((DWORD)(1000.0 - fmod(now, 1000.0)));

                    double until = floor(qpcMs() / 1000.0) * 1000.0 + milliseconds;

                    while (!_stop && qpcMs() < until) {
                    }
                }
            });
        }
    }

    ~Hog()
    {
        _stop = true;

        for (auto& thread : _threads) {
            thread.join();
        }
    }

private:
    std::vector<std::thread> _threads;
    std::atomic<bool> _stop{ false };
};

// What the hardware interface, the software clock, says its latency is.
double hardwareLatencyMs(const AsioHostOptions& options, long bufferFrames)
{
    wchar_t text[32] = {};
    double frames = GetEnvironmentVariableW(L"SAR_TEST_CLOCK_LATENCY", text, 32) ?
        _wtof(text) : (double)bufferFrames;

    return frames * 1000.0 / options.sampleRate;
}

} // namespace

std::string runDelay(const AsioHostOptions& base, const DelayOptions& delay, bool *passed)
{
    std::vector<std::string> rows;

    *passed = true;
    timeBeginPeriod(1);

    for (int added : delay.delaysMs) {
        AsioHostOptions options = base;
        OnsetDetector detector;
        FoundEndpoints found;
        std::vector<std::string> streams;
        std::vector<double> errors;     // of the streams judged

        // The same endpoints every time: what Windows remembers of one must
        // not decide how it treats it the next time.
        options.layout.delayMs = added;

        if (!writeDriverConfig(options.layout, SAR_TEST_CLOCK_CLSID_STR, delay.minimumFrames,
                configurationPath(), false)) {
            *passed = false;
            break;
        }

        AsioHost host(options);

        host.probe = [&](const int32_t *samples, long frames) {
            detector.feed(samples, frames, options.sampleRate);
        };

        if (!host.load() || !host.open() || !host.start() || !findEndpoints(options.layout, 60, &found)) {
            *passed = false;
            break;
        }

        Hog hog(delay.hogMs);
        double periodMs = host.stats().bufferFrames * 1000.0 / options.sampleRate;

        // Without a delay Windows takes a frame to be heard when the host has
        // got the period it is in, and the clicks are timed from its start.
        double expected = added < 0 ? -periodMs :
            hardwareLatencyMs(options, host.stats().bufferFrames) + added;

        logf("--- %s: expecting %.1f ms ---",
            added < 0 ? "no delay reported" : (std::to_string(added) + " ms added").c_str(), expected);
        Sleep(1500);

        auto measure = [&](Mode mode, int clicks, const char *what) {
            long long lateBefore = latePackets();
            Measurement m = measureStream(
                found.render[0], mode, options.sampleRate, clicks, expected, detector);

            // A stream that polls the buffer's position itself has no
            // notifications, so no packets, and is told no delay. It is only
            // looked at: with ASIO periods shorter than Windows' such streams
            // repeat and lose audio, whatever the endpoint reports.
            bool judged = mode != Mode::ExclusiveTimer;

            // The driver allows for a hiccup as soon as it happens, but what
            // was played before it is still to be heard. In a short stream
            // that is all there is.
            if (added >= 0 && clicks < 8 && latePackets() != lateBefore) {
                judged = false;
            }

            // Without a delay Windows' clock is one or two engine periods out
            // for some shared streams, from the start (on Windows 10 more
            // often) or after a hiccup. So one stream may be that far out,
            // but not the typical one (below). With a delay the driver
            // allows for what Windows loses, and every stream has to be right,
            // at its end as well.
            double slack = delay.toleranceMs + (added < 0 ? 20.0 : 0.0);
            double error = m.middle() - expected;
            bool right = !m.delays.empty() && fabs(error) <= slack && fabs(m.last() - expected) <= slack;
            long long late = latePackets() - lateBefore;
            bool ok = m.opened && m.clicksHeard > 0 && m.wentBackwards == 0 && (!judged ||
                (right && (delay.maxGlitches < 0 || m.glitches <= delay.maxGlitches)));
            JsonObject json;

            json.setString("mode", modeName(mode))
                .setString("what", what)
                .setBool("ok", ok)
                .setBool("delayJudged", judged)
                .setDouble("delayMs", m.middle())
                .setDouble("delayMinMs", m.low())
                .setDouble("delayMaxMs", m.high())
                .setDouble("delayAtEndMs", m.last())
                .setInt("clicksPlayed", m.clicksPlayed)
                .setInt("clicksHeard", m.clicksHeard)
                .setInt("glitches", m.glitches)
                .setInt("wentBackwards", m.wentBackwards)
                .setInt("latePackets", late)
                .setInt("bufferFrames", m.bufferFrames);

            if (delay.series) {
                std::vector<std::string> values;

                for (double value : m.delays) {
                    char text[32];

                    snprintf(text, sizeof(text), "%.2f", value);
                    values.push_back(text);
                }

                json.setRaw("delaysMs", jsonArray(values));
            }

            if (judged && !m.delays.empty()) {
                errors.push_back(error);
            }

            if (!m.failure.empty()) {
                json.setString("failure", m.failure);
            }

            streams.push_back(json.str());
            *passed = *passed && ok;

            if (m.opened) {
                logf("  %-6s %-15s %7.1f ms (%.1f to %.1f, %.1f at the end), %lld of %lld clicks, "
                    "%lld glitches, %lld late%s%s",
                    ok ? "ok" : "FAILED", what, m.middle(), m.low(), m.high(), m.last(), m.clicksHeard,
                    m.clicksPlayed, m.glitches, late, m.wentBackwards ? ", went backwards" : "",
                    judged ? "" : " (not judged)");
            } else {
                logf("  %-6s %-15s %s", "FAILED", what, m.failure.c_str());
            }

            Sleep(200);
        };

        if (delay.allModes) {
            for (auto mode : { Mode::SharedEvent, Mode::SharedTimer, Mode::ExclusiveEvent, Mode::ExclusiveTimer }) {
                measure(mode, delay.clicks, modeName(mode));
            }
        } else {
            measure(Mode::SharedEvent, delay.clicks, "shared-event");
        }

        // How Windows' count of packets and the host's line up is decided
        // when a stream starts, so start many.
        for (int i = 0; i < delay.starts; ++i) {
            char what[32];

            snprintf(what, sizeof(what), "start %d", i + 1);
            measure(i % 4 == 3 && delay.allModes ? Mode::ExclusiveEvent : Mode::SharedEvent, 2, what);
        }

        for (bool exclusive : { false, true }) {
            if (exclusive && !delay.allModes) {
                continue;
            }

            double tail = measureTail(found.render[0], exclusive, options.sampleRate, detector);
            bool ok = tail >= 0.0 && tail <= 150.0;
            JsonObject json;

            json.setString("what", exclusive ? "exclusive tail" : "shared tail")
                .setBool("ok", ok)
                .setDouble("tailMs", tail);
            streams.push_back(json.str());
            *passed = *passed && ok;
            logf("  %-6s %-15s sound for %.1f ms after the stream was stopped",
                ok ? "ok" : "FAILED", exclusive ? "exclusive tail" : "shared tail", tail);
            Sleep(200);
        }

        long long late = latePackets();
        double typical = median(errors);
        bool typicalRight = !errors.empty() &&
            fabs(typical) <= delay.toleranceMs + (added < 0 ? 10.0 : 0.0);

        *passed = *passed && typicalRight;
        logf("  %-6s typically %+.1f ms from what was expected; packets at the wrong time: %lld",
            typicalRight ? "ok" : "FAILED", typical, late);
        host.readClockStats();
        found.release();
        host.stop();

        JsonObject row;

        row.setInt("addedDelayMs", added)
            .setDouble("expectedMs", expected)
            .setDouble("typicalErrorMs", typical)
            .setInt("latePackets", late)
            .setInt("clockLateTicks", (long long)host.stats().clock.lateTicks)
            .setRaw("streams", jsonArray(streams));
        rows.push_back(row.str());
        host.close();
        waitForEndpointsGone(options.layout, 30);
        Sleep(500);
    }

    timeEndPeriod(1);
    return jsonArray(rows);
}

std::string runAvSync(const AsioHostOptions& options, double durationSeconds)
{
    OnsetDetector detector;
    AsioHost host(options);

    host.probe = [&](const int32_t *samples, long frames) {
        detector.feed(samples, frames, options.sampleRate);
    };
    timeBeginPeriod(1);

    if (!host.load() || !host.open() || !host.start()) {
        timeEndPeriod(1);
        return "";
    }

    logf("Host up");

    // The middle of the screen, as often as it can be read.
    std::vector<double> flashes;
    std::vector<double> readTimes;
    int x = GetSystemMetrics(SM_CXSCREEN) / 2;
    int y = GetSystemMetrics(SM_CYSCREEN) / 2;
    bool bright = true;
    double end = qpcMs() + durationSeconds * 1000.0;

    while (qpcMs() < end) {
        HDC screen = GetDC(nullptr);
        double before = qpcMs();
        COLORREF pixel = GetPixel(screen, x, y);
        double after = qpcMs();

        ReleaseDC(nullptr, screen);
        readTimes.push_back(after - before);

        bool isBright = pixel != CLR_INVALID && GetGValue(pixel) > 128;

        if (isBright && !bright) {
            flashes.push_back(after);
        }

        bright = isBright;
        Sleep(1);
    }

    std::vector<Onset> beeps = detector.take();

    host.stop();
    host.close();
    timeEndPeriod(1);

    double start = end - durationSeconds * 1000.0;
    double sum = 0.0;
    int settled = 0;
    std::vector<std::string> pairs;

    for (const Onset& beep : beeps) {
        double best = 1e9;

        for (double flash : flashes) {
            if (fabs(flash - beep.time) < fabs(best)) {
                best = flash - beep.time;
            }
        }

        if (fabs(best) < 1000.0) {
            JsonObject pair;

            pair.setDouble("at", (beep.time - start) / 1000.0).setDouble("pictureAfterSoundMs", best);
            pairs.push_back(pair.str());

            // Players take a while to settle: judge the second half.
            if (beep.time > start + durationSeconds * 500.0) {
                sum += best;
                settled++;
            }
        }
    }

    double mean = settled ? sum / settled : 0.0;

    logf("%zu beeps, %zu flashes; settled, the picture comes %+.1f ms after the sound (%d pairs)",
        beeps.size(), flashes.size(), mean, settled);

    JsonObject result;

    result.setInt("beeps", (long long)beeps.size())
        .setInt("flashes", (long long)flashes.size())
        .setInt("settledPairs", settled)
        .setDouble("pictureAfterSoundMs", mean)
        .setDouble("screenReadMs", median(readTimes))
        .setRaw("pairs", jsonArray(pairs));
    return result.str();
}

} // namespace SarTest
