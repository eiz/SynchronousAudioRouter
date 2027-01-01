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

#include "install.h"

#include <setupapi.h>
#include <cfgmgr32.h>
#include <newdev.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <set>

namespace SarTest {

// These must match SynchronousAudioRouter.inf and
// SarInstallerActions/devnode.cpp.
static const wchar_t kHardwareId[] = L"SW\\{0BCFFA5C-E754-48CF-A783-A64C0DC0BB2C}";
static const wchar_t kClassName[] = L"MEDIA";
static const GUID kMediaClassGuid =
    { 0x4d36e96c, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 } };

std::wstring appDataDirectory()
{
    wchar_t path[MAX_PATH] = {};

    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, path))) {
        return std::wstring();
    }

    PathAppendW(path, L"SynchronousAudioRouter");
    CreateDirectoryW(path, nullptr);
    return std::wstring(path) + L"\\";
}

std::wstring configurationPath()
{
    return appDataDirectory() + L"default.json";
}

std::wstring loggingPath()
{
    std::wstring path = appDataDirectory() + L"logs\\";

    CreateDirectoryW(path.c_str(), nullptr);
    return path;
}

bool writeDriverConfig(
    const EndpointLayout& layout, const std::wstring& driverClsid,
    int waveRtMinimumFrames, const std::wstring& path,
    bool applicationRouting)
{
    std::vector<std::string> endpoints;

    for (int pair = 0; pair < layout.pairs; ++pair) {
        JsonObject playback, recording;

        playback.setString("id", layout.playbackId(pair))
            .setString("description", narrow(layout.playbackName(pair)))
            .setString("type", "playback")
            .setInt("channelCount", layout.channels);
        recording.setString("id", layout.recordingId(pair))
            .setString("description", narrow(layout.recordingName(pair)))
            .setString("type", "recording")
            .setInt("channelCount", layout.channels);
        endpoints.push_back(playback.str());
        endpoints.push_back(recording.str());
    }

    JsonObject root;

    root.setString("driverClsid", narrow(driverClsid))
        .setBool("enableApplicationRouting", applicationRouting)
        .setInt("waveRtMinimumFrames", waveRtMinimumFrames)
        .setRaw("endpoints", jsonArray(endpoints))
        .setRaw("applications", "[]");

    return writeTextFile(path, root.str() + "\n");
}

static bool hasSarHardwareId(HDEVINFO set, SP_DEVINFO_DATA *data)
{
    DWORD type = 0, size = 0;

    SetLastError(0);
    SetupDiGetDeviceRegistryPropertyW(
        set, data, SPDRP_HARDWAREID, &type, nullptr, 0, &size);

    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || size == 0) {
        return false;
    }

    std::vector<wchar_t> buffer(size / sizeof(wchar_t) + 2, L'\0');

    if (!SetupDiGetDeviceRegistryPropertyW(
        set, data, SPDRP_HARDWAREID, &type,
        (BYTE *)buffer.data(), size, nullptr)) {
        return false;
    }

    for (const wchar_t *p = buffer.data(); *p; p += wcslen(p) + 1) {
        if (_wcsicmp(p, kHardwareId) == 0) {
            return true;
        }
    }

    return false;
}

// Enumerates the MEDIA class and returns how many SAR device nodes exist,
// removing them when `remove` is set.
static int visitSarDeviceNodes(bool remove)
{
    HDEVINFO set = SetupDiGetClassDevsW(&kMediaClassGuid, nullptr, nullptr, 0);

    if (set == INVALID_HANDLE_VALUE) {
        logf("SetupDiGetClassDevs failed: %s", lastErrorText(GetLastError()).c_str());
        return -1;
    }

    int found = 0;
    SP_DEVINFO_DATA data = {};

    data.cbSize = sizeof(data);

    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &data); ++i) {
        if (!hasSarHardwareId(set, &data)) {
            continue;
        }

        found++;

        if (remove) {
            BOOL needReboot = FALSE;

            if (!DiUninstallDevice(nullptr, set, &data, 0, &needReboot)) {
                logf("DiUninstallDevice failed: %s", lastErrorText(GetLastError()).c_str());
            } else {
                logf("Removed SAR device node%s", needReboot ? " (reboot required)" : "");
            }
        }
    }

    SetupDiDestroyDeviceInfoList(set);
    return found;
}

