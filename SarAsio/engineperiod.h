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

#ifndef _SAR_ASIO_ENGINEPERIOD_H
#define _SAR_ASIO_ENGINEPERIOD_H

#include "config.h"

namespace Sar {

// The shortest period, in frames, that Windows' audio engine may use on SAR's
// endpoints when the host's ASIO buffers have `asioFrames`.
//
// The engine has an endpoint's buffer hold two of its periods, and writes one
// while the host takes the other. The host takes a whole ASIO buffer at a
// time. Unless two of those fit in an engine period, it can need audio the
// engine has only just been told to write, and there are glitches. So the
// minimum is two ASIO buffers.
//
// The engine uses 10 ms unless the minimum is longer. ASIO buffers of 10 ms or
// more need no second one: the engine's period is then one buffer, and the two
// sides take turns exactly. With very small ones the minimum is 2 ms. Less has
// the engine run so often that it loses audio itself.
int minimumEnginePeriod(int asioFrames, int sampleRate);

// The longest ASIO buffer SAR can work with, in frames. It is the engine's
// longest period, 100 ms: with one frame more, Windows 10 22H2 and Windows 11
// 25H2 fail every call on the endpoint with AUDCLNT_E_INVALID_DEVICE_PERIOD.
int longestAsioBuffer(int sampleRate);

// Sees to it that Windows uses the minimum the driver was given.
//
// Windows finds out an endpoint's periods when it first sees the endpoint, and
// from then on goes by that, also after the host has come back with another
// buffer size. So once an endpoint is active, this asks Windows for its
// minimum, and if that is not the one it should be, has the driver tell Windows
// to look again. That invalidates the streams open on the endpoint, so it must
// not be done without need.
class EnginePeriodCheck
{
public:
    ~EnginePeriodCheck() { stop(); }

    // `device` is the control device and has to stay open until stop().
    void start(
        HANDLE device, const std::vector<EndpointConfig>& endpoints,
        int minimumFrames);
    // Returns without waiting for Windows to answer.
    void stop();

private:
    struct State;

    static DWORD WINAPI threadMain(LPVOID param);

    std::shared_ptr<State> _state;
};

} // namespace Sar

#endif // _SAR_ASIO_ENGINEPERIOD_H
