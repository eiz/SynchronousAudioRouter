// SynchronousAudioRouter
// Copyright (C) 2015 Mackenzie Straight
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
#include "mmwrapper.h"
#include "sarclient.h"
#include "utility.h"

#include <atomic>
#include <cmath>

namespace Sar {

namespace {

// An endpoint's buffer is integer PCM. When the hardware interface's samples
// are 32-bit float, the virtual channels' are too, because a host wants one
// sample type across a device, and each sample is converted on its way
// between the endpoint and the host: full scale is 2^31 on one side and 1.0
// on the other. Each direction rounds to what the other side can hold, an
// integer sample to the 24 significant bits of a float and a float to the
// nearest 2^-31 of full scale, and a float outside full scale is clipped.
inline void floatFromInt32(char *target, const char *source)
{
    int32_t value;

    memcpy(&value, source, sizeof(value));

    float converted = (float)((double)value * (1.0 / 2147483648.0));

    memcpy(target, &converted, sizeof(converted));
}

inline void int32FromFloat(char *target, const char *source)
{
    float value;

    memcpy(&value, source, sizeof(value));

    double scaled = (double)value * 2147483648.0;
    int32_t converted;

    if (scaled >= 2147483647.0) {
        converted = INT32_MAX;
    } else if (scaled <= -2147483648.0) {
        converted = INT32_MIN;
    } else if (scaled != scaled) {
        // Not a number. Silence, not whatever the cast would make of it.
        converted = 0;
    } else {
        converted = (int32_t)lrint(scaled);
    }

    memcpy(target, &converted, sizeof(converted));
}

} // namespace

SarClient::SarClient(
    const DriverConfig& driverConfig,
    const BufferConfig& bufferConfig)
    : _driverConfig(driverConfig), _bufferConfig(bufferConfig),
      _device(INVALID_HANDLE_VALUE), _completionPort(nullptr),
      _handleQueueStarted(false)
{
    ZeroMemory(&_handleQueueCompletion, sizeof(HandleQueueCompletion));
}

void SarClient::tick(long bufferIndex)
{
    ATLASSERT(bufferIndex == 0 || bufferIndex == 1);
    bool hasUpdatedNotificationHandles = false;

    // tick might be called from a different thread than the main thread.
    // guard against concurrent tick and close which cause the _sharedBuffer
    // to be invalidated. Accessing its stale value will cause a crash in that case.
    std::lock_guard<std::mutex> registersLockGuard(_registersLock);
    if (!_registers)
        return;

    // for each endpoint
    // read isActive, generation and buffer offset/size/position
    //   if offset/size invalid, skip endpoint (fill asio buffers with 0)
    // if playback device:
    //   consume periodFrameSize * channelCount samples, demux to asio frames
    // if recording device:
    //   mux from asio frames
    // read isActive, generation
    //   if conflicted, skip endpoint and fill asio frames with 0
    // else increment position register
    for (size_t i = 0; i < _driverConfig.endpoints.size(); ++i) {
        auto& endpoint = _driverConfig.endpoints[i];
        auto& asioBuffers = _bufferConfig.asioBuffers[bufferIndex][i];
        auto asioBufferSize = (DWORD)(
            _bufferConfig.periodFrameSize * _bufferConfig.sampleSize);
        auto activeChannelCount = _registers[i].activeChannelCount;
        auto generation = _registers[i].generation;
        auto endpointBufferOffset = _registers[i].bufferOffset;
        auto endpointBufferSize = _registers[i].bufferSize;
        auto positionRegister = _registers[i].positionRegister;
        auto ntargets = (int)asioBuffers.size();
        auto frameChunkSize = asioBufferSize * activeChannelCount;
        auto notificationCount = _registers[i].notificationCount;

        if (!hasUpdatedNotificationHandles && notificationCount &&
            (GENERATION_NUMBER(generation) !=
             GENERATION_NUMBER(_notificationHandles[i].generation))) {

            updateNotificationHandles();
            hasUpdatedNotificationHandles = true;
        }

        // If endpoint is not active (no audio client), generate silence.
        //
        // The registers are shared with every process that has a stream on
        // one of the endpoints, and any of them can write anything there. So
        // nothing read from them is used before it has been checked against
        // the buffer, with comparisons that can't wrap: sizes that only look
        // consistent would send the copies below outside the buffer.
        if (!GENERATION_IS_ACTIVE(generation) ||
            !endpointBufferSize ||
            activeChannelCount == 0 ||
            activeChannelCount > SAR_MAX_CHANNEL_COUNT ||
            frameChunkSize > endpointBufferSize ||
            positionRegister >= endpointBufferSize ||
            endpointBufferOffset > _sharedBufferSize ||
            endpointBufferSize > _sharedBufferSize - endpointBufferOffset) {
            for (int ti = 0; ti < ntargets; ++ti) {
                if (asioBuffers[ti]) {
                    ZeroMemory(asioBuffers[ti], asioBufferSize);
                }
            }

            continue;
        }

        auto nextPositionRegister =
            (positionRegister + frameChunkSize) % endpointBufferSize;
        auto position = positionRegister + endpointBufferOffset;
        void *endpointDataFirst = ((char *)_sharedBuffer) + position;
        void *endpointDataSecond =
            ((char *)_sharedBuffer) + endpointBufferOffset;
        auto firstSize = min(frameChunkSize, endpointBufferSize - positionRegister);
        auto secondSize = frameChunkSize - firstSize;

        if (endpoint.type == EndpointType::Playback) {
            demux(
                endpointDataFirst, firstSize,
                endpointDataSecond, secondSize,
                asioBuffers.data(), ntargets, activeChannelCount,
                asioBufferSize, _bufferConfig.sampleSize,
                _bufferConfig.floatSamples);
        } else {
            mux(
                endpointDataFirst, firstSize,
                endpointDataSecond, secondSize,
                asioBuffers.data(), ntargets, activeChannelCount,
                asioBufferSize, _bufferConfig.sampleSize,
                _bufferConfig.floatSamples);
        }

        auto lateGeneration = _registers[i].generation;

        if (!GENERATION_IS_ACTIVE(lateGeneration) ||
            (GENERATION_NUMBER(generation) !=
             GENERATION_NUMBER(lateGeneration))) {
            // The current generation changed, the client is not the same as before and
            // our data might be partially incomplete.
            // Discard everything and output silence on ASIO side

            for (int ti = 0; ti < ntargets; ++ti) {
                if (asioBuffers[ti]) {
                    ZeroMemory(asioBuffers[ti], asioBufferSize);
                }
            }
        } else {
            // Check if we need to notify client given NotificationCount from KSRTAUDIO_BUFFER_PROPERTY_WITH_NOTIFICATION
            // If NotificationCount == 1, notify only when crossing end of ring buffer
            // If NotificationCount == 2, notify at the mid-point and end of the ring buffer
            // Other values are not supported.
            // Crossing detection:
            //  - Detecting crossing end of buffer is done when:
            //    - The previous position was in the second part of the buffer
            //    - The next position is in the first part of the buffer
            //  - Detecting crossing mid-point of the buffer is done when:
            //    - The previous position was in the first part of the buffer
            //    - The next position is in the second part of the buffer
            if ((notificationCount >= 1 &&
                 positionRegister >= endpointBufferSize / 2 &&
                 nextPositionRegister < endpointBufferSize / 2) ||
                (notificationCount >= 2 &&
                 nextPositionRegister >= endpointBufferSize / 2 &&
                 positionRegister < endpointBufferSize / 2)) {

                auto evt = _notificationHandles[i].handle;
                auto targetGeneration = _notificationHandles[i].generation;

                if (evt &&
                    (GENERATION_NUMBER(targetGeneration) ==
                     GENERATION_NUMBER(generation))) {

                    _registers[i].positionRegister = nextPositionRegister;

                    // Before the event: it makes Windows ask the driver how
                    // far the host is.
                    publishPosition(i, generation);

                    if (!SetEvent(evt)) {
                        LOG(ERROR) << "SetEvent error " << GetLastError();
                    }
                } else {
                    // The handle generation is old, so it is not valid anymore => reset ASIO buffers to silence
                    for (int ti = 0; ti < ntargets; ++ti) {
                        if (asioBuffers[ti]) {
                            ZeroMemory(asioBuffers[ti], asioBufferSize);
                        }
                    }
                }
            } else {
                // No notification needed, just update the position register
                _registers[i].positionRegister = nextPositionRegister;
                publishPosition(i, generation);
            }
        }
    }
}

// Tells the driver that one more period of the endpoint's stream has been
// taken. Called on every tick, so it only touches memory.
void SarClient::publishPosition(size_t index, ULONG generation)
{
    auto& stream = _streamPositions[index];

    if (!stream.presentationDelay) {
        return;
    }

    // The counter, not the running bit: a stream that was paused goes on.
    if (GENERATION_NUMBER(stream.generation) != GENERATION_NUMBER(generation)) {
        stream.frames = 0;
    }

    stream.generation = generation;
    stream.frames += _bufferConfig.periodFrameSize;

    LARGE_INTEGER now;

    QueryPerformanceCounter(&now);

    // The driver reads the record while this writes it, and takes only what
    // it finds between two equal, even sequence numbers.
    auto& position = _positions[index];
    ULONG sequence = position.sequence;

    position.sequence = sequence | 1;
    std::atomic_thread_fence(std::memory_order_seq_cst);
    position.generation = generation;
    position.frames = stream.frames;
    position.time = (ULONG64)now.QuadPart;
    std::atomic_thread_fence(std::memory_order_seq_cst);
    position.sequence = (sequence | 1) + 1;
}

bool SarClient::start()
{
    if (!openControlDevice()) {
        LOG(ERROR) << "Couldn't open control device";
        return false;
    }

    if (!setBufferLayout()) {
        LOG(ERROR) << "Couldn't set layout";
        stop();
        return false;
    }

    if (!createEndpoints()) {
        LOG(ERROR) << "Couldn't create endpoints";
        stop();
        return false;
    }

    if (_driverConfig.enableApplicationRouting && !enableRegistryFilter()) {
        LOG(ERROR) << "Couldn't enable registry filter";
    }

    _enginePeriodCheck.start(_device, _driverConfig.endpoints,
        minimumEnginePeriod(
            _bufferConfig.periodFrameSize, _bufferConfig.sampleRate));
    return true;
}

void SarClient::stop()
{
    _enginePeriodCheck.stop();

    if (_device != INVALID_HANDLE_VALUE) {
        _registersLock.lock();
        logLatePackets();
        CancelIoEx(_device, nullptr);
        CloseHandle(_device);

        _device = INVALID_HANDLE_VALUE;
        _registers = nullptr;
        _positions = nullptr;
        _sharedBuffer = nullptr;
        _sharedBufferSize = 0;

        for (auto& notificationHandle : _notificationHandles) {
            if (notificationHandle.handle) {
                CloseHandle(notificationHandle.handle);
                notificationHandle.handle = nullptr;
            }

            notificationHandle.generation = 0;
        }

        _registersLock.unlock();
    }

    if (_completionPort) {
        CloseHandle(_completionPort);
        _completionPort = nullptr;
    }
}

bool SarClient::openControlDevice()
{
    HDEVINFO devinfo;
    SP_DEVICE_INTERFACE_DATA interfaceData;
    PSP_DEVICE_INTERFACE_DETAIL_DATA interfaceDetail;
    DWORD requiredSize;

    interfaceData.cbSize = sizeof(SP_DEVICE_INTERFACE_DATA);
    devinfo = SetupDiGetClassDevs(
        &GUID_DEVINTERFACE_SYNCHRONOUSAUDIOROUTER, nullptr, nullptr,
        DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);

    if (devinfo == INVALID_HANDLE_VALUE) {
        return false;
    }

    if (!SetupDiEnumDeviceInterfaces(devinfo, NULL,
        &GUID_DEVINTERFACE_SYNCHRONOUSAUDIOROUTER, 0, &interfaceData)) {

        SetupDiDestroyDeviceInfoList(devinfo);
        return false;
    }

    SetLastError(0);
    SetupDiGetDeviceInterfaceDetail(
        devinfo, &interfaceData, nullptr, 0, &requiredSize, nullptr);

    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
        SetupDiDestroyDeviceInfoList(devinfo);
        return false;
    }

