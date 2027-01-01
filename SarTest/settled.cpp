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

#include "settled.h"

#include "control.h"
#include "install.h"
#include "wasapi.h"

namespace SarTest {

namespace {

// Publishes one endpoint pair straight through the control device, without
// SarAsio and its configuration. Returns the status of the first request
// that failed.
uint32_t publishPair(HANDLE device, const EndpointLayout& names)
{
    LayoutRequest layout = {};
    LayoutReply reply = {};

    layout.bufferSize = 1 << 20;
    layout.sampleRate = 48000;
    layout.sampleSize = 4;
    layout.periodSizeBytes = 480 * 4;
    layout.minimumFrameCount = 2;

    uint32_t status = controlRequest(
        device, kSetBufferLayout, &layout, sizeof(layout), &reply, sizeof(reply)).status;

    for (uint32_t index = 0; index < 2 && status == kStatusSuccess; ++index) {
        EndpointRequest endpoint = {};
        bool playback = index == 0;

        endpoint.type = playback ? 2 : 1;
        endpoint.index = index;
        endpoint.channelCount = 2;
        wcsncpy_s(endpoint.id,
            widen(playback ? names.playbackId(0) : names.recordingId(0)).c_str(), _TRUNCATE);
        wcsncpy_s(endpoint.name,
            (playback ? names.playbackName(0) : names.recordingName(0)).c_str(), _TRUNCATE);
        status = controlRequest(
            device, kCreateEndpoint, &endpoint, sizeof(endpoint), nullptr, 0, 120000).status;
    }

    return status;
}

} // namespace

SettledResult waitUntilSettled(int timeoutSeconds)
{
    SettledResult result;
    HANDLE device = openControlDevice(controlDevicePath());

    if (device == INVALID_HANDLE_VALUE) {
        logf("Couldn't open the control device: %s", lastErrorText(GetLastError()).c_str());
        return result;
    }

    EndpointLayout names;
    FILETIME now;

    GetSystemTimePreciseAsFileTime(&now);
    names.pairs = 1;
    names.prefix = L"SarTestSettled";
    names.idPrefix = names.prefix + std::to_wstring(
        ((unsigned long long)now.dwHighDateTime << 32) | now.dwLowDateTime);

    double started = nowMs();
    uint32_t status = publishPair(device, names);

    if (status != kStatusSuccess) {
        logf("Couldn't publish an endpoint pair: %s", statusText(status).c_str());
        CloseHandle(device);
        return result;
    }

    FoundEndpoints found;
    bool shown = findEndpoints(names, timeoutSeconds, &found);

    result.published = true;
    result.shownMs = nowMs() - started;
    found.release();
    CloseHandle(device);

    // It goes again before anything else starts.
    result.settled = shown && waitForEndpointsGone(names, timeoutSeconds);
    logf(shown ? "A new endpoint pair was there after %.0f ms" :
        "A new endpoint pair was not there after %.0f ms", result.shownMs);

    int left = 0;

    forgetUnusedInterfaces(names.idPrefix, &left);
    return result;
}

int cmdSettled(const Args& args)
{
    SettledResult result = waitUntilSettled(args.getInt(L"wait", 60));
    JsonObject json;

    json.setString("command", "settled")
        .setBool("passed", result.settled)
        .setBool("published", result.published)
        .setDouble("shownMs", result.shownMs);

    if (args.has(L"results")) {
        writeTextFile(args.get(L"results"), json.str());
    }

    return result.settled ? 0 : result.published ? 2 : 1;
}

} // namespace SarTest
