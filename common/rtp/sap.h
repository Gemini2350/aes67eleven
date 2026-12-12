#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "json.hpp"
#include "sdp.h"

namespace pan::rtp
{
    /** SAP (RFC 2974): announces our own streams and collects the streams
    *   other devices announce - discovery for gear without NMOS (Dante in
    *   AES67 mode, Ravenna, ...). One thread, group 239.255.255.255:9875.
    **/
    class SapService
    {
        public:
            /** one stream as it leaves on one interface (a plain single-leg sdp) **/
            struct Announcement
            {
                std::string sInterface;
                std::string sSdp;
            };

            ~SapService();
            void Start();
            /** withdraws our announcements (deletion packets) and stops **/
            void Stop();

            /** takes effect within a second; switching announce off withdraws **/
            void Configure(const std::vector<std::string>& vInterfaces, bool bListen, bool bAnnounce);
            /** the complete set of our streams, keyed by anything stable ("tx0/en0").
            *   an entry whose sdp is unchanged apart from the o= line keeps its
            *   announcement; a changed one is withdrawn and announced anew **/
            void SetAnnouncements(const std::map<std::string, Announcement>& mapAnnouncements);

            /** discovered streams, for the ui **/
            nlohmann::json GetSessionsJson() const;
            nlohmann::json GetStatusJson() const;
            /** the interface to receive a single stream on: "" unless sap heard
            *   that group and port announced, and only on one interface **/
            std::string InterfaceFor(const std::string& sMulticast, uint16_t nPort) const;

        private:
            using Clock = std::chrono::steady_clock;
            struct Own
            {
                std::string sInterface;
                std::string sSdp;           //as announced (its o= line stays fixed)
                std::string sBody;          //sdp without the o= line, to detect changes
                uint16_t nHash = 0;
                Clock::time_point tNext{};  //when the next announcement is due
            };
            struct Withdrawal
            {
                std::string sInterface;
                std::string sSdp;
                uint16_t nHash = 0;
            };
            struct Session
            {
                std::string sOrigin;        //originating source from the sap header
                uint16_t nHash = 0;
                std::string sSdp;
                SdpSession session;
                std::set<std::string> setInterfaces;    //where it was heard
                Clock::time_point tFirst{}, tLast{};
                double dIntervalS = 0.0;    //measured between two announcements, 0 = unknown
            };

            void Run();
            bool OpenListener(const std::vector<std::string>& vInterfaces);
            void CloseListener();
            void Receive(const uint8_t* pData, size_t nSize, int nIfIndex);
            void Send(const std::string& sInterface, bool bDelete, uint16_t nHash, const std::string& sSdp);
            void Expire();

            mutable std::mutex m_mutex;
            std::vector<std::string> m_vInterfaces;
            bool m_bListen = false;
            bool m_bAnnounce = false;
            std::map<std::string, Own> m_mapOwn;
            std::vector<Withdrawal> m_vWithdraw;
            std::map<std::string, Session> m_mapSessions;   //key: origin + '/' + hash

            std::thread m_thread;
            std::atomic<bool> m_bRun{false};
            std::atomic<bool> m_bPortBusy{false};           //another program holds the sap port
            int m_nRxSocket = -1;
            int m_nTxSocket = -1;
            std::vector<std::string> m_vJoined;             //"interface ip" the listener joined with
    };
}