    interfaceDetail = (PSP_DEVICE_INTERFACE_DETAIL_DATA)malloc(requiredSize);
    interfaceDetail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA);

    if (!SetupDiGetDeviceInterfaceDetail(
        devinfo, &interfaceData, interfaceDetail,
        requiredSize, nullptr, nullptr)) {

        free(interfaceDetail);
        SetupDiDestroyDeviceInfoList(devinfo);
        return false;
    }

    SetupDiDestroyDeviceInfoList(devinfo);

    _device = CreateFile(interfaceDetail->DevicePath,
        GENERIC_ALL, 0, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL|FILE_FLAG_OVERLAPPED, nullptr);

    if (_device == INVALID_HANDLE_VALUE) {
        free(interfaceDetail);
        return false;
    }

    _completionPort = CreateIoCompletionPort(_device, nullptr, 0, 0);

    // updateNotificationHandles handles a request that completes at once
    // right where it made it. Without this mode Windows also queues a
    // completion packet for such a request, and collecting that packet later
    // would run the same responses a second time: the handles they carry
    // would be closed and then kept.
    if (_completionPort && !SetFileCompletionNotificationModes(
            _device, FILE_SKIP_COMPLETION_PORT_ON_SUCCESS)) {

        LOG(ERROR) << "SetFileCompletionNotificationModes failed: "
            << GetLastError();
        CloseHandle(_completionPort);
        _completionPort = nullptr;
    }

    if (!_completionPort) {
        CloseHandle(_device);
        _device = nullptr;
        free(interfaceDetail);
        return false;
    }

    _notificationHandles.clear();
    _notificationHandles.resize(_driverConfig.endpoints.size());
    free(interfaceDetail);
    return true;
}

