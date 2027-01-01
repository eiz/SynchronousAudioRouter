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

#ifndef _SAR_ASIO_SARCLIENT_H
#define _SAR_ASIO_SARCLIENT_H

#include "config.h"
#include "engineperiod.h"
#include "sar.h"

namespace Sar {

struct BufferConfig
{
    int periodFrameSize;
    int sampleRate;
    int sampleSize;
    // The host's ASIO buffers hold 32-bit float samples. The endpoints'
    // buffers are integer PCM either way.
    bool floatSamples = false;
    // Frames from an ASIO callback to when what the host wrote in it is
    // heard, as the hardware interface reports it.
    int outputLatency = 0;

    std::array<std::vector<std::vector<void *>>, 2> asioBuffers;
};

struct SarClient: public std::enable_shared_from_this<SarClient>
{
    SarClient(
        const DriverConfig& driverConfig,
        const BufferConfig& bufferConfig);
    void tick(long bufferIndex);
    bool start();
    void stop();

private:
    struct NotificationHandle
    {
        NotificationHandle(): generation(0), handle(nullptr) {}
        ~NotificationHandle()
        {
            if (handle) {
                CloseHandle(handle);
            }
        }

        ULONG generation;
        HANDLE handle;
    };

    // For an endpoint that reports its delay.
    struct StreamPosition
    {
        DWORD presentationDelay = 0; // Zero: it doesn't.
        ULONG generation = 0;
        ULONG64 frames = 0;
    };

    struct HandleQueueCompletion: OVERLAPPED
    {
        SarHandleQueueResponse responses[32];
    };

    bool openControlDevice();
    bool setBufferLayout();
    bool createEndpoints();
    bool enableRegistryFilter();
    DWORD presentationDelay(const EndpointConfig& endpoint);
    void publishPosition(size_t index, ULONG generation);
    void logLatePackets();
    void updateNotificationHandles();
    void processNotificationHandleUpdates(int updateCount);

    void demux(
        void *muxBufferFirst, size_t firstSize,
        void *muxBufferSecond, size_t secondSize,
        void **targetBuffers, int ntargets, int nsources,
        size_t targetSize, int sampleSize, bool floatSamples);
    void mux(
        void *muxBufferFirst, size_t firstSize,
        void *muxBufferSecond, size_t secondSize,
        void **targetBuffers, int ntargets, int nsources,
        size_t targetSize, int sampleSize, bool floatSamples);

    DriverConfig _driverConfig;
    BufferConfig _bufferConfig;
    std::vector<NotificationHandle> _notificationHandles;
    std::vector<StreamPosition> _streamPositions;
    HANDLE _device;
    HANDLE _completionPort;
    void *_sharedBuffer;
    DWORD _sharedBufferSize;
    volatile SarEndpointRegisters *_registers;
    volatile SarStreamPosition *_positions = nullptr;
    HandleQueueCompletion _handleQueueCompletion;
    bool _handleQueueStarted;
    std::mutex _registersLock;
    EnginePeriodCheck _enginePeriodCheck;
};

} // namespace Sar

#endif // _SAR_ASIO_SARCLIENT_H
