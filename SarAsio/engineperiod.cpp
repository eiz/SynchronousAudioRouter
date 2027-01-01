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

#include "stdafx.h"
#include "engineperiod.h"
#include "mmwrapper.h"
#include "sar.h"
#include "utility.h"

#include <audioclient.h>

#include <algorithm>

namespace Sar {

namespace {

// How often to look, and for how long. Windows can take a while over many
// endpoints, and longer when a host is restarted several times in a row.
const DWORD PollMs = 100;
const ULONGLONG GiveUpMs = 60000;
// How long Windows gets to look again before it is told once more, and how
// often it is told. Windows before version 1607 never will.
const ULONGLONG RetryMs = 2000;
const int MaxRefreshes = 3;

struct Endpoint
{
    DWORD index;
    std::wstring id;
    int refreshes = 0;
    ULONGLONG lastRefresh = 0;
};

std::wstring endpointId(IMMDevice *device)
{
    CComPtr<IPropertyStore> ps;
    PROPVARIANT value;
    std::wstring id;

    PropVariantInit(&value);

    if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &ps)) &&
        SUCCEEDED(ps->GetValue(
            PKEY_SynchronousAudioRouter_EndpointId, &value)) &&
        value.vt == VT_LPWSTR && value.pwszVal) {

        id = value.pwszVal;
    }

    PropVariantClear(&value);
    return id;
}

// The shortest period Windows offers on an endpoint; 0 if it doesn't say.
UINT32 offeredMinimum(IMMDevice *device)
{
    CComPtr<IAudioClient3> client;
    WAVEFORMATEX *format = nullptr;
    UINT32 defaultFrames = 0, step = 0, minimum = 0, maximum = 0;

    if (FAILED(device->Activate(
            __uuidof(IAudioClient3), CLSCTX_ALL, nullptr, (void **)&client)) ||
        FAILED(client->GetMixFormat(&format))) {

        return 0;
    }

    if (FAILED(client->GetSharedModeEnginePeriod(
        format, &defaultFrames, &step, &minimum, &maximum))) {

        minimum = 0;
    }

    CoTaskMemFree(format);
    return minimum;
}

} // namespace

// Shared with the thread, which can outlive the object: a call into Windows'
// audio service can take seconds, and the host's stop doesn't wait for it.
struct EnginePeriodCheck::State
{
    ~State()
    {
        if (stopEvent) {
            CloseHandle(stopEvent);
        }
    }

    bool refresh(DWORD index)
    {
        std::lock_guard<std::mutex> guard(lock);
        DWORD dummy;

        return device != INVALID_HANDLE_VALUE && DeviceIoControl(
            device, SAR_REFRESH_ENDPOINT, (LPVOID)&index, sizeof(index),
            nullptr, 0, &dummy, nullptr);
    }

    // Looks at the endpoints that are active, and drops those that are done.
    void check()
    {
        CComPtr<IMMDeviceEnumerator> enumerator;
        CComPtr<IMMDeviceCollection> devices;
        UINT count = 0;

        if (FAILED(CoCreateInstance(
                __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                __uuidof(IMMDeviceEnumerator), (LPVOID *)&enumerator)) ||
            FAILED(enumerator->EnumAudioEndpoints(
                eAll, DEVICE_STATE_ACTIVE, &devices)) ||
            FAILED(devices->GetCount(&count))) {

            return;
        }

        for (UINT i = 0; i < count && !endpoints.empty(); ++i) {
            CComPtr<IMMDevice> mmDevice;

            if (FAILED(devices->Item(i, &mmDevice))) {
                continue;
            }

            auto id = endpointId(mmDevice);
            auto endpoint = std::find_if(endpoints.begin(), endpoints.end(),
                [&](const Endpoint& e) { return !id.empty() && e.id == id; });

            if (endpoint == endpoints.end()) {
                continue;
            }

            auto now = GetTickCount64();
            auto offered = offeredMinimum(mmDevice);

            if (offered == minimumFrames) {
                endpoints.erase(endpoint);
            } else if (!offered || (endpoint->refreshes &&
                now - endpoint->lastRefresh < RetryMs)) {

                continue;
            } else if (endpoint->refreshes == MaxRefreshes) {
                LOG(WARNING) << "Windows keeps to a minimum period of "
                    << offered << " frames on " << TCHARToUTF8(id.c_str())
                    << " instead of " << minimumFrames << ".";
                endpoints.erase(endpoint);
            } else if (refresh(endpoint->index)) {
                LOG(INFO) << "Windows has a minimum period of " << offered
                    << " frames for " << TCHARToUTF8(id.c_str())
                    << " instead of " << minimumFrames << ": refreshing it.";
                endpoint->refreshes++;
                endpoint->lastRefresh = now;
            }
        }
    }

    std::mutex lock;
    HANDLE device = INVALID_HANDLE_VALUE;   // guarded by lock
    HANDLE stopEvent = nullptr;
    HMODULE module = nullptr;
    UINT32 minimumFrames = 0;
    std::vector<Endpoint> endpoints;        // the thread's
};

int minimumEnginePeriod(int asioFrames, int sampleRate)
{
    if (asioFrames >= sampleRate / 100) {
        return asioFrames;
    }

    int twoMs = (sampleRate + 499) / 500;
    int buffers = (twoMs + asioFrames - 1) / asioFrames;

    return asioFrames * (buffers > 2 ? buffers : 2);
}

int longestAsioBuffer(int sampleRate)
{
    return sampleRate / 10;
}

void EnginePeriodCheck::start(
    HANDLE device, const std::vector<EndpointConfig>& endpoints,
    int minimumFrames)
{
    stop();

    auto state = std::make_shared<State>();

    state->device = device;
    state->minimumFrames = (UINT32)minimumFrames;
    state->stopEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);

    for (size_t i = 0; i < endpoints.size(); ++i) {
        Endpoint endpoint;

        endpoint.index = (DWORD)i;
        endpoint.id = UTF8ToWide(endpoints[i].id);
        state->endpoints.push_back(endpoint);
    }

    // The thread keeps this DLL loaded, since the host may unload it as soon
    // as it has stopped SAR.
    if (!state->stopEvent || !GetModuleHandleEx(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCTSTR)&threadMain,
        &state->module)) {

        LOG(ERROR) << "Couldn't set up the engine period check: "
            << GetLastError();
        return;
    }

    auto param = new std::shared_ptr<State>(state);
    auto thread = CreateThread(nullptr, 0, threadMain, param, 0, nullptr);

    if (!thread) {
        LOG(ERROR) << "Couldn't start the engine period check: "
            << GetLastError();
        delete param;
        FreeLibrary(state->module);
        return;
    }

    CloseHandle(thread);
    _state = state;
}

void EnginePeriodCheck::stop()
{
    if (!_state) {
        return;
    }

    {
        std::lock_guard<std::mutex> guard(_state->lock);

        _state->device = INVALID_HANDLE_VALUE;
    }

    SetEvent(_state->stopEvent);
    _state = nullptr;
}

DWORD WINAPI EnginePeriodCheck::threadMain(LPVOID param)
{
    HMODULE module;

    {
        std::unique_ptr<std::shared_ptr<State>> owned(
            (std::shared_ptr<State> *)param);
        auto& state = **owned;
        auto started = GetTickCount64();

        module = state.module;

        if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
            while (!state.endpoints.empty() &&
                GetTickCount64() - started < GiveUpMs &&
                WaitForSingleObject(state.stopEvent, PollMs) == WAIT_TIMEOUT) {

                state.check();
            }

            CoUninitialize();
        }
    }

    FreeLibraryAndExitThread(module, 0);
}

} // namespace Sar