bool SarClient::setBufferLayout()
{
    SarSetBufferLayoutRequest request = {};
    SarSetBufferLayoutResponse response = {};
    DWORD dummy;

    request.bufferSize = 1024 * 1024 * 16; // TODO: size based on endpoint config
    request.periodSizeBytes =
        _bufferConfig.periodFrameSize * _bufferConfig.sampleSize;
    request.sampleRate = _bufferConfig.sampleRate;
    request.sampleSize = _bufferConfig.sampleSize;

    if (_driverConfig.waveRtMinimumFrames >= 2) {
        request.minimumFrameCount = _driverConfig.waveRtMinimumFrames;
    }

    request.minimumEnginePeriod = minimumEnginePeriod(
        _bufferConfig.periodFrameSize, _bufferConfig.sampleRate);

    if (!DeviceIoControl(_device, SAR_SET_BUFFER_LAYOUT,
        (LPVOID)&request, sizeof(request), (LPVOID)&response, sizeof(response),
        &dummy, nullptr)) {

        return false;
    }

    _sharedBuffer = response.virtualAddress;
    // The part endpoints' audio lives in. The registers follow it in the
    // same view, and no endpoint's buffer may reach into them.
    _sharedBufferSize = response.registerBase;
    _registers = (SarEndpointRegisters *)
        ((char *)response.virtualAddress + response.registerBase);

    // A driver from before an upgrade, still loaded, has no position table.
    if (response.actualSize >=
        response.registerBase + 2 * (DWORD64)SAR_BUFFER_CELL_SIZE) {

        _positions = (SarStreamPosition *)
            ((char *)_registers + SAR_BUFFER_CELL_SIZE);
    } else {
        _positions = nullptr;
        LOG(WARNING) << "The driver is older than this version of SAR: "
            << "endpoints can't report their delay.";
    }

    return true;
}

