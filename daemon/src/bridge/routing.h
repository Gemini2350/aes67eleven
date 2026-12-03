#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>
#include "driver_iface.h"
#include "json.hpp"

/** How the "channel_map" of a stream entry in the config reads. One place for
*   the web ui actions, the taps and the IS-08 channel mapping api.
*
*   sender:   stream channel i <- device channel map[i]; null = unrouted (silence);
*             64..71 = a file player directly (player 1 left, right, player 2 ...)
*   receiver: stream channel i -> device channel map[i]; null = not routed,
*             an array = the channel lands on several device channels
*
*   Without a map the contiguous block channel_offset + channels applies.
**/
namespace aes67vsc::routing
{
    using json = nlohmann::json;

    constexpr uint32_t kUnrouted = 0xFFFFFFFFu;

    inline size_t BlockChannels(const json& jsEntry)
    {
        return size_t(std::clamp(jsEntry.value("channels", 8), 1, int(kMaxStreamChannels)));
    }

    inline bool HasMap(const json& jsEntry)
    {
        return jsEntry.contains("channel_map") && jsEntry["channel_map"].is_array() &&
               !jsEntry["channel_map"].empty();
    }

    inline uint32_t DeviceChannel(const json& jsCh)
    {
        if(!jsCh.is_number()) { return kUnrouted; }
        auto nCh = jsCh.get<long long>();
        return nCh < 0 ? kUnrouted : uint32_t(std::min<long long>(nCh, kChannels-1));
    }

    /** sender: one bus channel (device or player, or kUnrouted) per stream channel **/
    inline std::vector<uint32_t> SenderMap(const json& jsEntry, size_t nIndex)
    {
        std::vector<uint32_t> vMap;
        if(HasMap(jsEntry))
        {
            for(const auto& jsCh : jsEntry["channel_map"])
            {
                const bool bPlayer = jsCh.is_number() && jsCh.get<long long>() >= kChannels &&
                                     jsCh.get<long long>() < kBusChannels;
                vMap.push_back(bPlayer ? uint32_t(jsCh.get<long long>()) : DeviceChannel(jsCh));
            }
        }
        else
        {
            auto nOffset = size_t(std::max(0, jsEntry.value("channel_offset", int(nIndex)*8)));
            for(size_t nCh = 0; nCh < BlockChannels(jsEntry); nCh++)
            {
                vMap.push_back(uint32_t(std::min<size_t>(nOffset + nCh, kChannels-1)));
            }
        }
        if(vMap.size() > kMaxStreamChannels) { vMap.resize(kMaxStreamChannels); }
        return vMap;
    }

    /** receiver: the device channels each stream channel lands on **/
    inline std::vector<std::vector<uint32_t>> ReceiverMap(const json& jsEntry, size_t nIndex)
    {
        std::vector<std::vector<uint32_t>> vMap;
        if(HasMap(jsEntry))
        {
            for(const auto& jsCh : jsEntry["channel_map"])
            {
                std::vector<uint32_t> vTargets;
                if(jsCh.is_array())
                {
                    for(const auto& jsTarget : jsCh)
                    {
                        auto nCh = DeviceChannel(jsTarget);
                        if(nCh != kUnrouted) { vTargets.push_back(nCh); }
                    }
                }
                else if(auto nCh = DeviceChannel(jsCh); nCh != kUnrouted)
                {
                    vTargets.push_back(nCh);
                }
                vMap.push_back(std::move(vTargets));
            }
        }
        else
        {
            for(auto nCh : SenderMap(jsEntry, nIndex)) { vMap.push_back({nCh}); }
        }
        if(vMap.size() > kMaxStreamChannels) { vMap.resize(kMaxStreamChannels); }
        return vMap;
    }

    /** what feeds one channel of "AES67 In" **/
    struct RecordRoute
    {
        int nReceiver = -1;     //index into the receivers array, -1 = silence
        int nChannel = -1;      //stream channel of that receiver
    };
    using RecordMap = std::array<RecordRoute, kChannels>;

    /** the record side as one map: every device channel carries one receiver
    *   channel. Where the maps of two receivers overlap, the later receiver
    *   owns the channel (it is the one heard while it delivers audio). **/
    inline RecordMap BuildRecordMap(const json& jsReceivers)
    {
        RecordMap aMap;
        for(size_t n = 0; n < jsReceivers.size() && n < kMaxStreams; n++)
        {
            auto vMap = ReceiverMap(jsReceivers[n], n);
            for(size_t nCh = 0; nCh < vMap.size(); nCh++)
            {
                for(auto nTarget : vMap[nCh]) { aMap[nTarget] = {int(n), int(nCh)}; }
            }
        }
        return aMap;
    }

    /** config form of one receiver's part of a record map **/
    inline json ReceiverMapJson(const RecordMap& aMap, size_t nReceiver, size_t nChannels)
    {
        json js = json::array();
        for(size_t nCh = 0; nCh < nChannels; nCh++)
        {
            json jsTargets = json::array();
            for(size_t nDevice = 0; nDevice < kChannels; nDevice++)
            {
                if(aMap[nDevice].nReceiver == int(nReceiver) && aMap[nDevice].nChannel == int(nCh))
                {
                    jsTargets.push_back(nDevice);
                }
            }
            if(jsTargets.empty())           { js.push_back(nullptr); }
            else if(jsTargets.size() == 1)  { js.push_back(jsTargets[0]); }
            else                            { js.push_back(jsTargets); }
        }
        return js;
    }

    inline json SenderMapJson(const std::vector<uint32_t>& vMap)
    {
        json js = json::array();
        for(auto nCh : vMap)
        {
            if(nCh == kUnrouted) { js.push_back(nullptr); } else { js.push_back(nCh); }
        }
        return js;
    }

    /** short name of a bus channel, for labels: "Ch 3", "Player 1 L" **/
    inline std::string BusChannelLabel(uint32_t nCh)
    {
        if(nCh < kChannels) { return "Ch " + std::to_string(nCh + 1); }
        if(nCh < kBusChannels)
        {
            return "Player " + std::to_string((nCh - kChannels) / kPlayerChannels + 1) +
                   ((nCh - kChannels) % kPlayerChannels == 0 ? " L" : " R");
        }
        return "Unrouted";
    }

    /** IS-08 input/output id of a stream: derived from the persistent uid, so
    *   it never changes while the stream exists **/
    inline std::string StreamId(const std::string& sPrefix, const json& jsEntry, size_t nIndex)
    {
        std::string sUid;
        for(char c : jsEntry.value("uid", ""))
        {
            if(isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_') { sUid += c; }
        }
        if(sUid.empty()) { return sPrefix + "i" + std::to_string(nIndex + 1); }
        return sUid.rfind(sPrefix, 0) == 0 ? sUid : sPrefix + sUid;
    }
}
