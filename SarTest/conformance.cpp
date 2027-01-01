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


#include "conformance.h"
#include "control.h"
#include "install.h"
#include "wasapi.h"

#include <winioctl.h>
#include <winternl.h>
#include <cfgmgr32.h>
#include <audioclient.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <atomic>
#include <mutex>
#include <thread>

namespace SarTest {

namespace {

const uint32_t kCell = 65536;
const uint32_t kPage = 4096;

enum class Kind { Spec, Deviation, Observation, Check };

struct CaseRecord
{
    std::string name;
    Kind kind = Kind::Spec;
    bool ok = true;
    bool isRequest = false;
    uint32_t expected = 0;
    long long expectedInformation = -1;
    ControlResult actual;
    std::string detail;
};

class Report
{
public:
    explicit Report(bool legacy) : _legacy(legacy) {}

    // A row every driver has to answer the same way. `information` is
    // compared only when Windows reported one (see ControlResult).
    bool spec(
        const std::string& name, const ControlResult& actual,
        uint32_t status, long long information = -1)
    {
        return request(name, Kind::Spec, actual, status, information);
    }

    // A row where the driver in this repository deliberately departs from
    // what releases up to 0.13 did (section 13).
    bool deviation(
        const std::string& name, const ControlResult& actual,
        uint32_t legacyStatus, uint32_t status)
    {
        return request(name, Kind::Deviation, actual, _legacy ? legacyStatus : status, -1);
    }

    // Recorded, never failed: behaviour the specification leaves open.
    void observe(const std::string& name, const ControlResult& actual)
    {
        CaseRecord record;

        record.name = name;
        record.kind = Kind::Observation;
        record.isRequest = true;
        record.actual = actual;
        logf("  observed  %-58s %s", name.c_str(), statusText(actual.status).c_str());
        _cases.push_back(record);
    }

    bool check(const std::string& name, bool ok, const std::string& detail = "")
    {
        CaseRecord record;

        record.name = name;
        record.kind = Kind::Check;
        record.ok = ok;
        record.detail = detail;
        logf("  %-9s %-58s %s", ok ? "ok" : "FAILED", name.c_str(), detail.c_str());
        _cases.push_back(record);
        return ok;
    }

    bool passed() const
    {
        for (const auto& record : _cases) {
            if (!record.ok) {
                return false;
            }
        }

        return true;
    }

    int failures() const
    {
        int count = 0;

        for (const auto& record : _cases) {
            count += record.ok ? 0 : 1;
        }

        return count;
    }

    std::string toJson() const
    {
        std::vector<std::string> items;

        for (const auto& record : _cases) {
            JsonObject item;
            const char *kind =
                record.kind == Kind::Spec ? "spec" :
                record.kind == Kind::Deviation ? "deviation" :
                record.kind == Kind::Observation ? "observation" : "check";

            item.setString("name", record.name).setString("kind", kind).setBool("ok", record.ok);

            if (record.isRequest) {
                item.setString("status", statusText(record.actual.status))
                    .setBool("pended", record.actual.pended);

                if (record.actual.informationValid) {
                    item.setInt("information", (long long)record.actual.information);
                }

                if (record.kind != Kind::Observation) {
                    item.setString("expected", statusText(record.expected));

                    if (record.expectedInformation >= 0) {
                        item.setInt("expectedInformation", record.expectedInformation);
                    }
                }
            }

            if (!record.detail.empty()) {
                item.setString("detail", record.detail);
            }

            items.push_back(item.str());
        }

        return jsonArray(items);
    }

private:
    bool request(
        const std::string& name, Kind kind, const ControlResult& actual,
        uint32_t status, long long information)
    {
        CaseRecord record;

        record.name = name;
        record.kind = kind;
        record.isRequest = true;
        record.expected = status;
        record.expectedInformation = information;
        record.actual = actual;
        record.ok = !actual.timedOut && actual.status == status;

        if (record.ok && information >= 0 && actual.informationValid &&
            actual.information != (uint64_t)information) {

            record.ok = false;
            record.detail = "information " + std::to_string(actual.information) +
                ", expected " + std::to_string(information);
        }

        if (!record.ok && record.detail.empty()) {
            record.detail = "expected " + statusText(status) +
                (actual.timedOut ? ", still pending" : "");
        }

        logf("  %-9s %-58s %s%s%s", record.ok ? "ok" : "FAILED", name.c_str(),
            statusText(actual.status).c_str(), record.detail.empty() ? "" : "; ",
            record.detail.c_str());
        _cases.push_back(record);
        return record.ok;
    }

    bool _legacy;
    std::vector<CaseRecord> _cases;
};

// Two pages, the second one inaccessible, for buffers that run into memory
// the driver must not be able to read or write.
class GuardedPages
{
public:
    GuardedPages()
    {
        _base = (BYTE *)VirtualAlloc(nullptr, 2 * kPage, MEM_RESERVE, PAGE_NOACCESS);

        if (_base) {
            VirtualAlloc(_base, kPage, MEM_COMMIT, PAGE_READWRITE);
        }
    }

    ~GuardedPages()
    {
        if (_base) {
            VirtualFree(_base, 0, MEM_RELEASE);
        }
    }