// How long after the host takes a frame from the endpoint it is heard, in
// frames; zero if the endpoint isn't to report it.
DWORD SarClient::presentationDelay(const EndpointConfig& endpoint)
{
    if (!endpoint.extraDelayMs || endpoint.type != EndpointType::Playback ||
        !_positions) {
        return 0;
    }

    // What the host is given in one callback it plays in the same one, and
    // the first frame of that is heard outputLatency later. The position is
    // that of the end of the period, so the period counts as well.
    double delay = (double)_bufferConfig.periodFrameSize +
        max(_bufferConfig.outputLatency, 0) +
        endpoint.extraDelayMs * _bufferConfig.sampleRate / 1000.0;

    return (DWORD)min(delay, (double)SAR_MAX_PRESENTATION_DELAY);
}

void SarClient::logLatePackets()
{
    if (!_registers) {
        return;
    }

    for (size_t i = 0; i < _streamPositions.size(); ++i) {
        DWORD latePackets = _registers[i].latePackets;

        if (_streamPositions[i].presentationDelay && latePackets) {
            LOG(WARNING) << "Endpoint " << _driverConfig.endpoints[i].id
                << ": Windows wrote " << latePackets
                << " packets at the wrong time.";
        }
    }
}

bool SarClient::createEndpoints()
{
    int i = 0;
    DWORD dummy;

    _streamPositions.assign(_driverConfig.endpoints.size(), StreamPosition());

    for (auto& endpoint : _driverConfig.endpoints) {
        SarCreateEndpointRequest request = {};

        request.type = endpoint.type == EndpointType::Playback ?
            SAR_ENDPOINT_TYPE_PLAYBACK : SAR_ENDPOINT_TYPE_RECORDING;
        request.channelCount = endpoint.channelCount;
        request.index = i++;
        request.presentationDelay = presentationDelay(endpoint);
        _streamPositions[request.index].presentationDelay =
            request.presentationDelay;

        if (request.presentationDelay) {
            LOG(INFO) << "Endpoint " << endpoint.id << " reports a delay of "
                << request.presentationDelay << " frames ("
                << _bufferConfig.periodFrameSize << " period, "
                << _bufferConfig.outputLatency << " hardware, "
                << endpoint.extraDelayMs << " ms extra)";
        }

        // wcscpy_s would abort the host process on a value that doesn't fit.
        // A long name is only cut short; a long ID can't be, since two IDs
        // could then collide.
        auto id = UTF8ToWide(endpoint.id);

        if (id.size() > MAX_ENDPOINT_NAME_LENGTH) {
            LOG(ERROR) << "Endpoint ID " << endpoint.id << " is longer than "
                << MAX_ENDPOINT_NAME_LENGTH << " characters.";
            return false;
        }

        wcsncpy_s(request.name, endpoint.description.c_str(), _TRUNCATE);
        wcscpy_s(request.id, id.c_str());

        if (!DeviceIoControl(_device, SAR_CREATE_ENDPOINT,
            (LPVOID)&request, sizeof(request), nullptr, 0, &dummy, nullptr)) {

            LOG(ERROR) << "Endpoint creation for " << TCHARToUTF8(endpoint.description.c_str())
               << " failed.";
            return false;
        }
    }

    return true;
}