std::wstring sarDeviceInstanceId()
{
    HDEVINFO set = SetupDiGetClassDevsW(&kMediaClassGuid, nullptr, nullptr, DIGCF_PRESENT);
    std::wstring result;

    if (set == INVALID_HANDLE_VALUE) {
        return result;
    }

    SP_DEVINFO_DATA data = {};

    data.cbSize = sizeof(data);

    for (DWORD i = 0; result.empty() && SetupDiEnumDeviceInfo(set, i, &data); ++i) {
        wchar_t id[MAX_DEVICE_ID_LEN] = {};

        if (hasSarHardwareId(set, &data) &&
            SetupDiGetDeviceInstanceIdW(set, &data, id, MAX_DEVICE_ID_LEN, nullptr)) {
            result = id;
        }
    }

    SetupDiDestroyDeviceInfoList(set);
    return result;
}

// The interfaces of one class that a device has registered, all of them or
// only the enabled ones.
static std::set<std::wstring> deviceInterfaces(
    const GUID& category, const std::wstring& instanceId, ULONG flags)
{
    std::set<std::wstring> result;
    std::vector<wchar_t> buffer;
    CONFIGRET status;

    do {
        ULONG length = 0;

        status = CM_Get_Device_Interface_List_SizeW(&length, (LPGUID)&category,
            (DEVINSTID_W)instanceId.c_str(), flags);

        if (status != CR_SUCCESS) {
            break;
        }

        buffer.assign(length + 1, L'\0');
        status = CM_Get_Device_Interface_ListW((LPGUID)&category,
            (DEVINSTID_W)instanceId.c_str(), buffer.data(), length, flags);
    } while (status == CR_BUFFER_SMALL);

    if (status != CR_SUCCESS) {
        logf("Couldn't list the SAR device's interfaces: CONFIGRET %lu", status);
        return result;
    }

    for (const wchar_t *p = buffer.data(); *p; p += wcslen(p) + 1) {
        result.insert(p);
    }

    return result;
}

int forgetUnusedInterfaces(const std::wstring& id, int *left)
{
    // KSCATEGORY_AUDIO, _REALTIME, _RENDER, _CAPTURE and _TOPOLOGY: the
    // classes the driver registers its filters in.
    static const GUID categories[] = {
        { 0x6994ad04, 0x93ef, 0x11d0, { 0xa3, 0xcc, 0x00, 0xa0, 0xc9, 0x22, 0x31, 0x96 } },
        { 0xeb115ffc, 0x10c8, 0x4964, { 0x83, 0x1d, 0x6d, 0xcb, 0x02, 0xe6, 0xf2, 0x3f } },
        { 0x65e8773e, 0x8f56, 0x11d0, { 0xa3, 0xb9, 0x00, 0xa0, 0xc9, 0x22, 0x31, 0x96 } },
        { 0x65e8773d, 0x8f56, 0x11d0, { 0xa3, 0xb9, 0x00, 0xa0, 0xc9, 0x22, 0x31, 0x96 } },
        { 0xdda54a40, 0x1e4c, 0x11d1, { 0xa0, 0x50, 0x40, 0x57, 0x05, 0xc1, 0x00, 0x00 } },
    };
    std::wstring instanceId = sarDeviceInstanceId();
    int removed = 0;

    *left = 0;

    if (instanceId.empty()) {
        logf("No SAR device is present");
        return -1;
    }

    for (const auto& category : categories) {
        auto enabled = deviceInterfaces(
            category, instanceId, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);

        for (const auto& path : deviceInterfaces(
                category, instanceId, CM_GET_DEVICE_INTERFACE_LIST_ALL_DEVICES)) {
            if (enabled.count(path) || !StrStrIW(path.c_str(), id.c_str())) {
                continue;
            }

            CONFIGRET status = CM_Unregister_Device_InterfaceW(path.c_str(), 0);

            if (status == CR_SUCCESS) {
                removed++;
            } else if ((*left)++ == 0) {
                logf("Couldn't unregister %s: CONFIGRET %lu", narrow(path).c_str(), status);
            }
        }
    }

    return removed;
}