    bool valid() const { return _base != nullptr; }
    // The last `bytes` bytes before the inaccessible page.
    BYTE *endMinus(size_t bytes) const { return _base + kPage - bytes; }
    // The first byte of the inaccessible page.
    BYTE *inaccessible() const { return _base + kPage; }

private:
    BYTE *_base = nullptr;
};

LayoutRequest validLayout(uint32_t bufferSize)
{
    LayoutRequest request = {};

    request.bufferSize = bufferSize;
    request.sampleRate = 48000;
    request.sampleSize = 4;
    // One channel's audio in one 10 ms period.
    request.periodSizeBytes = 480 * request.sampleSize;
    request.minimumFrameCount = 2;
    return request;
}

EndpointRequest validEndpoint(
    uint32_t type, uint32_t index, uint32_t channels,
    const std::wstring& id, const std::wstring& name)
{
    EndpointRequest request = {};

    request.type = type;
    request.index = index;
    request.channelCount = channels;
    wcsncpy_s(request.id, id.c_str(), _TRUNCATE);
    wcsncpy_s(request.name, name.c_str(), _TRUNCATE);
    return request;
}

uint32_t roundUp(uint32_t value, uint32_t to)
{
    return (value + to - 1) / to * to;
}

#ifdef _WIN64
// An address no user-mode pointer may name. A driver that used it without
// checking would read or write kernel memory.
void *kernelAddress() { return (void *)0xFFFF800000001000ull; }
#endif

RegisterRecord readRecord(const BYTE *section, uint32_t registerBase, uint32_t index)
{
    RegisterRecord record;

    memcpy(&record, section + registerBase + index * sizeof(RegisterRecord), sizeof(record));
    return record;
}

std::string describe(const RegisterRecord& record)
{
    char buffer[200];

    snprintf(buffer, sizeof(buffer),
        "generation %u position %u bufferOffset %u bufferSize %u notificationCount %u activeChannelCount %u",
        record.generation, record.positionRegister, record.bufferOffset, record.bufferSize,
        record.notificationCount, record.activeChannelCount);
    return buffer;
}

// The access an open handle was granted, or 0 if it can't be told.
uint32_t grantedAccess(HANDLE handle)
{
    struct BasicInformation
    {
        ULONG attributes;
        ULONG grantedAccess;
        ULONG handleCount;
        ULONG pointerCount;
        ULONG reserved[10];
    };
    typedef LONG (NTAPI *NtQueryObjectFn)(HANDLE, int, void *, ULONG, ULONG *);
    static NtQueryObjectFn query = (NtQueryObjectFn)GetProcAddress(
        GetModuleHandleW(L"ntdll.dll"), "NtQueryObject");
    BasicInformation info = {};

    if (!query || query(handle, 0, &info, sizeof(info), nullptr) < 0) {
        return 0;
    }

    return info.grantedAccess;
}

// Whether the view of a section that was at `address` is gone. The address
// alone does not tell: once the view is unmapped, anything else the process
// maps can land there. So the caller leaves a mark in the section first, and
// the view counts as gone when the address is free, unreadable or no longer
// holds the mark.
const uint64_t kUnmapMark = 0x5341525F4D41524Bull;

void markSection(BYTE *address)
{
    memcpy(address, &kUnmapMark, sizeof(kUnmapMark));
}

bool sectionUnmapped(const BYTE *address, std::string *detail)
{
    MEMORY_BASIC_INFORMATION info = {};
    uint64_t found = 0;
    SIZE_T read = 0;

    if (!VirtualQuery(address, &info, sizeof(info)) || info.State == MEM_FREE) {
        return true;
    }

    bool readable = ReadProcessMemory(GetCurrentProcess(), address, &found, sizeof(found), &read) &&
        read == sizeof(found);
    char buffer[160];

    snprintf(buffer, sizeof(buffer), "state 0x%lx type 0x%lx size %llu, %s", info.State, info.Type,
        (unsigned long long)info.RegionSize,
        !readable ? "unreadable" : found == kUnmapMark ? "still holds the mark" : "holds something else");
    *detail = buffer;
    return !readable || found != kUnmapMark;
}

// --- The groups of cases ---------------------------------------------------

void accessCases(Report& report, const std::wstring& path)
{
    logf("Access");

    HANDLE readOnly = openControlDevice(path, GENERIC_READ);

    if (!report.check("the control device opens for reading alone",
            readOnly != INVALID_HANDLE_VALUE)) {
        return;
    }

    LayoutRequest request = validLayout(1 << 20);
    LayoutReply reply = {};

    // The request codes ask for read and write access; Windows fails the
    // request before the driver sees it.
    report.spec("set buffer layout on a handle without write access",
        controlRequest(readOnly, kSetBufferLayout, &request, sizeof(request), &reply, sizeof(reply)),
        kStatusAccessDenied);
    CloseHandle(readOnly);

    // The reference string is compared without regard to case.
    std::wstring upper = path;
    size_t slash = upper.find_last_of(L'\\');

    for (size_t i = slash == std::wstring::npos ? upper.size() : slash; i < upper.size(); ++i) {
        upper[i] = (wchar_t)towupper(upper[i]);
    }

    HANDLE shouted = openControlDevice(upper);

    if (report.check("the control device opens with its reference string in capitals",
            shouted != INVALID_HANDLE_VALUE)) {

        EndpointRequest endpoint = validEndpoint(2, 0, 2, L"SarConformance-case", L"case");

        report.spec("and that handle is a control handle",
            controlRequest(shouted, kCreateEndpoint, &endpoint, sizeof(endpoint), nullptr, 0),
            kStatusInvalidStateTransition);
        CloseHandle(shouted);
    }
}

void beforeLayoutCases(Report& report, const std::wstring& path, bool legacy)
{
    logf("A handle with no layout");

    HANDLE device = openControlDevice(path);
    GuardedPages pages;

    if (!report.check("the control device opens", device != INVALID_HANDLE_VALUE && pages.valid())) {
        return;
    }

    // Unrecognized requests. 0x0022C017 is function 5, which releases before
    // 0.14.0 used and which must not get a new meaning.
    const uint32_t unknown[] = { 0x0022C017, 0x0022C018, 0x0022E000 };

    for (uint32_t code : unknown) {
        char name[64];

        snprintf(name, sizeof(name), "unrecognized request 0x%08X", code);
        report.deviation(name, controlRequest(device, code, nullptr, 0, nullptr, 0),
            kStatusSuccess, kStatusInvalidDeviceRequest);
    }

    uint32_t index = 0;

    report.deviation("refresh endpoint, input one byte short",
        controlRequest(device, kRefreshEndpoint, &index, sizeof(index) - 1, nullptr, 0),
        kStatusSuccess, kStatusBufferOverflow);
    report.deviation("refresh endpoint, input in inaccessible memory",
        controlRequest(device, kRefreshEndpoint, pages.inaccessible(), sizeof(index), nullptr, 0),
        kStatusSuccess, kStatusAccessViolation);
    report.deviation("refresh endpoint before there is one",
        controlRequest(device, kRefreshEndpoint, &index, sizeof(index), nullptr, 0),
        kStatusSuccess, kStatusNotFound);

    // A kernel streaming request on a control handle.
    report.observe("IOCTL_KS_PROPERTY on a control handle",
        controlRequest(device, 0x002F0003, nullptr, 0, nullptr, 0));

    EndpointRequest endpoint = validEndpoint(2, 0, 2, L"SarConformance-early", L"early");

    report.spec("create endpoint before any layout",
        controlRequest(device, kCreateEndpoint, &endpoint, sizeof(endpoint), nullptr, 0),
        kStatusInvalidStateTransition);

    endpoint.type = 0;
    report.spec("create endpoint, bad type, before any layout (range is checked first)",
        controlRequest(device, kCreateEndpoint, &endpoint, sizeof(endpoint), nullptr, 0),
        kStatusInvalidParameter);

    LayoutRequest good = validLayout(1 << 20);
    LayoutReply reply = {};
    auto layout = [&](void *input, uint32_t inputLength) {
        return controlRequest(device, kSetBufferLayout, input, inputLength, &reply, sizeof(reply));
    };

    report.spec("set buffer layout, input one byte short",
        layout(&good, sizeof(good) - 1), kStatusBufferOverflow, 0);
    report.spec("set buffer layout, input of no bytes",
        layout(&good, 0), kStatusBufferOverflow, 0);

    BYTE *aligned = pages.endMinus(64);

    memcpy(aligned + 1, &good, sizeof(good));
    report.spec("set buffer layout, input pointer off by one",
        layout(aligned + 1, sizeof(good)), kStatusDatatypeMisalignment, 0);
    memcpy(aligned + 2, &good, sizeof(good));
    report.spec("set buffer layout, input pointer off by two",
        layout(aligned + 2, sizeof(good)), kStatusDatatypeMisalignment, 0);
    report.spec("set buffer layout, input in inaccessible memory",
        layout(pages.inaccessible(), sizeof(good)), kStatusAccessViolation);
    // The first 8 bytes are readable, the rest is not.
    memcpy(pages.endMinus(8), &good, 8);
    report.spec("set buffer layout, input running into inaccessible memory",
        layout(pages.endMinus(8), sizeof(good)), kStatusAccessViolation);
    report.spec("set buffer layout, null input pointer",
        layout(nullptr, sizeof(good)), kStatusAccessViolation);
#ifdef _WIN64
    report.spec("set buffer layout, input pointer in kernel space",
        layout(kernelAddress(), sizeof(good)), kStatusAccessViolation);
#endif

    struct BadLayout
    {
        const char *name;
        LayoutRequest request;
    };
    std::vector<BadLayout> bad;
    auto addBad = [&](const char *name, void (*change)(LayoutRequest&)) {
        BadLayout entry = { name, validLayout(1 << 20) };

        change(entry.request);
        bad.push_back(entry);
    };

    addBad("bufferSize 0", [](LayoutRequest& r) { r.bufferSize = 0; });
    addBad("bufferSize one over 128 MiB", [](LayoutRequest& r) { r.bufferSize = 134217729; });
    addBad("bufferSize 0xFFFFFFFF", [](LayoutRequest& r) { r.bufferSize = 0xFFFFFFFF; });
    addBad("sampleSize 0", [](LayoutRequest& r) { r.sampleSize = 0; });
    addBad("sampleSize 5", [](LayoutRequest& r) { r.sampleSize = 5; });
    addBad("sampleRate 7999", [](LayoutRequest& r) { r.sampleRate = 7999; });
    addBad("sampleRate 192001", [](LayoutRequest& r) { r.sampleRate = 192001; });
    addBad("periodSizeBytes 0", [](LayoutRequest& r) { r.periodSizeBytes = 0; });
    addBad("periodSizeBytes above bufferSize",
        [](LayoutRequest& r) { r.periodSizeBytes = r.bufferSize + 1; });
    if (!legacy) {
        addBad("minimumEnginePeriod over 100 ms",
            [](LayoutRequest& r) { r.minimumEnginePeriod = r.sampleRate / 10 + 1; });
    }

    for (auto& entry : bad) {
        report.spec(std::string("set buffer layout, ") + entry.name,
            layout(&entry.request, sizeof(entry.request)), kStatusInvalidParameter);
    }

    BYTE tiny[16] = {};

    // A failure outright: Windows does not pass the byte count on.
    report.spec("wait for notification events, room for no record",
        controlRequest(device, kWaitNotifications, nullptr, 0, tiny, 15),
        kStatusBufferTooSmall);

    // Nothing above may have set a layout.
    endpoint = validEndpoint(2, 0, 2, L"SarConformance-early", L"early");
    report.spec("no failed request set a layout",
        controlRequest(device, kCreateEndpoint, &endpoint, sizeof(endpoint), nullptr, 0),
        kStatusInvalidStateTransition);
    CloseHandle(device);
}

// "Set buffer layout" requests whose reply cannot be delivered. Releases up
// to 0.13 applied the layout anyway and left the handle unable to repeat
// the request; the driver in this repository undoes it.
void replyFailureCases(Report& report, const std::wstring& path)
{
    logf("Set buffer layout with a reply that cannot be written");

    GuardedPages pages;
    BYTE *readOnly = (BYTE *)VirtualAlloc(nullptr, kPage, MEM_COMMIT | MEM_RESERVE, PAGE_READONLY);
    LayoutReply reply = {};
    BYTE scratch[64] = {};

    struct Attempt
    {
        const char *name;
        void *output;
        uint32_t outputLength;
        uint32_t status;
        long long information;
    };
    std::vector<Attempt> attempts = {
        { "output of no bytes", &reply, 0, kStatusBufferOverflow, 16 },
        { "output of 8 bytes", &reply, 8, kStatusBufferTooSmall, -1 },
        { "output pointer off by one", scratch + 1, 16, kStatusDatatypeMisalignment, 16 },
        { "output in read-only memory", readOnly, 16, kStatusAccessViolation, -1 },
        { "output in inaccessible memory", pages.inaccessible(), 16, kStatusAccessViolation, -1 },
        { "output running into inaccessible memory", pages.endMinus(8), 16, kStatusAccessViolation, -1 },
#ifdef _WIN64
        { "output pointer in kernel space", kernelAddress(), 16, kStatusAccessViolation, -1 },
#endif
    };

    for (const auto& attempt : attempts) {
        HANDLE device = openControlDevice(path);

        if (device == INVALID_HANDLE_VALUE) {
            report.check(std::string("open for: ") + attempt.name, false);
            continue;
        }

        LayoutRequest request = validLayout(1 << 20);

        report.spec(std::string("set buffer layout, ") + attempt.name,
            controlRequest(device, kSetBufferLayout, &request, sizeof(request),
                attempt.output, attempt.outputLength),
            attempt.status, attempt.information);
        reply = {};
        report.deviation(std::string("  and the request repeated properly after it"),
            controlRequest(device, kSetBufferLayout, &request, sizeof(request), &reply, sizeof(reply)),
            kStatusInvalidStateTransition, kStatusSuccess);
        CloseHandle(device);
    }

    if (readOnly) {
        VirtualFree(readOnly, 0, MEM_RELEASE);
    }
}

void geometryCases(Report& report, const std::wstring& path, bool legacy)
{
    logf("Section geometry");

    // bufferSize -> audio area; one byte, a size that is no multiple of a
    // page, one that is a multiple of a page but not of a cell, and the
    // largest allowed.
    //
    // Not one byte for releases up to 0.13: with an audio area smaller than
    // one cell they ask the pool for zero bytes, which is harmless on its
    // own but which Driver Verifier stops the machine for. One cell instead.
    const uint32_t sizes[] = { legacy ? kCell : 1, 1000000, (3 << 20) + 3 * kPage, 134217728 };

    for (uint32_t size : sizes) {
        HANDLE device = openControlDevice(path);
        LayoutRequest request = validLayout(size);
        LayoutReply reply = {};
        char name[96];

        request.periodSizeBytes = 1;
        snprintf(name, sizeof(name), "set buffer layout, bufferSize %u", size);

        if (!report.spec(name,
                controlRequest(device, kSetBufferLayout, &request, sizeof(request), &reply, sizeof(reply)),
                kStatusSuccess, 16)) {
            CloseHandle(device);
            continue;
        }

        uint32_t area = roundUp(size, kPage);
        char detail[160];

        snprintf(detail, sizeof(detail), "registerBase %u actualSize %u address 0x%llx",
            reply.registerBase, reply.actualSize, (unsigned long long)reply.virtualAddress);
        // The register table's cell, and since 0.14 the position table's.
        uint32_t tables = legacy ? kCell : 2 * kCell;

        report.check("  registerBase is bufferSize rounded up to a page, actualSize the tables more",
            reply.registerBase == area && reply.actualSize == area + tables, detail);

        BYTE *section = (BYTE *)(uintptr_t)reply.virtualAddress;
        MEMORY_BASIC_INFORMATION info = {};
        bool mapped = section && (sizeof(void *) == 8 || (reply.virtualAddress >> 32) == 0) &&
            VirtualQuery(section, &info, sizeof(info)) && info.State == MEM_COMMIT &&
            info.Type == MEM_MAPPED && (info.Protect & PAGE_READWRITE);

        if (report.check("  the section is mapped readable and writable at the address returned", mapped)) {
            bool zero = true;

            for (uint32_t i = 0; i < kPage && i < area; ++i) {
                zero = zero && section[i] == 0;
            }

            for (uint32_t i = 0; i < tables; ++i) {
                zero = zero && section[reply.registerBase + i] == 0;
            }

            report.check("  its first page and its tables start zeroed", zero);
            section[0] = 0x5A;
            section[reply.actualSize - 1] = 0xA5;
            report.check("  its first and last bytes can be written",
                section[0] == 0x5A && section[reply.actualSize - 1] == 0xA5);
        }

        if (mapped) {
            markSection(section);
        }

        CloseHandle(device);

        if (mapped) {
            // Section 11: the close unmaps the section from the host.
            std::string unmapDetail;
            bool unmapped = sectionUnmapped(section, &unmapDetail);

            report.check("  the section is unmapped when the handle closes", unmapped, unmapDetail);
        }
    }
}

// The host half of a running stream: on every period, move each registered
// stream's position on and signal its event, as SarAsio does on each ASIO
// callback.
class Ticker
{
public:
    Ticker(BYTE *section, uint32_t registerBase, uint32_t periodBytes)
        : _section(section), _registerBase(registerBase), _periodBytes(periodBytes) {}