bool SarClient::enableRegistryFilter()
{
    DWORD dummy;

    return DeviceIoControl(_device, SAR_START_REGISTRY_FILTER,
        nullptr, 0, nullptr, 0, &dummy, nullptr) == TRUE;
}

void SarClient::updateNotificationHandles()
{
    bool startNewOperation = false;
    BOOL status;
    DWORD error;

    if (_handleQueueStarted) {
        DWORD bytes = 0;
        ULONG_PTR key = 0;
        LPOVERLAPPED overlapped = nullptr;

        if (GetQueuedCompletionStatus(
            _completionPort, &bytes, &key, &overlapped, 0)) {

            processNotificationHandleUpdates(
                bytes / sizeof(SarHandleQueueResponse));
            startNewOperation = true;
        } else if (overlapped) {
            // Ignore failed operations. Can happen due to tick/stop races.
            startNewOperation = true;
        }
    } else {
        _handleQueueStarted = true;
        startNewOperation = true;
    }

    if (!startNewOperation) {
        return;
    }

    ZeroMemory((LPOVERLAPPED)&_handleQueueCompletion, sizeof(OVERLAPPED));
    status = DeviceIoControl(
        _device, SAR_WAIT_HANDLE_QUEUE, nullptr, 0,
        _handleQueueCompletion.responses,
        sizeof(_handleQueueCompletion.responses),
        nullptr, &_handleQueueCompletion);
    error = GetLastError();

    // DeviceIoControl completed synchronously, so process the result.
    if (status) {
        processNotificationHandleUpdates(
            (int)(_handleQueueCompletion.InternalHigh /
                  sizeof(SarHandleQueueResponse)));
        _handleQueueStarted = false;
    }

    if (error != ERROR_IO_PENDING) {
        // Ignore failed operations. Can happen due to tick/stop races.
        _handleQueueStarted = false;
    }
}