bool deviceNodeExists()
{
    return visitSarDeviceNodes(false) > 0;
}

bool removeDeviceNode()
{
    return visitSarDeviceNodes(true) >= 0;
}

bool createDeviceNode()
{
    HDEVINFO set = SetupDiCreateDeviceInfoList(&kMediaClassGuid, nullptr);

    if (set == INVALID_HANDLE_VALUE) {
        logf("SetupDiCreateDeviceInfoList failed: %s", lastErrorText(GetLastError()).c_str());
        return false;
    }

    SP_DEVINFO_DATA data = {};
    bool ok = false;

    data.cbSize = sizeof(data);

    // REG_MULTI_SZ: the ID plus a second terminator.
    std::vector<wchar_t> hardwareIds(kHardwareId, kHardwareId + wcslen(kHardwareId) + 1);
    hardwareIds.push_back(L'\0');

    if (!SetupDiCreateDeviceInfoW(
        set, kClassName, &kMediaClassGuid, nullptr, nullptr,
        DICD_GENERATE_ID, &data)) {
        logf("SetupDiCreateDeviceInfo failed: %s", lastErrorText(GetLastError()).c_str());
    } else if (!SetupDiSetDeviceRegistryPropertyW(
        set, &data, SPDRP_HARDWAREID, (const BYTE *)hardwareIds.data(),
        (DWORD)(hardwareIds.size() * sizeof(wchar_t)))) {
        logf("SetupDiSetDeviceRegistryProperty failed: %s", lastErrorText(GetLastError()).c_str());
    } else if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &data)) {
        logf("DIF_REGISTERDEVICE failed: %s", lastErrorText(GetLastError()).c_str());
    } else {
        logf("Created SAR device node");
        ok = true;
    }

    SetupDiDestroyDeviceInfoList(set);
    return ok;
}

bool installDriverPackage(const std::wstring& infPath, bool *rebootRequired)
{
    wchar_t fullPath[MAX_PATH] = {};
    BOOL reboot = FALSE;

    if (!GetFullPathNameW(infPath.c_str(), MAX_PATH, fullPath, nullptr)) {
        logf("Bad INF path: %s", narrow(infPath).c_str());
        return false;
    }

    if (GetFileAttributesW(fullPath) == INVALID_FILE_ATTRIBUTES) {
        logf("INF not found: %s", narrow(fullPath).c_str());
        return false;
    }

    logf("Installing driver package %s", narrow(fullPath).c_str());

    if (!UpdateDriverForPlugAndPlayDevicesW(
        nullptr, kHardwareId, fullPath,
        INSTALLFLAG_FORCE | INSTALLFLAG_NONINTERACTIVE, &reboot)) {
        DWORD error = GetLastError();

        if (error == ERROR_IN_WOW64) {
            logf("Driver installation must run from a 64-bit SarTest on 64-bit Windows");
        } else {
            logf("UpdateDriverForPlugAndPlayDevices failed: %s", lastErrorText(error).c_str());
        }

        return false;
    }

    if (rebootRequired) {
        *rebootRequired = reboot != FALSE;
    }

    logf("Driver package installed%s", reboot ? " (reboot required)" : "");
    return true;
}

bool registerComServer(const std::wstring& dllPath, bool unregister)
{
    typedef HRESULT (STDAPICALLTYPE *RegisterFn)();

    HMODULE module = LoadLibraryW(dllPath.c_str());

    if (!module) {
        logf("LoadLibrary(%s) failed: %s", narrow(dllPath).c_str(),
            lastErrorText(GetLastError()).c_str());
        return false;
    }

    const char *name = unregister ? "DllUnregisterServer" : "DllRegisterServer";
    RegisterFn fn = (RegisterFn)GetProcAddress(module, name);
    bool ok = false;

    if (!fn) {
        logf("%s does not export %s", narrow(dllPath).c_str(), name);
    } else {
        HRESULT hr = fn();

        if (FAILED(hr)) {
            logf("%s in %s failed: %s", name, narrow(dllPath).c_str(),
                hresultText(hr).c_str());
        } else {
            logf("%s: %s", name, narrow(dllPath).c_str());
            ok = true;
        }
    }

    FreeLibrary(module);
    return ok;
}

} // namespace SarTest
