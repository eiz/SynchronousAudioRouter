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

#ifndef _SAR_TEST_INSTALL_H
#define _SAR_TEST_INSTALL_H

#include "common.h"

namespace SarTest {

// %APPDATA%\SynchronousAudioRouter\, the directory SarAsio reads its
// configuration from and writes its logs to. Created if missing.
std::wstring appDataDirectory();
std::wstring configurationPath();
std::wstring loggingPath();

// Writes a SarAsio default.json describing the layout, with the given ASIO
// driver CLSID as the physical interface. Application routing (no rules, so
// only the redirection of the audio device enumerator) is off unless asked.
bool writeDriverConfig(
    const EndpointLayout& layout, const std::wstring& driverClsid,
    int waveRtMinimumFrames, const std::wstring& path,
    bool applicationRouting = false);

// Software device node for the SAR driver, matching the INF's hardware ID.
bool deviceNodeExists();
// Device instance ID of the present SAR device node; empty if there is none.
std::wstring sarDeviceInstanceId();
bool createDeviceNode();
bool removeDeviceNode();

// Unregisters the device interfaces of SAR endpoints that no host has
// published at the moment. Windows keeps a device's interfaces registered
// for good, and its endpoint builder goes through all of them every time one
// is removed. An endpoint that is published again afterwards is a new one to
// Windows: this is for test machines.
//
// Only those whose path contains `id`; an empty one means all. Returns how
// many were unregistered, and in `left` how many could not be; -1 without a
// SAR device. Requires an elevated process.
int forgetUnusedInterfaces(const std::wstring& id, int *left);

// Installs (or updates) the driver package for the device node from an INF.
// Requires an elevated 64-bit process on 64-bit Windows.
bool installDriverPackage(const std::wstring& infPath, bool *rebootRequired);

// Calls DllRegisterServer / DllUnregisterServer in the given DLL.
bool registerComServer(const std::wstring& dllPath, bool unregister);

} // namespace SarTest
#endif // _SAR_TEST_INSTALL_H
