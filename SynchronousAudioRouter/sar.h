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

#ifndef _SAR_H
#define _SAR_H

#ifdef __cplusplus
extern "C" {
#endif

// The interface between SAR's user-mode software and its kernel driver: the
// control requests and their structures, and the layout of the register
// table. The driver has its own definitions of the same things, in
// driver/crates/sar-core (see driver/docs/history/behavior.md, appendix A);
// the two have to agree.
#include <windows.h>

#pragma warning(push)
#pragma warning(disable:4200)

// {C16E8D6C-C4CC-4C76-B11C-79B8414EA968}
DEFINE_GUID(GUID_DEVINTERFACE_SYNCHRONOUSAUDIOROUTER,
    0xc16e8d6c, 0xc4cc, 0x4c76, 0xb1, 0x1c, 0x79, 0xb8, 0x41, 0x4e, 0xa9, 0x68);

#define MAX_ENDPOINT_NAME_LENGTH 63

#define SAR_ENDPOINT_TYPE_RECORDING 1
#define SAR_ENDPOINT_TYPE_PLAYBACK 2

// SAR control interface ioctls
#define SAR_SET_BUFFER_LAYOUT CTL_CODE( \
    FILE_DEVICE_UNKNOWN, 1, METHOD_NEITHER, FILE_READ_DATA | FILE_WRITE_DATA)
#define SAR_CREATE_ENDPOINT CTL_CODE( \
    FILE_DEVICE_UNKNOWN, 2, METHOD_NEITHER, FILE_READ_DATA | FILE_WRITE_DATA)
#define SAR_WAIT_HANDLE_QUEUE CTL_CODE( \
    FILE_DEVICE_UNKNOWN, 3, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
#define SAR_START_REGISTRY_FILTER CTL_CODE( \
    FILE_DEVICE_UNKNOWN, 4, METHOD_NEITHER, FILE_READ_DATA | FILE_WRITE_DATA)
// 5 was SAR_SEND_FORMAT_CHANGE_EVENT, removed with pre-Windows 10 support.

// Has Windows discover an endpoint's formats and periods again. The input is
// the endpoint's index, a DWORD. Windows invalidates the streams open on the
// endpoint, and takes no notice if the endpoint isn't active yet.
#define SAR_REFRESH_ENDPOINT CTL_CODE( \
    FILE_DEVICE_UNKNOWN, 6, METHOD_NEITHER, FILE_READ_DATA | FILE_WRITE_DATA)

// SarNdis ioctls
#define SARNDIS_IOCTL_CODE(i) CTL_CODE( \
    FILE_DEVICE_PHYSICAL_NETCARD, i, METHOD_NEITHER, \
    FILE_READ_DATA | FILE_WRITE_DATA)
#define SARNDIS_ENUMERATE SARNDIS_IOCTL_CODE(1)
#define SARNDIS_ENABLE SARNDIS_IOCTL_CODE(2)
#define SARNDIS_SYNC SARNDIS_IOCTL_CODE(3)

#define SAR_MAX_BUFFER_SIZE 1024 * 1024 * 128
#define SAR_MIN_SAMPLE_SIZE 1
#define SAR_MAX_SAMPLE_SIZE 4
#define SAR_MIN_SAMPLE_RATE 8000
#define SAR_MAX_SAMPLE_RATE 192000
#define SAR_MAX_CHANNEL_COUNT 32
#define SAR_BUFFER_CELL_SIZE 65536
#define SAR_MAX_ENDPOINT_COUNT \
    (SAR_BUFFER_CELL_SIZE / sizeof(SarEndpointRegisters))
// The longest presentationDelay: ten seconds at the highest sample rate.
#define SAR_MAX_PRESENTATION_DELAY (10 * SAR_MAX_SAMPLE_RATE)

typedef struct SarCreateEndpointRequest
{
    DWORD type;
    DWORD index;
    DWORD channelCount;
    WCHAR id[MAX_ENDPOINT_NAME_LENGTH+1];
    WCHAR name[MAX_ENDPOINT_NAME_LENGTH+1];
    // Playback endpoints only: frames from when the host takes audio to when
    // it is heard. If it isn't zero, Windows is told, and the host has to
    // publish its position in a SarStreamPosition.
    DWORD presentationDelay;
} SarCreateEndpointRequest;

typedef struct SarSetBufferLayoutRequest
{
    DWORD bufferSize;
    DWORD periodSizeBytes;
    DWORD sampleRate;
    DWORD sampleSize;
    DWORD minimumFrameCount;
    // Frames in the shortest period Windows' audio engine may use on the
    // endpoints, 100 ms at most, which is as long as it can be; 0 to leave it
    // at Windows' 10 ms. Longer than that, it is the period the engine uses.
    // Windows keeps the one it found when it first saw an endpoint: see
    // SAR_REFRESH_ENDPOINT.
    DWORD minimumEnginePeriod;
} SarSetBufferLayoutRequest;

// The section is the audio area, then at registerBase one cell with the
// SarEndpointRegisters of every endpoint, by index, and then one cell with the
// SarStreamPosition of every endpoint. actualSize is all of it.
typedef struct SarSetBufferLayoutResponse
{
    PVOID64 virtualAddress;
    DWORD actualSize;
    DWORD registerBase;
} SarSetBufferLayoutResponse;

typedef struct SarHandleQueueResponse
{
    PVOID64 handle;
    ULONG64 associatedData;
} SarHandleQueueResponse;

#define GENERATION_IS_ACTIVE(gen) ((gen) & 1)
#define MAKE_GENERATION(gen, active) (((gen) << 1) | (active))
#define GENERATION_NUMBER(gen) ((gen) >> 1)

typedef struct SarEndpointRegisters
{
    ULONG generation;
    DWORD positionRegister;
    // Written by the driver: how many packets Windows has written at the wrong
    // time since the endpoint was created, too late or before there was room.
    // It changes on its own, without generation.
    DWORD latePackets;
    DWORD bufferOffset;
    DWORD bufferSize;
    DWORD notificationCount;
    DWORD activeChannelCount;
} SarEndpointRegisters;

// How far the host has got with the stream of an endpoint that has a
// presentationDelay. The driver answers Windows from it. Programs that play
// audio have the registers mapped, but not this, so none of them can change
// what Windows is told about another's stream.
//
// Only the host writes it, once a period: after it has advanced
// positionRegister, and before it sets the stream's event, which makes
// Windows ask. It makes sequence odd, writes the rest, and makes sequence the
// next even number. The driver takes only what it finds between two equal,
// even sequence numbers.
typedef struct SarStreamPosition
{
    ULONG sequence;
    // The stream's, as the host read it for this period. If it has another
    // GENERATION_NUMBER than the stream has now, the driver takes it that the
    // host has had nothing from the stream yet.
    ULONG generation;
    // Frames taken from the stream since it was opened. Stopping the stream
    // doesn't reset this, because the host can miss a stop and a start between
    // two periods. The driver subtracts what was taken before the last stop.
    ULONG64 frames;
    ULONG64 time; // The performance counter when they had been taken.
} SarStreamPosition;

typedef struct SarNdisEnumerateResponseItem
{
    ULONG32 nameOffset;
    ULONG32 nameLength;
} SarNdisEnumerateResponseItem;

typedef struct SarNdisEnumerateResponse
{
    ULONG itemCount;
    SarNdisEnumerateResponseItem items[0];
} SarNdisEnumerateResponse;

#pragma warning(pop)

#ifdef __cplusplus
} // extern "C"
#endif

#endif // _SAR_H