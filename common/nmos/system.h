#pragma once
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include "json.hpp"

namespace pan::nmos
{
    /** IS-09 client: finds the network's System API by DNS-SD
    *   (_nmos-system._tcp), reads its global configuration resource and hands
    *   the values to whoever applies them - heartbeat interval of the
    *   registration, PTP domain, announce receipt timeout.
    *
    *   IS-09 asks for this once at start-up. A laptop changes networks without
    *   a restart, so this client keeps at it: it reads the resource again
    *   every half minute, looks for another System API when the one in use
    *   stops answering, and gives the values back when none is left - the
    *   node's own settings apply again then. Without one it keeps looking,
    *   every 20 seconds at the most.
    **/
    class SystemApi
    {
        public:
            struct Global
            {
                std::string sUrl;           //the api the values come from
                std::string sId;
                std::string sVersion;
                std::string sLabel;
                std::optional<int> nHeartbeatInterval;      //is04.heartbeat_interval, seconds
                std::optional<int> nPtpDomain;              //ptp.domain_number
                std::optional<int> nAnnounceReceiptTimeout; //ptp.announce_receipt_timeout, announce intervals
                nlohmann::json jsSyslog;                    //shown, not used: the node has no syslog output
                nlohmann::json jsSyslogV2;

                bool SameValues(const Global& other) const;
            };
            using Callback = std::function<void(const std::optional<Global>&)>;

            SystemApi() = default;
            ~SystemApi();

            void Run(bool bEnabled);
            void Stop();
            /** called from the client's thread whenever the values in force
            *   change, with nothing when they are given back **/
            void SetCallback(Callback onChange);
            /** off: nothing is asked, values in force are given back **/
            void SetEnabled(bool bEnabled);
            /** look again now (the network changed) **/
            void Refresh();
            /** for tests: read again every nRefreshMs instead of every half minute,
            *   look again after nSearchMs (doubling up to 20 seconds) when there is none **/
            void SetIntervals(int nRefreshMs, int nSearchMs) { m_nRefreshMs = nRefreshMs; m_nSearchMs = nSearchMs; }
            /** block until the first round is through, at most this long **/
            void WaitForFirstRound(int nMilliseconds);

            std::optional<Global> Current() const;
            nlohmann::json GetStatusJson() const;

            /** the global resource as IS-09 v1.0 defines it; values outside
            *   their range are left out. Nothing when it is not that resource **/
            static std::optional<Global> Parse(const nlohmann::json& jsGlobal);

        private:
            void Loop();
            bool Discover();
            void Remember(const Global& global);
            std::optional<Global> Fetch(const std::string& sUrl, int& nStatus);
            void Set(const std::optional<Global>& global, const std::string& sStatus, const std::string& sNote);
            bool Sleep(int nMilliseconds);      //false when woken

            std::thread m_thread;
            std::atomic<bool> m_bRun{false};
            std::atomic<bool> m_bEnabled{true};
            std::atomic<int> m_nRefreshMs{30000};   //read the resource again
            std::atomic<int> m_nSearchMs{5000};     //no system api: look again, backing off

            mutable std::mutex m_mutex;
            std::condition_variable m_wake;
            bool m_bWake = false;
            bool m_bFirstRound = false;
            std::condition_variable m_firstRound;
            Callback m_onChange;
            std::optional<Global> m_current;
            std::string m_sStatus = "off";      //off | searching | in use | none announced | not reachable
            std::string m_sNote;
            uint64_t m_nFetched = 0;            //successful reads
    };
}