    ~Ticker() { stop(); }

    void add(HANDLE event, uint32_t index)
    {
        std::lock_guard<std::mutex> lock(_mutex);

        _streams.push_back({ event, index });
    }

    void start()
    {
        _thread = std::thread([this] {
            while (!_stop) {
                {
                    std::lock_guard<std::mutex> lock(_mutex);

                    for (const auto& stream : _streams) {
                        auto record = (volatile RegisterRecord *)(
                            _section + _registerBase + stream.index * sizeof(RegisterRecord));
                        uint32_t size = record->bufferSize;

                        if (size) {
                            record->positionRegister =
                                (record->positionRegister + _periodBytes * record->activeChannelCount) % size;
                        }

                        if (stream.event) {
                            SetEvent(stream.event);
                        }
                    }
                }

                Sleep(10);
            }
        });
    }

    void stop()
    {
        _stop = true;

        if (_thread.joinable()) {
            _thread.join();
        }
    }

private:
    struct Stream
    {
        HANDLE event;
        uint32_t index;
    };

    BYTE *_section;
    uint32_t _registerBase;
    uint32_t _periodBytes;
    std::mutex _mutex;
    std::vector<Stream> _streams;
    std::thread _thread;
    std::atomic<bool> _stop{ false };
};

void endpointAndStreamCases(Report& report, const std::wstring& path, const Args& args, bool legacy)
{
    logf("Endpoints, a stream and its notification events");

    HANDLE device = openControlDevice(path);
    GuardedPages pages;

    if (!report.check("the control device opens", device != INVALID_HANDLE_VALUE && pages.valid())) {
        return;
    }

    // An audio area that is a whole number of pages but not of cells: the
    // register table then does not start on a 64 KiB boundary, which is
    // where a view of a section has to start (A.6).
    //
    // Releases up to 0.13 cannot give a client the register table of such a
    // section (no stream opens on it), so for them the audio area is a whole
    // number of cells, as SarAsio's always is.
    LayoutRequest layoutRequest = validLayout(legacy ? (3 << 20) : (3 << 20) + 3 * kPage);
    LayoutReply layout = {};

    if (!report.spec(legacy ? "set buffer layout, 3 MiB" : "set buffer layout, 3 MiB and three pages",
            controlRequest(device, kSetBufferLayout, &layoutRequest, sizeof(layoutRequest),
                &layout, sizeof(layout)),
            kStatusSuccess, 16)) {
        CloseHandle(device);
        return;
    }

    BYTE *section = (BYTE *)(uintptr_t)layout.virtualAddress;

    report.spec("a second set buffer layout on the same handle",
        controlRequest(device, kSetBufferLayout, &layoutRequest, sizeof(layoutRequest),
            &layout, sizeof(layout)),
        kStatusInvalidStateTransition);

    EndpointLayout names;

    names.pairs = 1;
    names.channels = 2;
    names.prefix = L"SarConformance";

    EndpointRequest playback = validEndpoint(
        2, 0, 2, widen(names.playbackId(0)), names.playbackName(0));
    auto create = [&](void *input, uint32_t inputLength) {
        return controlRequest(device, kCreateEndpoint, input, inputLength, nullptr, 0, 60000);
    };

    report.spec("create endpoint, input one byte short",
        create(&playback, sizeof(playback) - 1), kStatusBufferOverflow, 0);

    BYTE *aligned = pages.endMinus(512);

    memcpy(aligned + 1, &playback, sizeof(playback));
    report.spec("create endpoint, input pointer off by one",
        create(aligned + 1, sizeof(playback)), kStatusDatatypeMisalignment, 0);
    report.spec("create endpoint, input in inaccessible memory",
        create(pages.inaccessible(), sizeof(playback)), kStatusAccessViolation);
    memcpy(pages.endMinus(64), &playback, 64);
    report.spec("create endpoint, input running into inaccessible memory",
        create(pages.endMinus(64), sizeof(playback)), kStatusAccessViolation);
#ifdef _WIN64
    report.spec("create endpoint, input pointer in kernel space",
        create(kernelAddress(), sizeof(playback)), kStatusAccessViolation);
#endif

    struct BadEndpoint
    {
        const char *name;
        uint32_t type, index, channels;
    };
    const BadEndpoint bad[] = {
        { "type 0", 0, 0, 2 }, { "type 3", 3, 0, 2 }, { "index 2340", 2, 2340, 2 },
        { "index 0xFFFFFFFF", 2, 0xFFFFFFFF, 2 }, { "channelCount 0", 2, 0, 0 },
        { "channelCount 33", 2, 0, 33 },
    };

    for (const auto& entry : bad) {
        EndpointRequest request = validEndpoint(
            entry.type, entry.index, entry.channels, L"SarConformance-bad", L"bad");

        report.spec(std::string("create endpoint, ") + entry.name,
            create(&request, sizeof(request)), kStatusInvalidParameter);
    }

    // The real endpoints. A request that passes the checks reports pending
    // first and finishes on a worker thread.
    ControlResult created = create(&playback, sizeof(playback));

    report.spec("create a playback endpoint (index 0, two channels)", created, kStatusSuccess);
    report.check("  it reported pending first", created.pended);

    EndpointRequest recording = validEndpoint(
        1, 1, 2, widen(names.recordingId(0)), names.recordingName(0));

    created = create(&recording, sizeof(recording));
    report.spec("create a recording endpoint (index 1, two channels)", created, kStatusSuccess);
    report.check("  it reported pending first", created.pended);

    // 64 units with no terminator: the driver ends each string at unit 64.
    EndpointRequest full = validEndpoint(2, 2, 1, L"", L"");

    for (int i = 0; i < 64; ++i) {
        full.id[i] = L"SarConformance-full-"[i % 20];
        full.name[i] = L'n';
    }

    report.spec("create an endpoint whose id and name fill all 64 units",
        create(&full, sizeof(full)), kStatusSuccess);

    EndpointRequest reused = validEndpoint(2, 0, 2, L"SarConformance-reused", L"SarConformance reused");

    report.deviation("create an endpoint with an index already in use",
        create(&reused, sizeof(reused)), kStatusSuccess, kStatusInvalidParameter);

    for (uint32_t index : { 0u, 3u, 0xFFFFFFFFu }) {
        report.deviation("refresh endpoint " + std::to_string(index),
            controlRequest(device, kRefreshEndpoint, &index, sizeof(index), nullptr, 0),
            kStatusSuccess, index == 0 ? kStatusSuccess : kStatusNotFound);
    }

    FoundEndpoints found;

    if (!report.check("Windows shows the two endpoints", findEndpoints(names, 30, &found))) {
        CloseHandle(device);
        return;
    }

    // Nothing is queued: a wait pends.
    NotificationRecord records[32] = {};
    ControlRequest firstWait;

    firstWait.start(device, kWaitNotifications, nullptr, 0, records, sizeof(records));
    report.check("wait for notification events pends while nothing is queued",
        !firstWait.wait(300) && firstWait.result().pended);

    // A shared-mode stream on the playback endpoint.
    IAudioClient *client = nullptr;
    IAudioRenderClient *render = nullptr;
    WAVEFORMATEX *mix = nullptr;
    UINT32 frames = 0;
    BYTE *data = nullptr;
    HRESULT hr = found.render[0]->Activate(
        __uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **)&client);
    const char *stage = "Activate";

