#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include "json.hpp"

struct mg_context;
struct mg_connection;

namespace pan::nmos
{
    class NmosNode;

    /** IS-08 v1.0 channel mapping api. The api itself owns no routing state:
    *   inputs, outputs and the active map are read from the application
    *   through callbacks every time, so a change made elsewhere (web ui,
    *   config) shows up here without further ado. What lives here is the
    *   protocol: validation against the capabilities, immediate and scheduled
    *   activations, the lock on outputs with a pending activation.
    **/
    class ChannelMappingApi
    {
        public:
            struct Callbacks
            {
                //the /io view: {"inputs": {id: {properties, parent, channels, caps}},
                //               "outputs": {id: {properties, source_id, channels, caps}}}
                std::function<nlohmann::json()> getIo;
                //{outputId: {"0": {"input": id|null, "channel_index": n|null}, ...}}
                std::function<nlohmann::json()> getMap;
                //apply a validated subset of the map; returns an error text, empty = done
                std::function<std::string(const nlohmann::json&)> applyMap;

                explicit operator bool() const { return getIo && getMap && applyMap; }
            };

            ChannelMappingApi(NmosNode& node, Callbacks callbacks);
            ~ChannelMappingApi();
            void Register(mg_context* pServer);

        private:
            struct Pending
            {
                nlohmann::json jsActivation;    //mode, requested_time, activation_time
                nlohmann::json jsAction;
                std::chrono::system_clock::time_point tpDue;
            };

            int Handle(mg_connection* pConn);
            void HandleActivationPost(mg_connection* pConn);
            //empty = acceptable. checks ids, channel ranges and the routing constraints
            std::string Validate(const nlohmann::json& jsAction, const nlohmann::json& jsIo) const;
            std::string Apply(const nlohmann::json& jsAction, const nlohmann::json& jsActivation);
            void SchedulerLoop();
            std::string NextId();

            NmosNode& m_node;
            Callbacks m_callbacks;

            std::mutex m_mutex;                     //pending list + last activation
            std::condition_variable m_cv;
            std::map<std::string, Pending> m_mapPending;
            nlohmann::json m_jsLastActivation;
            uint64_t m_nCounter = 0;
            bool m_bRun = true;
            std::mutex m_applyMutex;                //one activation at a time
            std::thread m_thread;
    };
}
