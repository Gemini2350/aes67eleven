// A small dns server on the loopback interface for host tests: it plays a
// network's dns. It answers what it was told to, NXDOMAIN for the rest and
// SERVFAIL for anything in broken.example. Point the lookup at it with
// pan::nmos::SetDnsServer("127.0.0.1", port, {domains}).
#pragma once
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <map>
#include <mutex>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fakedns
{
    inline constexpr uint16_t kA = 1, kPtr = 12, kTxt = 16, kSrv = 33;

    /** a name as dns labels, not compressed **/
    inline std::vector<uint8_t> Labels(const std::string& sName)
    {
        std::vector<uint8_t> vOut;
        size_t nStart = 0;
        while(nStart < sName.size())
        {
            size_t nDot = sName.find('.', nStart);
            if(nDot == std::string::npos) { nDot = sName.size(); }
            vOut.push_back(static_cast<uint8_t>(nDot - nStart));
            vOut.insert(vOut.end(), sName.begin() + nStart, sName.begin() + nDot);
            nStart = nDot + 1;
        }
        vOut.push_back(0);
        return vOut;
    }

    inline std::vector<uint8_t> Srv(uint16_t nPort, const std::string& sTarget)
    {
        std::vector<uint8_t> vOut{0, 0, 0, 0, static_cast<uint8_t>(nPort >> 8), static_cast<uint8_t>(nPort & 0xff)};
        auto vTarget = Labels(sTarget);
        vOut.insert(vOut.end(), vTarget.begin(), vTarget.end());
        return vOut;
    }

    inline std::vector<uint8_t> Txt(const std::vector<std::string>& vStrings)
    {
        std::vector<uint8_t> vOut;
        for(const auto& s : vStrings)
        {
            vOut.push_back(static_cast<uint8_t>(s.size()));
            vOut.insert(vOut.end(), s.begin(), s.end());
        }
        return vOut;
    }

    inline std::vector<uint8_t> Address(const std::string& sIp)
    {
        std::vector<uint8_t> vOut(4);
        inet_pton(AF_INET, sIp.c_str(), vOut.data());
        return vOut;
    }

    /** answers what it was told to, NXDOMAIN for the rest and SERVFAIL for anything in broken.example **/
    class FakeDns
    {
        public:
            using Key = std::pair<std::string, uint16_t>;       //name, type
            std::map<Key, std::vector<std::vector<uint8_t>>> mapRecords;    //rdata of each answer
            std::atomic<int> nQueries{0};

            /** change the records while the server runs **/
            void Set(const Key& key, const std::vector<std::vector<uint8_t>>& vRecords)
            {
                std::lock_guard<std::mutex> lg(m_mutex);
                mapRecords[key] = vRecords;
            }
            /** how many questions so far had this in their name **/
            int Asked(const std::string& sPart)
            {
                std::lock_guard<std::mutex> lg(m_mutex);
                int nCount = 0;
                for(const auto& sName : m_vAsked) { if(sName.find(sPart) != std::string::npos) { nCount++; } }
                return nCount;
            }

            bool Start(uint16_t nPort)
            {
                m_nSocket = socket(AF_INET, SOCK_DGRAM, 0);
                sockaddr_in address{};
                address.sin_family = AF_INET;
                address.sin_port = htons(nPort);
                address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                if(bind(m_nSocket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) { return false; }
                timeval timeout{0, 200000};
                setsockopt(m_nSocket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
                m_bRun = true;
                m_thread = std::thread([this] { Loop(); });
                return true;
            }
            void Stop()
            {
                m_bRun = false;
                if(m_thread.joinable()) { m_thread.join(); }
                if(m_nSocket >= 0) { close(m_nSocket); m_nSocket = -1; }
            }
            ~FakeDns() { Stop(); }

        private:
            void Loop()
            {
                uint8_t request[1500];
                while(m_bRun)
                {
                    sockaddr_in from{};
                    socklen_t nFromSize = sizeof(from);
                    ssize_t nSize = recvfrom(m_nSocket, request, sizeof(request), 0, reinterpret_cast<sockaddr*>(&from), &nFromSize);
                    if(nSize < 17) { continue; }
                    nQueries++;
                    //the question: name, type, class
                    std::string sName;
                    size_t nAt = 12;
                    while(nAt < size_t(nSize) && request[nAt] != 0)
                    {
                        size_t nLength = request[nAt];
                        if(!sName.empty()) { sName += "."; }
                        sName.append(reinterpret_cast<const char*>(request + nAt + 1), nLength);
                        nAt += nLength + 1;
                    }
                    size_t nQuestionEnd = nAt + 5;
                    if(nQuestionEnd > size_t(nSize)) { continue; }
                    uint16_t nType = static_cast<uint16_t>((request[nAt+1] << 8) | request[nAt+2]);
                    for(auto& c : sName) { c = static_cast<char>(tolower(c)); }

                    std::lock_guard<std::mutex> lg(m_mutex);
                    m_vAsked.push_back(sName);
                    const bool bBroken = sName.size() >= 14 && sName.compare(sName.size() - 14, 14, "broken.example") == 0;
                    auto found = mapRecords.find({sName, nType});
                    const bool bFound = !bBroken && found != mapRecords.end();
                    std::vector<uint8_t> vReply(request, request + nQuestionEnd);
                    vReply[2] = 0x81;                                                       //response, recursion desired
                    vReply[3] = static_cast<uint8_t>(0x80 | (bBroken ? 2 : bFound ? 0 : 3));  //SERVFAIL, ok, NXDOMAIN
                    vReply[6] = 0;
                    vReply[7] = static_cast<uint8_t>(bFound ? found->second.size() : 0);
                    vReply[8] = vReply[9] = vReply[10] = vReply[11] = 0;
                    if(bFound)
                    {
                        for(const auto& vData : found->second)
                        {
                            const uint8_t head[] = {0xC0, 0x0C, static_cast<uint8_t>(nType >> 8), static_cast<uint8_t>(nType & 0xff), 0, 1,
                                                    0, 0, 0, 60, static_cast<uint8_t>(vData.size() >> 8), static_cast<uint8_t>(vData.size() & 0xff)};
                            vReply.insert(vReply.end(), head, head + sizeof(head));
                            vReply.insert(vReply.end(), vData.begin(), vData.end());
                        }
                    }
                    sendto(m_nSocket, vReply.data(), vReply.size(), 0, reinterpret_cast<sockaddr*>(&from), nFromSize);
                }
            }

            std::mutex m_mutex;                 //mapRecords once the server runs, m_vAsked
            std::vector<std::string> m_vAsked;
            int m_nSocket = -1;
            std::atomic<bool> m_bRun{false};
            std::thread m_thread;
    };
}