    if (SUCCEEDED(hr)) { stage = "GetMixFormat"; hr = client->GetMixFormat(&mix); }
    if (SUCCEEDED(hr)) {
        stage = "Initialize";
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 10000000, 0, mix, nullptr);
    }
    if (SUCCEEDED(hr)) { stage = "GetBufferSize"; hr = client->GetBufferSize(&frames); }
    if (SUCCEEDED(hr)) {
        stage = "GetService";
        hr = client->GetService(__uuidof(IAudioRenderClient), (void **)&render);
    }
    if (SUCCEEDED(hr)) { stage = "GetBuffer"; hr = render->GetBuffer(frames, &data); }
    if (SUCCEEDED(hr)) {
        stage = "ReleaseBuffer";
        hr = render->ReleaseBuffer(frames, AUDCLNT_BUFFERFLAGS_SILENT);
    }
    if (SUCCEEDED(hr)) { stage = "Start"; hr = client->Start(); }

    bool streaming = report.check("a shared-mode stream opens and starts on the playback endpoint",
        SUCCEEDED(hr), SUCCEEDED(hr) ? "" : std::string(stage) + ": " + hresultText(hr));
    Ticker ticker(section, layout.registerBase, layoutRequest.periodSizeBytes);

    if (streaming) {
        // The audio engine registers an event for the stream; that completes
        // the pending wait with no data, the cue to ask again.
        bool woke = firstWait.wait(10000);

        report.spec("the pending wait completes when a client registers an event",
            firstWait.result(), kStatusSuccess, 0);

        if (woke) {
            ControlResult second = controlRequest(
                device, kWaitNotifications, nullptr, 0, records, sizeof(records), 1000);

            report.spec("the next wait returns the queued event at once", second, kStatusSuccess);

            uint64_t count = second.informationValid ? second.information / 16 : 0;

            report.check("  it reports whole records",
                second.informationValid && second.information >= 16 && second.information % 16 == 0,
                "information " + std::to_string(second.information));

            for (uint64_t i = 0; i < count; ++i) {
                HANDLE event = (HANDLE)(uintptr_t)records[i].handle;
                uint32_t index = (uint32_t)(records[i].associatedData >> 32);
                uint32_t access = grantedAccess(event);
                DWORD flags = 0;
                char detail[160];

                snprintf(detail, sizeof(detail), "handle 0x%llx index %u generation %u access 0x%08X",
                    (unsigned long long)records[i].handle, index,
                    (uint32_t)records[i].associatedData, access);
                report.check("  the record names the playback endpoint's index",
                    index == 0, detail);
                report.check("  its handle may signal and wait on the event and nothing else",
                    access == (EVENT_MODIFY_STATE | SYNCHRONIZE), detail);
                report.check("  its handle is not inheritable",
                    GetHandleInformation(event, &flags) && !(flags & HANDLE_FLAG_INHERIT));
                report.check("  its handle signals an event", SetEvent(event) != 0);
                ticker.add(event, index);
            }
        }

        ticker.start();
        Sleep(1000);

        RegisterRecord record = readRecord(section, layout.registerBase, 0);

        report.check("the stream's register record shows it running", (record.generation & 1) == 1,
            describe(record));
        report.check("  its buffer lies in whole cells inside the audio area",
            record.bufferSize > 0 && record.bufferOffset % kCell == 0 &&
            (uint64_t)record.bufferOffset + record.bufferSize <= layout.registerBase,
            describe(record));
        report.check("  its active channel count is the endpoint's",
            record.activeChannelCount == 2, describe(record));

        UINT32 padding = 0;

        hr = client->GetCurrentPadding(&padding);
        report.check("the stream is still valid after a second of ticks", SUCCEEDED(hr),
            SUCCEEDED(hr) ? "" : hresultText(hr));

        RegisterRecord before = record;

        client->Stop();
        render->Release();
        render = nullptr;
        client->Release();
        client = nullptr;

        bool stopped = false;

        for (int i = 0; i < 50 && !stopped; ++i) {
            Sleep(100);
            record = readRecord(section, layout.registerBase, 0);
            stopped = (record.generation & 1) == 0 && record.generation != before.generation;
        }

        report.check("closing the stream clears the running bit and moves the generation on",
            stopped, describe(record));

        // An exclusive-mode, event-driven stream. Here the client process
        // itself opens the pin, has the buffer and the position register
        // mapped into it and hands the driver its event, all of which the
        // audio engine's process does for a shared-mode stream. In a 32-bit
        // build of this program these are the driver's 32-bit paths.
        IAudioClient *exclusive = nullptr;
        IAudioRenderClient *exclusiveRender = nullptr;
        HANDLE clientEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        WAVEFORMATEXTENSIBLE native = {};
        REFERENCE_TIME period = 0, minimumPeriod = 0;

        native.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        native.Format.nChannels = 2;
        native.Format.nSamplesPerSec = layoutRequest.sampleRate;
        native.Format.wBitsPerSample = (WORD)(layoutRequest.sampleSize * 8);
        native.Format.nBlockAlign = (WORD)(2 * layoutRequest.sampleSize);
        native.Format.nAvgBytesPerSec = native.Format.nBlockAlign * native.Format.nSamplesPerSec;
        native.Format.cbSize = 22;
        native.Samples.wValidBitsPerSample = native.Format.wBitsPerSample;
        native.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
        native.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;

        stage = "Activate";
        hr = found.render[0]->Activate(
            __uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **)&exclusive);