void SarClient::processNotificationHandleUpdates(int updateCount)
{
    for (int i = 0; i < updateCount; ++i) {
        SarHandleQueueResponse *response = &_handleQueueCompletion.responses[i];
        DWORD endpointIndex = (DWORD)(response->associatedData >> 32);
        DWORD generation = (DWORD)(response->associatedData & 0xFFFFFFFF);

        if (_notificationHandles[endpointIndex].handle) {
            CloseHandle(_notificationHandles[endpointIndex].handle);
        }

        _notificationHandles[endpointIndex].generation = generation;
        _notificationHandles[endpointIndex].handle = response->handle;
    }
}

void SarClient::demux(
    void *muxBufferFirst, size_t firstSize,
    void *muxBufferSecond, size_t secondSize,
    void **targetBuffers, int ntargets, int nsources,
    size_t targetSize, int sampleSize, bool floatSamples)
{
    int i;
    size_t sourceStride = (size_t)(sampleSize * nsources);
    if (nsources > ntargets)
        nsources = ntargets;

    // TODO: gotta go fast
    for (i = 0; i < nsources; ++i) {
        auto buf = ((char *)muxBufferFirst) + sampleSize * i;
        auto remaining = firstSize;

        if (!targetBuffers[i]) {
            continue;
        }

        for (size_t j = 0;
             j < targetSize && remaining >= sourceStride;
             j += sampleSize) {

            if (floatSamples) {
                floatFromInt32((char *)(targetBuffers[i]) + j, buf);
            } else {
                memcpy((char *)(targetBuffers[i]) + j, buf, sampleSize);
            }

            buf += sourceStride;
            remaining -= sourceStride;

            if (!remaining) {
                buf = ((char *)muxBufferSecond) + sampleSize * i;
                remaining = secondSize;
            }
        }
    }

    // Silence target channels not present in source
    for (; i < ntargets; i++) {
        if (targetBuffers[i]) {
            memset(targetBuffers[i], 0, targetSize);
        }
    }
}

// TODO: copypasta
void SarClient::mux(
    void *muxBufferFirst, size_t firstSize,
    void *muxBufferSecond, size_t secondSize,
    void **targetBuffers, int ntargets, int nsources,
    size_t targetSize, int sampleSize, bool floatSamples)
{
    size_t sourceStride = (size_t)(sampleSize * nsources);
    if (nsources > ntargets)
        nsources = ntargets;

    // TODO: gotta go fast
    // Channels in target not present in source are not used
    for (int i = 0; i < nsources; ++i) {
        auto buf = ((char *)muxBufferFirst) + sampleSize * i;
        auto remaining = firstSize;

        if (!targetBuffers[i]) {
            continue;
        }

        for (size_t j = 0;
             j < targetSize && remaining >= sourceStride;
             j += sampleSize) {

            if (floatSamples) {
                int32FromFloat(buf, (char *)(targetBuffers[i]) + j);
            } else {
                memcpy(buf, (char *)(targetBuffers[i]) + j, sampleSize);
            }

            buf += sourceStride;
            remaining -= sourceStride;

            if (!remaining) {
                buf = ((char *)muxBufferSecond) + sampleSize * i;
                remaining = secondSize;
            }
        }
    }
}

} // namespace Sar
