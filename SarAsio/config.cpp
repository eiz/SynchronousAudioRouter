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
#include "config.h"
#include "utility.h"
#include "sar.h"

#include <fstream>

namespace Sar {

bool EndpointConfig::load(picojson::object& obj)
{
    auto poId = obj.find("id");
    auto poDescription = obj.find("description");
    auto poType = obj.find("type");
    auto poChannelCount = obj.find("channelCount");
    auto poAttachPhysical = obj.find("attachPhysical");
    auto poPhysicalChannelBase = obj.find("physicalChannelBase");
    auto poReportDelay = obj.find("reportDelay");
    auto poAddedDelayMs = obj.find("addedDelayMs");

    if (poId == obj.end() || poDescription == obj.end() ||
        poType == obj.end() || poChannelCount == obj.end()) {
        return false;
    }

    if (!poId->second.is<std::string>() ||
        !poDescription->second.is<std::string>() ||
        !poType->second.is<std::string>() ||
        !poChannelCount->second.is<double>()) {
        return false;
    }

    auto strType = poType->second.get<std::string>();

    if (strType == "recording") {
        type = EndpointType::Recording;
    } else {
        type = EndpointType::Playback;
    }

    // The file can be edited by hand or come from a build whose dialog took
    // any number. A count the driver can't create is brought into range
    // here, where nothing has been sized by it yet. The endpoint itself is
    // kept: leaving it out would also delete it, with its name, ID and any
    // application routed to it, the next time the control panel saves.
    auto count = poChannelCount->second.get<double>();

    if (!(count >= 1 && count <= SAR_MAX_CHANNEL_COUNT)) {
        double inRange = count > SAR_MAX_CHANNEL_COUNT ? SAR_MAX_CHANNEL_COUNT : 1;

        LOG(ERROR) << "Endpoint " << poId->second.get<std::string>()
            << " has a channel count of " << count << "; using " << inRange
            << ". It must be from 1 to " << SAR_MAX_CHANNEL_COUNT << ".";
        count = inRange;
    }

    id = poId->second.get<std::string>();
    description = UTF8ToWide(poDescription->second.get<std::string>());
    channelCount = (int)count;

    if (poAttachPhysical != obj.end() && poAttachPhysical->second.is<bool>()) {
        attachPhysical = poAttachPhysical->second.get<bool>();
    }

    if (poPhysicalChannelBase != obj.end() &&
        poPhysicalChannelBase->second.is<double>()) {

        physicalChannelBase = (int)poPhysicalChannelBase->second.get<double>();
    }

    if (poReportDelay != obj.end() && poReportDelay->second.is<bool>()) {
        reportDelay = poReportDelay->second.get<bool>();
    }

    if (poAddedDelayMs != obj.end() && poAddedDelayMs->second.is<double>()) {
        double delay = poAddedDelayMs->second.get<double>();

        // Also false for a value that isn't a number.
        if (delay > 0) {
            addedDelayMs = (int)min(delay, (double)kMaxAddedDelayMs);
        }
    }

    return true;
}

picojson::object EndpointConfig::save()
{
    picojson::object result;

    result.insert(std::make_pair("id", picojson::value(id)));
    result.insert(std::make_pair("description", picojson::value(TCHARToUTF8(description.c_str()))));
    result.insert(std::make_pair("type", picojson::value(
        type == EndpointType::Recording ? "recording" : "playback")));
    result.insert(std::make_pair("channelCount",
        picojson::value(double(channelCount))));

    if (attachPhysical) {
        result.insert(std::make_pair("attachPhysical",
            picojson::value(attachPhysical)));
        result.insert(std::make_pair("physicalChannelBase",
            picojson::value(double(physicalChannelBase))));
    }

    if (reportDelay) {
        result.insert(std::make_pair("reportDelay",
            picojson::value(reportDelay)));
    }

    // Kept when it isn't in use, so that turning it on again brings it back.
    if (addedDelayMs) {
        result.insert(std::make_pair("addedDelayMs",
            picojson::value(double(addedDelayMs))));
    }

    return result;
}

bool DefaultEndpointConfig::load(picojson::object& obj)
{
    auto poRole = obj.find("role");
    auto poType = obj.find("type");
    auto poId = obj.find("id");

    if (poRole == obj.end() || poType == obj.end() || poId == obj.end()) {
        return false;
    }

    if (!poRole->second.is<std::string>() ||
        !poType->second.is<std::string>() ||
        !poId->second.is<std::string>()) {

        return false;
    }

    auto roleStr = poRole->second.get<std::string>();
    auto typeStr = poType->second.get<std::string>();

    id = poId->second.get<std::string>();

    if (roleStr == "console") {
        role = ERole::eConsole;
    } else if (roleStr == "communications") {
        role = ERole::eCommunications;
    } else if (roleStr == "multimedia") {
        role = ERole::eMultimedia;
    } else {
        return false;
    }

    if (typeStr == "playback") {
        type = EDataFlow::eRender;
    } else if (typeStr == "recording") {
        type = EDataFlow::eCapture;
    } else {
        return false;
    }

    return true;
}

picojson::object DefaultEndpointConfig::save()
{
    picojson::object result;
    std::string roleStr;
    std::string typeStr;

    result.insert(std::make_pair("id", picojson::value(id)));

    switch (role) {
        case ERole::eConsole: roleStr = "console"; break;
        case ERole::eCommunications: roleStr = "communications"; break;
        case ERole::eMultimedia: roleStr = "multimedia"; break;
    }

    switch (type) {
        case EDataFlow::eRender: typeStr = "playback"; break;
        case EDataFlow::eCapture: typeStr = "recording"; break;
    }

    result.insert(std::make_pair("role", picojson::value(roleStr)));
    result.insert(std::make_pair("type", picojson::value(typeStr)));
    return result;
}

static std::wstring constantRegex(const std::wstring& path)
{
    static const std::wregex escape(L"[.^$|()\\[\\]{}*+?\\\\]");
    std::wostringstream os;

    os << "^"
       << std::regex_replace(path, escape, L"\\\\&",
              std::regex_constants::match_default |
              std::regex_constants::format_sed)
       << "$";
    return os.str();
}

bool ApplicationConfig::load(picojson::object& obj)
{
    auto poDescription = obj.find("description");
    auto poPath = obj.find("path");
    auto poRegexMatch = obj.find("regexMatch");
    auto poDefaults = obj.find("defaults");

    if (poDescription == obj.end() || poPath == obj.end()) {
        return false;
    }

    if (!poDescription->second.is<std::string>() ||
        !poPath->second.is<std::string>()) {

        return false;
    }

    if (poDefaults != obj.end() && poDefaults->second.is<picojson::array>()) {
        for (auto& item : poDefaults->second.get<picojson::array>()) {
            if (!item.is<picojson::object>()) {
                continue;
            }

            DefaultEndpointConfig defaultEndpoint;

            if (defaultEndpoint.load(item.get<picojson::object>())) {
                defaults.push_back(defaultEndpoint);
            }
        }
    }

    description = UTF8ToWide(poDescription->second.get<std::string>());

    if (poRegexMatch != obj.end() &&
        poRegexMatch->second.is<bool>()) {

        regexMatch = poRegexMatch->second.get<bool>();
    }

    try {
        path = UTF8ToWide(poPath->second.get<std::string>());

        // TODO: UTF-8 support on Windows is very sad. This might need ICU or
        // PCRE.
        pattern = std::wregex(regexMatch ? path : constantRegex(path),
            std::regex_constants::ECMAScript | std::regex_constants::icase);
    } catch (std::exception&) {
        // nom nom
    }

    return true;
}

picojson::object ApplicationConfig::save()
{
    picojson::object result;

    result.insert(std::make_pair("description", picojson::value(TCHARToUTF8(description.c_str()))));
    result.insert(std::make_pair("path", picojson::value(TCHARToUTF8(path.c_str()))));

    if (regexMatch) {
        result.insert(std::make_pair("regexMatch", picojson::value(true)));
    }

    if (defaults.size()) {
        picojson::array arr;

        for (auto& defaultEndpoint : defaults) {
            arr.push_back(picojson::value(defaultEndpoint.save()));
        }

        result.insert(std::make_pair("defaults", picojson::value(arr)));
    }

    return result;
}

void DriverConfig::load(picojson::object& obj)
{
    auto poDriverClsid = obj.find("driverClsid");
    auto poEndpoints = obj.find("endpoints");
    auto poApplications = obj.find("applications");
    auto poWaveRtMinimumFrames = obj.find("waveRtMinimumFrames");
    auto poEnableApplicationRouting = obj.find("enableApplicationRouting");

    if (poDriverClsid != obj.end() &&
        poDriverClsid->second.is<std::string>()) {

        driverClsid = poDriverClsid->second.get<std::string>();
    }

    if (poEndpoints != obj.end() && poEndpoints->second.is<picojson::array>()) {
        for (auto& item : poEndpoints->second.get<picojson::array>()) {
            if (!item.is<picojson::object>()) {
                continue;
            }

            EndpointConfig endpoint;

            if (endpoint.load(item.get<picojson::object>())) {
                endpoints.emplace_back(endpoint);
            }
        }
    }

    if (poApplications != obj.end() &&
        poApplications->second.is<picojson::array>()) {
        for (auto& item : poApplications->second.get<picojson::array>()) {
            if (!item.is<picojson::object>()) {
                continue;
            }

            ApplicationConfig application;

            if (application.load(item.get<picojson::object>())) {
                applications.emplace_back(application);
            }
        }
    }

    if (poWaveRtMinimumFrames != obj.end() &&
        poWaveRtMinimumFrames->second.is<double>()) {

        waveRtMinimumFrames = (int)poWaveRtMinimumFrames->second.get<double>();
    }

    if (poEnableApplicationRouting != obj.end() &&
        poEnableApplicationRouting->second.is<bool>()) {

        enableApplicationRouting =
            poEnableApplicationRouting->second.get<bool>();
    }
}

picojson::object DriverConfig::save()
{
    picojson::object result;

    result.insert(std::make_pair("driverClsid", picojson::value(driverClsid)));
    result.insert(std::make_pair("enableApplicationRouting",
        picojson::value(enableApplicationRouting)));

    if (waveRtMinimumFrames > 2) {
        result.insert(std::make_pair("waveRtMinimumFrames",
            picojson::value((double)waveRtMinimumFrames)));
    }

    if (endpoints.size()) {
        picojson::array arr;

        for (auto& endpoint : endpoints) {
            arr.emplace_back(endpoint.save());
        }

        result.insert(std::make_pair("endpoints", picojson::value(arr)));
    }

    if (applications.size()) {
        picojson::array arr;

        for (auto& application : applications) {
            arr.emplace_back(application.save());
        }

        result.insert(std::make_pair("applications", picojson::value(arr)));
    }

    return result;
}

bool DriverConfig::writeFile(const std::wstring& path)
{
    std::ofstream fp(path);

    if (fp.bad()) {
        return false;
    }

    picojson::value(save()).serialize(std::ostream_iterator<char>(fp), true);
    return true;
}

DriverConfig DriverConfig::fromFile(const std::wstring& path)
{
    std::ifstream fp(path);
    picojson::value json;
    DriverConfig result;

    if (fp.bad()) {
        return result;
    }

    fp >> json;

    if (json.is<picojson::object>()) {
        result.load(json.get<picojson::object>());
    }

    return result;
}

EndpointConfig *DriverConfig::findEndpoint(const std::string& id)
{
    for (auto& ep : endpoints) {
        if (ep.id == id) {
            return &ep;
        }
    }

    return nullptr;
}

} // namespace Sar