        if (SUCCEEDED(hr)) {
            stage = "IsFormatSupported";
            hr = exclusive->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &native.Format, nullptr);
        }

        if (report.check("the endpoint takes its own format (32-bit PCM, 48 kHz, stereo) in exclusive mode",
                hr == S_OK, hr == S_OK ? "" : std::string(stage) + ": " + hresultText(hr))) {

            stage = "GetDevicePeriod";
            hr = exclusive->GetDevicePeriod(&period, &minimumPeriod);

            if (SUCCEEDED(hr)) {
                stage = "Initialize";
                hr = exclusive->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE,
                    AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, period, &native.Format, nullptr);
            }

            if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
                // The usual second attempt: ask for exactly the size the
                // device aligned the buffer to.
                UINT32 alignedFrames = 0;

                exclusive->GetBufferSize(&alignedFrames);
                exclusive->Release();
                exclusive = nullptr;
                period = (REFERENCE_TIME)(
                    10000000.0 * alignedFrames / native.Format.nSamplesPerSec + 0.5);
                hr = found.render[0]->Activate(
                    __uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **)&exclusive);

                if (SUCCEEDED(hr)) {
                    hr = exclusive->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE,
                        AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, period, &native.Format, nullptr);
                }
            }

            if (SUCCEEDED(hr)) { stage = "SetEventHandle"; hr = exclusive->SetEventHandle(clientEvent); }
            if (SUCCEEDED(hr)) { stage = "GetBufferSize"; hr = exclusive->GetBufferSize(&frames); }
            if (SUCCEEDED(hr)) {
                stage = "GetService";
                hr = exclusive->GetService(__uuidof(IAudioRenderClient), (void **)&exclusiveRender);
            }
            if (SUCCEEDED(hr)) { stage = "GetBuffer"; hr = exclusiveRender->GetBuffer(frames, &data); }
            if (SUCCEEDED(hr)) {
                stage = "ReleaseBuffer";
                hr = exclusiveRender->ReleaseBuffer(frames, AUDCLNT_BUFFERFLAGS_SILENT);
            }
            if (SUCCEEDED(hr)) { stage = "Start"; hr = exclusive->Start(); }

            if (report.check("an exclusive-mode, event-driven stream opens and starts", SUCCEEDED(hr),
                    SUCCEEDED(hr) ? "" : std::string(stage) + ": " + hresultText(hr))) {

                // The client's event reaches the host through the driver; a
                // wait that pends is woken with no data and asked again.
                int received = 0;

                for (int attempt = 0; attempt < 5 && !received; ++attempt) {
                    ControlResult waited = controlRequest(
                        device, kWaitNotifications, nullptr, 0, records, sizeof(records), 2000);

                    if (waited.status != kStatusSuccess || !waited.informationValid) {
                        continue;
                    }

                    for (uint64_t i = 0; i + 16 <= waited.information; i += 16) {
                        if ((uint32_t)(records[i / 16].associatedData >> 32) == 0) {
                            ticker.add((HANDLE)(uintptr_t)records[i / 16].handle, 0);
                            received++;
                        }
                    }
                }

                report.check("the host is handed the event the client registered", received > 0,
                    std::to_string(received) + " notification record(s)");
                report.check("the client's event is signalled when the host signals its handle",
                    WaitForSingleObject(clientEvent, 3000) == WAIT_OBJECT_0);

                record = readRecord(section, layout.registerBase, 0);
                report.check("the exclusive stream's register record shows it running",
                    (record.generation & 1) == 1 && record.bufferSize > 0 &&
                    record.activeChannelCount == 2 &&
                    (uint64_t)record.bufferOffset + record.bufferSize <= layout.registerBase,
                    describe(record));

                // The client fills its buffer each time it is signalled.
                bool refilled = true;

                for (int i = 0; i < 20 && refilled; ++i) {
                    refilled = WaitForSingleObject(clientEvent, 2000) == WAIT_OBJECT_0 &&
                        SUCCEEDED(exclusiveRender->GetBuffer(frames, &data)) &&
                        SUCCEEDED(exclusiveRender->ReleaseBuffer(frames, AUDCLNT_BUFFERFLAGS_SILENT));
                }

                report.check("the client is signalled and refills its buffer twenty times", refilled);
                before = record;
                exclusive->Stop();
            }
        }

        if (exclusiveRender) { exclusiveRender->Release(); }
        if (exclusive) { exclusive->Release(); }

        if ((before.generation & 1) == 1) {
            stopped = false;

            for (int i = 0; i < 50 && !stopped; ++i) {
                Sleep(100);
                record = readRecord(section, layout.registerBase, 0);
                stopped = (record.generation & 1) == 0 && record.generation != before.generation;
            }

            report.check("closing the exclusive stream clears the running bit", stopped, describe(record));
        }

        CloseHandle(clientEvent);
    }

    ticker.stop();

    if (render) { render->Release(); }
    if (client) { client->Release(); }
    if (mix) { CoTaskMemFree(mix); }

    found.release();

    // Other request types on a control handle.
    {
        OVERLAPPED overlapped = {};
        BYTE byte = 0;
        DWORD read = 0;

        overlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

        BOOL ok = ReadFile(device, &byte, 1, &read, &overlapped);
        DWORD error = ok ? 0 : GetLastError();

        if (!ok && error == ERROR_IO_PENDING) {
            CancelIoEx(device, &overlapped);
            ok = GetOverlappedResult(device, &overlapped, &read, TRUE);
            error = ok ? 0 : GetLastError();
        }

        report.check("a read on a control handle fails", !ok,
            "Win32 error " + std::to_string(error));
        CloseHandle(overlapped.hEvent);
    }

    if (args.has(L"registry-filter")) {
        // It can be started once in the driver's lifetime, by anyone.
        ControlResult first = controlRequest(device, kStartRegistryFilter, nullptr, 0, nullptr, 0);

        report.check("start registry filter succeeds or was already started",
            first.status == kStatusSuccess || first.status == kStatusResourceInUse,
            statusText(first.status));
        report.spec("start registry filter a second time",
            controlRequest(device, kStartRegistryFilter, nullptr, 0, nullptr, 0),
            kStatusResourceInUse);
    }

    // Closing the handle cancels a pending wait, withdraws the endpoints and
    // unmaps the section.
    ControlRequest lastWait;

    lastWait.start(device, kWaitNotifications, nullptr, 0, records, sizeof(records));

    bool pending = !lastWait.wait(300);

    markSection(section);
    CloseHandle(device);

    if (pending) {
        lastWait.wait(10000);
        report.spec("closing the handle cancels a pending wait", lastWait.result(), kStatusCancelled);
    } else {
        report.observe("a wait issued before the close (events were still queued)", lastWait.result());
    }

    report.check("the endpoints are gone once the handle is closed", waitForEndpointsGone(names, 30));

    std::string unmapDetail;
    bool unmapped = sectionUnmapped(section, &unmapDetail);

    report.check("the section is unmapped once the handle is closed", unmapped, unmapDetail);
}

