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

#ifndef _SAR_TEST_SETTLED_H
#define _SAR_TEST_SETTLED_H

#include "common.h"

namespace SarTest {

struct SettledResult
{
    // An endpoint pair could be published at all.
    bool published = false;
    // It showed up in time, and went again in time.
    bool settled = false;
    double shownMs = 0.0;
};

// Waits until Windows has worked off every endpoint change made so far. Its
// endpoint builder takes them one at a time and in order, so a pair that has
// never existed before shows up when it is done with all of them and not
// before. (One that Windows remembers does not do: going through an earlier
// change, the builder looks at every endpoint it knows, and finds that one
// present.) How busy the builder looks says less: it can wait for something
// for seconds with most of its work still to come.
//
// The pair is unregistered afterwards, where the process may do that.
SettledResult waitUntilSettled(int timeoutSeconds);

// The settled command.
int cmdSettled(const Args& args);

} // namespace SarTest
#endif // _SAR_TEST_SETTLED_H
