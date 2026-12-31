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

#ifndef _SAR_TEST_LATENCY_H
#define _SAR_TEST_LATENCY_H

#include "asiohost.h"
#include "common.h"

namespace SarTest {

struct DelayOptions
{
    // Milliseconds added to the delay the endpoints report; negative: they
    // report none. A host is started for each in turn, with the same
    // endpoints.
    std::vector<int> delaysMs;
    int clicks = 8;         // per stream, a quarter of a second apart
    int starts = 0;         // short streams started after the long ones
    bool allModes = true;   // shared and exclusive, by event and by timer
    int minimumFrames = 0;  // waveRtMinimumFrames
    int hogMs = 0;          // keep Windows' audio thread from running, once a second
    bool series = false;    // put every click's delay in the results
    // How far a stream may be out. Without a delay Windows is less exact: the
    // typical one may be 10 ms more, and a single one 20.
    double toleranceMs = 5.0;
    long long maxGlitches = -1;     // per stream; -1: report only
};

// Plays clicks through the first playback endpoint and compares when the
// stream's IAudioClock says each is heard with when the ASIO host got it.
// Returns JSON.
std::string runDelay(const AsioHostOptions& options, const DelayOptions& delay, bool *passed);

// Runs a host while something else plays a video that flashes white and beeps
// at once, and records when each beep reaches the host and when each flash is
// on the screen. Returns JSON; empty if the host did not start.
std::string runAvSync(const AsioHostOptions& options, double durationSeconds);

} // namespace SarTest
#endif // _SAR_TEST_LATENCY_H