// A file opened relative to a control handle is neither a control handle nor
// anything kernel streaming made, so the open has to fail, and the
// control handle has to work afterwards.
void relativeOpenCases(Report& report, const std::wstring& path)
{
    typedef LONG (NTAPI *NtCreateFileFn)(
        HANDLE *file, ACCESS_MASK access, OBJECT_ATTRIBUTES *attributes, IO_STATUS_BLOCK *status,
        LARGE_INTEGER *allocationSize, ULONG fileAttributes, ULONG shareAccess,
        ULONG createDisposition, ULONG createOptions, void *ea, ULONG eaLength);
    NtCreateFileFn create = (NtCreateFileFn)GetProcAddress(
        GetModuleHandleW(L"ntdll.dll"), "NtCreateFile");
    HANDLE device = openControlDevice(path);

    if (!report.check("the control device opens", device != INVALID_HANDLE_VALUE && create != nullptr)) {
        return;
    }

    const wchar_t *const names[] = { L"x", L"" };

    for (const wchar_t *text : names) {
        UNICODE_STRING name = {};
        OBJECT_ATTRIBUTES attributes = {};
        IO_STATUS_BLOCK iosb = {};
        HANDLE child = nullptr;

        name.Buffer = (PWSTR)text;
        name.Length = (USHORT)(wcslen(text) * sizeof(wchar_t));
        name.MaximumLength = name.Length;
        attributes.Length = sizeof(attributes);
        attributes.RootDirectory = device;
        attributes.ObjectName = &name;
        attributes.Attributes = OBJ_CASE_INSENSITIVE;

        LONG status = create(&child, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &attributes, &iosb,
            nullptr, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, 1 /* FILE_OPEN */, 0, nullptr, 0);

        report.check(std::string("an open of \"") + narrow(text) + "\" relative to a control handle fails",
            status < 0, statusText((uint32_t)status));

        if (status >= 0 && child) {
            CloseHandle(child);
        }
    }

    LayoutRequest layout = validLayout(kCell);
    LayoutReply reply = {};

    report.spec("set buffer layout on that control handle afterwards",
        controlRequest(device, kSetBufferLayout, &layout, sizeof(layout), &reply, sizeof(reply)),
        kStatusSuccess);
    CloseHandle(device);
}

typedef LONG (NTAPI *NtCreateFileRoutine)(
    HANDLE *file, ACCESS_MASK access, OBJECT_ATTRIBUTES *attributes, IO_STATUS_BLOCK *status,
    LARGE_INTEGER *allocationSize, ULONG fileAttributes, ULONG shareAccess,
    ULONG createDisposition, ULONG createOptions, void *ea, ULONG eaLength);

// The interface path of the enabled wave filter of the endpoint with this
// ID; empty while Windows doesn't list one.
std::wstring enabledWaveFilter(const std::wstring& endpointId)
{
    std::wstring instanceId = sarDeviceInstanceId();
    ULONG length = 0;
    GUID category = KSCATEGORY_AUDIO;

    if (instanceId.empty() ||
        CM_Get_Device_Interface_List_SizeW(&length, &category, (DEVINSTID_W)instanceId.c_str(),
            CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || length == 0) {
        return L"";
    }

    std::vector<wchar_t> buffer(length + 1, L'\0');

    if (CM_Get_Device_Interface_ListW(&category, (DEVINSTID_W)instanceId.c_str(), buffer.data(),
            length, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS) {
        return L"";
    }

    std::wstring wanted = L"\\" + endpointId + L"_";

    for (const wchar_t *p = buffer.data(); *p; p += wcslen(p) + 1) {
        std::wstring path = p;
        std::wstring folded = path;

        for (wchar_t& c : folded) {
            c = (wchar_t)towlower(c);
        }

        if (folded.find(wanted) != std::wstring::npos && folded.find(L"_topology") == std::wstring::npos) {
            return path;
        }
    }

    return L"";
}

// Opens the streaming pin of a wave filter with a format of 32-bit stereo
// PCM at 48 kHz, the way the audio engine does.
HANDLE openStreamingPin(HANDLE filter, HANDLE pinToHandle, LONG *status)
{
    NtCreateFileRoutine create = (NtCreateFileRoutine)GetProcAddress(
        GetModuleHandleW(L"ntdll.dll"), "NtCreateFile");
    struct ConnectBlob
    {
        KSPIN_CONNECT connect;
        KSDATAFORMAT format;
        WAVEFORMATEXTENSIBLE wave;
    };
    ConnectBlob blob = {};

    blob.connect.Interface.Set = KSINTERFACESETID_Standard;
    blob.connect.Interface.Id = KSINTERFACE_STANDARD_LOOPED_STREAMING;
    blob.connect.Medium.Set = KSMEDIUMSETID_Standard;
    blob.connect.Medium.Id = KSMEDIUM_TYPE_ANYINSTANCE;
    blob.connect.PinId = 0;
    blob.connect.PinToHandle = pinToHandle;
    blob.connect.Priority.PriorityClass = KSPRIORITY_NORMAL;
    blob.connect.Priority.PrioritySubClass = 1;
    blob.format.FormatSize = sizeof(KSDATAFORMAT) + sizeof(WAVEFORMATEXTENSIBLE);
    blob.format.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    blob.format.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    blob.format.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;
    blob.format.SampleSize = 8;
    blob.wave.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    blob.wave.Format.nChannels = 2;
    blob.wave.Format.nSamplesPerSec = 48000;
    blob.wave.Format.wBitsPerSample = 32;
    blob.wave.Format.nBlockAlign = 8;
    blob.wave.Format.nAvgBytesPerSec = 48000 * 8;
    blob.wave.Format.cbSize = 22;
    blob.wave.Samples.wValidBitsPerSample = 32;
    blob.wave.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;

    const wchar_t *prefix = KSSTRING_Pin L"\\";
    std::vector<wchar_t> name(prefix, prefix + wcslen(prefix));

    name.resize(name.size() + (sizeof(blob) + 1) / 2);
    memcpy(name.data() + wcslen(prefix), &blob, sizeof(blob));

    UNICODE_STRING string = {};
    OBJECT_ATTRIBUTES attributes = {};
    IO_STATUS_BLOCK iosb = {};
    HANDLE pin = nullptr;

    string.Buffer = name.data();
    string.Length = (USHORT)(name.size() * sizeof(wchar_t));
    string.MaximumLength = string.Length;
    attributes.Length = sizeof(attributes);
    attributes.RootDirectory = filter;
    attributes.ObjectName = &string;
    attributes.Attributes = OBJ_CASE_INSENSITIVE;
    *status = create(&pin, GENERIC_READ | GENERIC_WRITE, &attributes, &iosb, nullptr, 0, 0,
        1 /* FILE_OPEN */, 0, nullptr, 0);
    return *status >= 0 ? pin : nullptr;
}

// Opens the wave filter of an endpoint that was just created, once Windows
// lists it.
HANDLE openWaveFilter(const wchar_t *endpointId)
{
    std::wstring path;

    for (int i = 0; i < 150 && path.empty(); ++i) {
        path = enabledWaveFilter(endpointId);

        if (path.empty()) {
            Sleep(100);
        }
    }

    return path.empty() ? INVALID_HANDLE_VALUE : CreateFileW(
        path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
}

// Opens the pin, waiting for the audio service to let go of it: Windows
// looks at a new endpoint by opening it.
HANDLE openFreePin(HANDLE filter, LONG *status)
{
    HANDLE pin = nullptr;

    for (int i = 0; i < 50 && !pin; ++i) {
        pin = openStreamingPin(filter, nullptr, status);

        if (!pin) {
            Sleep(100);
        }
    }

    return pin;
}

// An endpoint that reports a delay, with this test as both the host and the
// client, so that every answer is known exactly.
void packetCases(Report& report, const std::wstring& path)
{
    logf("An endpoint that reports a delay");

    HANDLE device = openControlDevice(path);

    if (!report.check("the control device opens", device != INVALID_HANDLE_VALUE)) {
        return;
    }

    LayoutRequest layout = validLayout(16 << 20);
    LayoutReply reply = {};
    auto createEndpoint = [&](EndpointRequest& request, uint32_t length = sizeof(EndpointRequest)) {
        return controlRequest(device, kCreateEndpoint, &request, length, nullptr, 0, 60000);
    };

    report.spec("set buffer layout",
        controlRequest(device, kSetBufferLayout, &layout, sizeof(layout), &reply, sizeof(reply)),
        kStatusSuccess);

    const int64_t kDelay = 1000;
    EndpointRequest delayed = validEndpoint(2, 0, 2, L"sarconformancedelay", L"SarConformance Delay");
    EndpointRequest plain = validEndpoint(2, 1, 2, L"sarconformanceplain", L"SarConformance Plain");
    EndpointRequest bad = validEndpoint(1, 2, 2, L"sarconformancebad", L"SarConformance Bad");

    bad.presentationDelay = 1;
    report.spec("create a recording endpoint with a delay", createEndpoint(bad), kStatusInvalidParameter);
    bad.type = 2;
    bad.presentationDelay = 1920001;
    report.spec("create a playback endpoint with a delay over ten seconds",
        createEndpoint(bad), kStatusInvalidParameter);
    bad.presentationDelay = 0;
    report.spec("create endpoint, input without the delay",
        createEndpoint(bad, sizeof(bad) - 4), kStatusBufferOverflow, 0);
    delayed.presentationDelay = (uint32_t)kDelay;
    report.spec("create a playback endpoint with a delay", createEndpoint(delayed), kStatusSuccess);
    report.spec("create one without", createEndpoint(plain), kStatusSuccess);

    BYTE *section = (BYTE *)(uintptr_t)reply.virtualAddress;
    auto registers = (volatile RegisterRecord *)(section + reply.registerBase);
    auto positions = (volatile PositionRecord *)(section + reply.registerBase + kCell);
    auto publish = [&](uint32_t generation, uint64_t frames, uint64_t time) {
        positions[0].sequence = positions[0].sequence | 1;
        MemoryBarrier();
        positions[0].generation = generation;
        positions[0].frames = frames;
        positions[0].time = time;
        MemoryBarrier();
        positions[0].sequence = positions[0].sequence + 1;
    };

    // What the driver has to make of the packets written so far.
    const int64_t kPacket = 480;
    int64_t writes = 0, lost = 0;
    uint64_t heard = 0;
    auto startOver = [&] {
        writes = lost = 0;
        heard = 0;
    };

    HANDLE pin = nullptr;
    auto rt = [&](ULONG id, ULONG flags, void *value, uint32_t length) {
        KSPROPERTY property = {};

        property.Set = KSPROPSETID_RtAudio;
        property.Id = id;
        property.Flags = flags;
        return controlRequest(pin, IOCTL_KS_PROPERTY, &property, sizeof(property), value, length);
    };
    auto count = [&](ULONG *packets) {
        *packets = 0xDDDDDDDD;
        return rt(KSPROPERTY_RTAUDIO_PACKETCOUNT, KSPROPERTY_TYPE_GET, packets, sizeof(*packets));
    };
    auto position = [&](KSAUDIO_PRESENTATION_POSITION *value) {
        memset(value, 0xDD, sizeof(*value));
        return rt(KSPROPERTY_RTAUDIO_PRESENTATION_POSITION, KSPROPERTY_TYPE_GET, value, sizeof(*value));
    };
    auto write = [&](ULONG number) {
        KSRTAUDIO_SETWRITEPACKET_INFO info = {};

        info.PacketNumber = number;

        // This process opened the pin, so to the driver it is the audio
        // engine with a shared-mode stream, and every packet counts.
        lost = ++writes - (int64_t)number;
        return rt(KSPROPERTY_RTAUDIO_SETWRITEPACKET, KSPROPERTY_TYPE_SET, &info, sizeof(info));
    };
    auto allocate = [&](ULONG bytes, ULONG notifications, KSRTAUDIO_BUFFER *buffer) {
        KSRTAUDIO_BUFFER_PROPERTY_WITH_NOTIFICATION property = {};

        property.Property.Set = KSPROPSETID_RtAudio;
        property.Property.Id = KSPROPERTY_RTAUDIO_BUFFER_WITH_NOTIFICATION;
        property.Property.Flags = KSPROPERTY_TYPE_GET;
        property.RequestedBufferSize = bytes;
        property.NotificationCount = notifications;
        return controlRequest(pin, IOCTL_KS_PROPERTY, &property, sizeof(property), buffer, sizeof(*buffer));
    };
    auto setState = [&](KSSTATE state) {
        KSPROPERTY property = {};

        property.Set = KSPROPSETID_Connection;
        property.Id = KSPROPERTY_CONNECTION_STATE;
        property.Flags = KSPROPERTY_TYPE_SET;
        return controlRequest(pin, IOCTL_KS_PROPERTY, &property, sizeof(property), &state, sizeof(state));
    };
    auto expectCount = [&](const char *when, ULONG expected) {
        ULONG packets = 0;
        ControlResult result = count(&packets);

        report.check(std::string("packet count ") + when,
            result.status == kStatusSuccess && packets == expected,
            statusText(result.status) + ", " + std::to_string(packets) + ", expected " + std::to_string(expected));
    };
    auto expectPosition = [&](const char *when, uint64_t taken, uint64_t time) {
        int64_t now = (int64_t)taken - kDelay + lost * kPacket;
        uint64_t frames = heard = std::max(heard, (uint64_t)std::max<int64_t>(now, 0));
        KSAUDIO_PRESENTATION_POSITION value = {};
        ControlResult result = position(&value);

        report.check(std::string("presentation position ") + when,
            result.status == kStatusSuccess && value.u64PositionInBlocks == frames &&
            (time ? value.u64QPCPosition == time : value.u64QPCPosition != 0),
            statusText(result.status) + ", frame " + std::to_string(value.u64PositionInBlocks) +
                " at " + std::to_string(value.u64QPCPosition) + ", expected " + std::to_string(frames));
    };

    LONG status = 0;
    KSRTAUDIO_BUFFER buffer = {};
    KSAUDIO_PRESENTATION_POSITION value = {};
    ULONG packets = 0;

    // The endpoint that reports nothing is the pin SAR always had. Windows
    // decides how to stream by whether "set write packet" exists.
    HANDLE filter = openWaveFilter(plain.id);

    pin = filter == INVALID_HANDLE_VALUE ? nullptr : openFreePin(filter, &status);

    if (report.check("a pin opens on the endpoint without a delay", pin != nullptr, statusText((uint32_t)status))) {
        report.spec("  packet count", count(&packets), 0xC0000002);
        report.spec("  presentation position", position(&value), 0xC0000002);
        report.spec("  set write packet does not exist", write(0), 0xC0000225);
        startOver();
        report.spec("  a buffer of 480 frames with one notification", allocate(480 * 8, 1, &buffer), kStatusSuccess);
        report.check("    it is as long as the layout's minimum", buffer.ActualBufferSize == 960 * 8,
            std::to_string(buffer.ActualBufferSize) + " bytes");
        CloseHandle(pin);
    }

    if (filter != INVALID_HANDLE_VALUE) {
        CloseHandle(filter);
    }

    filter = openWaveFilter(delayed.id);
    pin = filter == INVALID_HANDLE_VALUE ? nullptr : openFreePin(filter, &status);

    if (!report.check("a pin opens on the endpoint with a delay", pin != nullptr, statusText((uint32_t)status))) {
        CloseHandle(device);
        return;
    }

    report.spec("packet count without a buffer", count(&packets), 0xC00000BB);
    expectPosition("without a buffer", 0, 0);

    // An odd number of frames is rounded up to two equal packets, and the
    // layout's minimum of 960 does not apply.
    report.spec("a buffer of 883 frames with two notifications", allocate(883 * 8, 2, &buffer), kStatusSuccess);
    report.check("  it is made of two equal packets and no longer", buffer.ActualBufferSize == 884 * 8,
        std::to_string(buffer.ActualBufferSize) + " bytes");
    CloseHandle(pin);
    pin = openFreePin(filter, &status);

    if (!report.check("the pin opens again", pin != nullptr, statusText((uint32_t)status))) {
        CloseHandle(filter);
        CloseHandle(device);
        return;
    }

    // Two packets of 480 frames.
    report.spec("a buffer of 960 frames with two notifications", allocate(960 * 8, 2, &buffer), kStatusSuccess);
    report.check("  it has the size asked for", buffer.ActualBufferSize == 960 * 8,
        std::to_string(buffer.ActualBufferSize) + " bytes");

    uint32_t late = registers[0].latePackets;

    setState(KSSTATE_ACQUIRE);
    setState(KSSTATE_PAUSE);
    expectCount("before the stream runs", 0);
    report.spec("write packet 0 before the stream runs", write(0), kStatusSuccess);
    report.spec("write packet 1 before the stream runs", write(1), kStatusSuccess);
    report.spec("write packet 2, which has no room", write(2), 0xC000003C);
    report.spec("the stream runs", setState(KSSTATE_RUN), kStatusSuccess);

    uint32_t generation = registers[0].generation;

    report.check("  the running bit is set", (generation & 1) == 1);
    expectCount("before the host has taken anything", 0);
    expectPosition("before the host has taken anything", 0, 0);

    publish(generation, 480, 111111);
    expectCount("after 480 frames", 1);
    expectPosition("after 480 frames, less than the delay", 480, 111111);
    report.spec("write the packet after the one that is next", write(2), kStatusSuccess);
    report.spec("write the packet that is next, still untouched", write(1), kStatusSuccess);
    report.spec("write a packet that is gone", write(0), 0xC000003D);

    publish(generation, 1504, 222222);
    expectCount("after 1504 frames", 3);
    expectPosition("after 1504 frames", 1504, 222222);
    report.spec("write a packet of which 64 frames are gone", write(3), 0xC000003D);
    report.spec("write the one after it", write(4), kStatusSuccess);
    report.check("the host is told of three packets at the wrong time",
        registers[0].latePackets == late + 3, std::to_string(registers[0].latePackets - late));

    // Far along: beyond 32 bits of frames.
    publish(generation, 480ull * 10000000 + 5, 333333);
    expectCount("after ten million packets", 10000000);
    expectPosition("after ten million packets", 480ull * 10000000 + 5, 333333);

    publish(generation + 2, 4800, 444444);
    expectCount("when what is published is another stream's", 0);
    expectPosition("does not go back when what is published is another stream's", 0, 0);

    publish(generation, 1504, 555555);
    positions[0].sequence = positions[0].sequence | 1;
    report.spec("packet count while the host is writing", count(&packets), 0xC00000A3);
    positions[0].sequence = positions[0].sequence + 1;

    setState(KSSTATE_PAUSE);
    expectCount("while paused", 3);
    report.spec("write a packet again while paused", write(3), kStatusSuccess);
    setState(KSSTATE_RUN);
    expectCount("running again", 3);

    setState(KSSTATE_PAUSE);
    setState(KSSTATE_ACQUIRE);
    setState(KSSTATE_STOP);
    startOver();
    expectCount("once stopped", 0);
    expectPosition("once stopped", 0, 555555);
    setState(KSSTATE_ACQUIRE);
    setState(KSSTATE_PAUSE);

    // The audio engine's first packet can come just before the stream runs.
    write(1);
    setState(KSSTATE_RUN);
    publish(generation, 1504 + 1440, 666666);

    // As if Windows had written these in their time.
    write(2);
    write(3);
    expectCount("counts from the stop", 3);
    expectPosition("counts from the stop", 1440, 666666);
    report.check("  which is 440", heard == 440, std::to_string(heard));

    // The host stands still. Windows writes a packet there is no room for,
    // and then goes back: two packets of its audio are never heard.
    report.spec("write packet 4", write(4), kStatusSuccess);
    report.spec("write packet 5 while the host stands still", write(5), 0xC000003C);
    expectPosition("before Windows goes on", 1440, 666666);
    report.spec("write packet 4 again", write(4), kStatusSuccess);
    expectPosition("moves on by the two packets lost", 1440, 666666);
    report.check("  which is 1400", heard == 440 + 2 * 480, std::to_string(heard));
    // And then Windows is late: it leaves two numbers out.
    publish(generation, 1504 + 480 * 6, 777777);
    report.spec("write packet 7", write(7), kStatusSuccess);
    expectPosition("allows for numbers left out", 480 * 6, 777777);
    report.check("  which is 1880", heard == 480 * 6 - 1000, std::to_string(heard));

    // A packet the driver can't judge, because the host is writing its
    // record, has been produced all the same. Windows writes the number
    // again, with new audio, and the first is lost.
    positions[0].sequence = positions[0].sequence | 1;
    report.spec("write packet 8 while the host is writing", write(8), 0xC00000A3);
    publish(generation, 1504 + 480 * 7, 888888);
    report.spec("write packet 8 again", write(8), kStatusSuccess);
    expectPosition("counts the packet that could not be judged", 480 * 7, 888888);
    report.check("  which is 2840", heard == 480 * 7 - 1000 + 480, std::to_string(heard));

    // Started again while the host is writing its record: what the driver
    // read when the stream stopped still counts.
    setState(KSSTATE_PAUSE);
    setState(KSSTATE_ACQUIRE);
    setState(KSSTATE_STOP);
    startOver();
    positions[0].sequence = positions[0].sequence | 1;
    setState(KSSTATE_ACQUIRE);
    positions[0].sequence = positions[0].sequence + 1;
    setState(KSSTATE_PAUSE);
    setState(KSSTATE_RUN);
    expectCount("after a start that could not read the record", 0);
    publish(generation, 1504 + 480 * 9, 999999);
    expectCount("  and two packets later", 2);

    BYTE tooShort[8] = {};

    report.check("presentation position into 8 bytes fails",
        (int32_t)rt(KSPROPERTY_RTAUDIO_PRESENTATION_POSITION, KSPROPERTY_TYPE_GET, tooShort, sizeof(tooShort)).status < 0);

    // The client goes on after the host has gone.
    CloseHandle(device);
    report.spec("packet count after the host has gone", count(&packets), 0xC0000225);
    report.spec("set write packet after the host has gone", write(4), 0xC0000225);
    CloseHandle(pin);
    CloseHandle(filter);
}

// Kernel streaming requests that carry a handle: a pin connection that names
// another pin to connect to, and the properties that give a pin a clock or
// an allocator. Given a control handle where a kernel streaming object is
// expected, each has to fail or be ignored, and the control handle has to
// work afterwards (section 5: kernel streaming is never given the driver's
// own context).
void foreignHandleCases(Report& report, const std::wstring& path)
{
    HANDLE device = openControlDevice(path);

    if (!report.check("the control device opens", device != INVALID_HANDLE_VALUE)) {
        return;
    }

    LayoutRequest layout = validLayout(16 << 20);
    LayoutReply reply = {};
    EndpointRequest endpoint = {};

    endpoint.type = 2;
    endpoint.index = 0;
    endpoint.channelCount = 2;
    wcscpy_s(endpoint.id, L"sarconformancehandles");
    wcscpy_s(endpoint.name, L"SarConformance Handles");

    bool ready =
        controlRequest(device, kSetBufferLayout, &layout, sizeof(layout), &reply, sizeof(reply)).status == kStatusSuccess &&
        controlRequest(device, kCreateEndpoint, &endpoint, sizeof(endpoint), nullptr, 0, 60000).status == kStatusSuccess;
    HANDLE filter = ready ? openWaveFilter(endpoint.id) : INVALID_HANDLE_VALUE;

    if (!report.check("an endpoint's wave filter opens", filter != INVALID_HANDLE_VALUE)) {
        CloseHandle(device);
        return;
    }

    LONG status = 0;
    HANDLE pin = openStreamingPin(filter, device, &status);

    // Whether it failed or not, the machine is still here to say so.
    report.check("a pin connection naming a control handle as its target is survived", true,
        statusText((uint32_t)status));

    if (pin) {
        CloseHandle(pin);
    }

    pin = openStreamingPin(filter, nullptr, &status);

    if (report.check("a pin opens on the wave filter", pin != nullptr, statusText((uint32_t)status))) {
        const struct { ULONG id; const char *name; } properties[] = {
            { KSPROPERTY_STREAM_MASTERCLOCK, "master clock" },
            { KSPROPERTY_STREAM_ALLOCATOR, "allocator" },
        };

        for (const auto& item : properties) {
            KSPROPERTY property = {};
            HANDLE value = device;

            property.Set = KSPROPSETID_Stream;
            property.Id = item.id;
            property.Flags = KSPROPERTY_TYPE_SET;

            ControlResult result = controlRequest(
                pin, IOCTL_KS_PROPERTY, &property, sizeof(property), &value, sizeof(value));

            report.check(std::string("setting a pin's ") + item.name + " to a control handle is survived", true,
                statusText(result.status));
        }

        CloseHandle(pin);
    }

    CloseHandle(filter);
    endpoint.type = 1;
    endpoint.index = 1;
    wcscpy_s(endpoint.id, L"sarconformancehandles2");
    report.spec("create endpoint on that control handle afterwards",
        controlRequest(device, kCreateEndpoint, &endpoint, sizeof(endpoint), nullptr, 0, 60000),
        kStatusSuccess);
    CloseHandle(device);
}

} // namespace

int cmdConformance(const Args& args)
{
    bool legacy = args.has(L"legacy-quirks");
    Report report(legacy);
    std::wstring path = controlDevicePath();

    logf("Control interface conformance (%d-bit process%s)", (int)sizeof(void *) * 8,
        legacy ? ", expecting the quirks of releases up to 0.13" : "");

    if (args.has(L"only-relative-open") || args.has(L"only-handle-cases")) {
        // Just these, for a driver the rest of this test is not written for.
        if (report.check("the control device is present", !path.empty())) {
            relativeOpenCases(report, path);

            if (args.has(L"only-handle-cases")) {
                foreignHandleCases(report, path);
            }
        }
    } else if (report.check("the control device is present", !path.empty())) {
        accessCases(report, path);
        beforeLayoutCases(report, path, legacy);
        replyFailureCases(report, path);
        geometryCases(report, path, legacy);
        endpointAndStreamCases(report, path, args, legacy);

        if (!legacy) {
            relativeOpenCases(report, path);
            foreignHandleCases(report, path);
            packetCases(report, path);
        }
    }

    bool passed = report.passed();

    logf("%s: %d failed", passed ? "PASSED" : "FAILED", report.failures());

    JsonObject json;

    json.setString("command", "conformance")
        .setBool("passed", passed)
        .setBool("legacyQuirks", legacy)
        .setInt("processBits", (long long)sizeof(void *) * 8)
        .setInt("failures", report.failures())
        .setRaw("cases", report.toJson());

    if (args.has(L"results")) {
        writeTextFile(args.get(L"results"), json.str());
    }

    return passed ? 0 : 2;
}

} // namespace SarTest
