#include "sap.h"
#include <algorithm>
#include <arpa/inet.h>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>
#include "compat/net_compat.h"
#include "log.h"

using namespace pan::rtp;
using json = nlohmann::json;

namespace
{
    //the group AES67 gear uses (administratively scoped) and the global scope
    //one of RFC 2974 - we announce on the first and listen on both
    constexpr const char* SAP_GROUP = "239.255.255.255";
    constexpr const char* SAP_GROUP_GLOBAL = "224.2.127.254";
    constexpr uint16_t SAP_PORT = 9875;
    constexpr const char* SAP_MIME = "application/sdp";

    constexpr auto ANNOUNCE_INTERVAL = std::chrono::seconds(30);
    //a stream that stops being announced without a deletion packet: gone
    //after five missed announcements, never sooner than 150 s. while the
    //interval is unknown, RFC 2974's default of 300 s is assumed
    constexpr double MIN_TIMEOUT_S = 150.0;
    constexpr double UNKNOWN_TIMEOUT_S = 660.0;
    constexpr size_t MAX_SESSIONS = 2000;

    std::string Line(const std::string& sSdp, char cType)
    {
        std::istringstream stream(sSdp);
        std::string sLine;
        while(std::getline(stream, sLine))
        {
            while(!sLine.empty() && (sLine.back() == '\r' || sLine.back() == ' ')) { sLine.pop_back(); }
            if(sLine.size() > 2 && sLine[0] == cType && sLine[1] == '=') { return sLine; }
        }
        return "";
    }

    /** the value of the first line of that type, "" if there is none **/
    std::string Value(const std::string& sSdp, char cType)
    {
        auto sLine = Line(sSdp, cType);
        return sLine.size() > 2 ? sLine.substr(2) : "";
    }

    /** the sdp without its o= line: what the stream is, whatever its version **/
    std::string BodyOf(const std::string& sSdp)
    {
        std::istringstream stream(sSdp);
        std::string sLine, sBody;
        while(std::getline(stream, sLine))
        {
            if(sLine.rfind("o=", 0) == 0) { continue; }
            sBody += sLine + "\n";
        }
        return sBody;
    }

    /** "username sess-id" of the o= line - the same for every version of a session **/
    std::string OriginId(const std::string& sSdp)
    {
        std::istringstream stream(Value(sSdp, 'o'));
        std::string sUser, sId;
        stream >> sUser >> sId;
        return sUser + " " + sId;
    }

    uint16_t Hash16(const std::string& sText)
    {
        uint32_t nHash = 2166136261u;   //fnv-1a
        for(unsigned char c : sText) { nHash = (nHash ^ c) * 16777619u; }
        auto nFolded = static_cast<uint16_t>((nHash >> 16) ^ (nHash & 0xffff));
        return nFolded ? nFolded : 1;   //0 means "no hash" to old sap versions
    }

    std::string Key(const std::string& sOrigin, uint16_t nHash)
    {
        return sOrigin + "/" + std::to_string(nHash);
    }
}

SapService::~SapService()
{
    Stop();
}

void SapService::Start()
{
    if(m_bRun.exchange(true)) { return; }
    m_thread = std::thread([this]() { Run(); });
}

void SapService::Stop()
{
    if(!m_bRun.exchange(false)) { return; }
    if(m_thread.joinable()) { m_thread.join(); }
}

void SapService::Configure(const std::vector<std::string>& vInterfaces, bool bListen, bool bAnnounce)
{
    std::lock_guard<std::mutex> lg(m_mutex);
    if(bListen != m_bListen || bAnnounce != m_bAnnounce)
    {
        LOG_INFO("sap") << "announce " << (bAnnounce ? "on" : "off") << ", listen " << (bListen ? "on" : "off");
    }
    m_vInterfaces = vInterfaces;
    m_bListen = bListen;
    m_bAnnounce = bAnnounce;
    if(!m_bListen) { m_mapSessions.clear(); }
    if(!m_bAnnounce)
    {
        for(const auto& [sKey, own] : m_mapOwn) { m_vWithdraw.push_back({own.sInterface, own.sSdp, own.nHash}); }
        m_mapOwn.clear();
    }
}

void SapService::SetAnnouncements(const std::map<std::string, Announcement>& mapAnnouncements)
{
    std::lock_guard<std::mutex> lg(m_mutex);
    static const std::map<std::string, Announcement> mapNone;
    const auto& mapWanted = m_bAnnounce ? mapAnnouncements : mapNone;

    for(auto it = m_mapOwn.begin(); it != m_mapOwn.end(); )
    {
        auto itWanted = mapWanted.find(it->first);
        if(itWanted == mapWanted.end() || itWanted->second.sInterface != it->second.sInterface ||
           BodyOf(itWanted->second.sSdp) != it->second.sBody)
        {
            LOG_INFO("sap") << "withdrawing '" << Value(it->second.sSdp, 's') << "' on " << it->second.sInterface;
            m_vWithdraw.push_back({it->second.sInterface, it->second.sSdp, it->second.nHash});
            it = m_mapOwn.erase(it);
        }
        else
        {
            ++it;
        }
    }
    for(const auto& [sKey, wanted] : mapWanted)
    {
        if(m_mapOwn.count(sKey)) { continue; }
        Own own;
        own.sInterface = wanted.sInterface;
        own.sSdp = wanted.sSdp;
        own.sBody = BodyOf(wanted.sSdp);
        own.nHash = Hash16(wanted.sSdp);
        own.tNext = Clock::now();
        LOG_INFO("sap") << "announcing '" << Value(own.sSdp, 's') << "' on " << own.sInterface;
        m_mapOwn[sKey] = own;
    }
}

bool SapService::OpenListener(const std::vector<std::string>& vInterfaces)
{
    m_nRxSocket = socket(AF_INET, SOCK_DGRAM, 0);
    if(m_nRxSocket < 0) { return false; }
    int nOn = 1;
    //other software on this machine may listen for sap as well
    setsockopt(m_nRxSocket, SOL_SOCKET, SO_REUSEADDR, &nOn, sizeof(nOn));
    setsockopt(m_nRxSocket, SOL_SOCKET, SO_REUSEPORT, &nOn, sizeof(nOn));
    if(!compat::BindUdp(m_nRxSocket, SAP_PORT))
    {
        //another program holds the port exclusively - try again later
        if(!m_bPortBusy.exchange(true)) { LOG_WARN("sap") << "port " << SAP_PORT << " is in use by another program - no sap discovery"; }
        CloseListener();
        return false;
    }
    m_bPortBusy = false;
    compat::EnableRxInfo(m_nRxSocket);
    for(const auto& sInterface : vInterfaces)
    {
        if(compat::InterfaceIp(sInterface).empty()) { continue; }
        bool bJoined = compat::JoinMulticast(m_nRxSocket, SAP_GROUP, sInterface);
        compat::JoinMulticast(m_nRxSocket, SAP_GROUP_GLOBAL, sInterface);
        if(bJoined) { LOG_INFO("sap") << "listening on " << sInterface; }
        else        { LOG_WARN("sap") << "join " << SAP_GROUP << " on " << sInterface << " failed"; }
    }
    return true;
}

void SapService::CloseListener()
{
    if(m_nRxSocket >= 0) { close(m_nRxSocket); }
    m_nRxSocket = -1;
}

void SapService::Send(const std::string& sInterface, bool bDelete, uint16_t nHash, const std::string& sSdp)
{
    auto sIp = compat::InterfaceIp(sInterface);
    if(m_nTxSocket < 0 || sIp.empty() || !compat::SetMulticastEgress(m_nTxSocket, sInterface)) { return; }

    //v=1, ipv4 origin, no auth, not encrypted, not compressed; T = deletion
    std::string sPacket;
    sPacket.push_back(static_cast<char>(bDelete ? 0x24 : 0x20));
    sPacket.push_back(0);
    sPacket.push_back(static_cast<char>(nHash >> 8));
    sPacket.push_back(static_cast<char>(nHash & 0xff));
    in_addr origin{};
    inet_pton(AF_INET, sIp.c_str(), &origin);
    sPacket.append(reinterpret_cast<const char*>(&origin), 4);
    sPacket.append(SAP_MIME);
    sPacket.push_back(0);
    //a deletion names the session by its o= line (RFC 2974, 6)
    sPacket += bDelete ? Line(sSdp, 'o') + "\r\n" : sSdp;

    sockaddr_in dest{};
    dest.sin_family = AF_INET;
    dest.sin_port = htons(SAP_PORT);
    inet_pton(AF_INET, SAP_GROUP, &dest.sin_addr);
    sendto(m_nTxSocket, sPacket.data(), sPacket.size(), 0, reinterpret_cast<sockaddr*>(&dest), sizeof(dest));
}

void SapService::Receive(const uint8_t* pData, size_t nSize, int nIfIndex)
{
    if(nSize < 8) { return; }
    uint8_t nFlags = pData[0];
    //version 1, ipv4 origin, neither encrypted nor compressed
    if((nFlags >> 5) != 1 || (nFlags & 0x10) || (nFlags & 0x03)) { return; }
    bool bDelete = (nFlags & 0x04) != 0;
    uint16_t nHash = static_cast<uint16_t>((pData[2] << 8) | pData[3]);
    char sOriginBuffer[INET_ADDRSTRLEN] = {0};
    inet_ntop(AF_INET, pData+4, sOriginBuffer, sizeof(sOriginBuffer));
    std::string sOrigin(sOriginBuffer);

    size_t nPos = 8 + size_t(pData[1]) * 4;     //authentication data, unused
    if(nPos >= nSize) { return; }
    std::string sPayload(reinterpret_cast<const char*>(pData+nPos), nSize-nPos);
    //the payload type is optional: without it the sdp starts right away
    if(sPayload.rfind("v=0", 0) != 0 && sPayload.rfind("o=", 0) != 0)
    {
        auto nEnd = sPayload.find('\0');
        if(nEnd == std::string::npos) { return; }
        if(strcasecmp(sPayload.substr(0, nEnd).c_str(), SAP_MIME) != 0) { return; }
        sPayload = sPayload.substr(nEnd+1);
    }

    std::lock_guard<std::mutex> lg(m_mutex);
    //our own announcements come back through the multicast loop
    for(const auto& [sKey, own] : m_mapOwn)
    {
        if(own.nHash == nHash && compat::InterfaceIp(own.sInterface) == sOrigin) { return; }
    }
    auto sKey = Key(sOrigin, nHash);
    if(bDelete)
    {
        if(m_mapSessions.erase(sKey)) { return; }
        //a deletion whose hash we never saw: match the o= line instead - but
        //only when it names one session (some devices use the same o= line
        //for all their streams)
        auto sOriginLine = Line(sPayload, 'o');
        auto itMatch = m_mapSessions.end();
        size_t nMatches = 0;
        for(auto it = m_mapSessions.begin(); it != m_mapSessions.end(); ++it)
        {
            if(!sOriginLine.empty() && it->second.sOrigin == sOrigin && Line(it->second.sSdp, 'o') == sOriginLine)
            {
                itMatch = it;
                nMatches++;
            }
        }
        if(nMatches == 1) { m_mapSessions.erase(itMatch); }
        return;
    }

    std::string sInterface;
    for(const auto& sCandidate : m_vInterfaces)
    {
        if(nIfIndex && compat::InterfaceIndex(sCandidate) == nIfIndex) { sInterface = sCandidate; }
    }
    auto tNow = Clock::now();
    auto itSession = m_mapSessions.find(sKey);
    if(itSession != m_mapSessions.end() && itSession->second.sSdp == sPayload)
    {
        auto& session = itSession->second;
        double dSince = std::chrono::duration<double>(tNow - session.tLast).count();
        //the same packet heard on a second interface is not an interval
        if(dSince > 1.0) { session.dIntervalS = dSince; }
        session.tLast = tNow;
        if(!sInterface.empty()) { session.setInterfaces.insert(sInterface); }
        return;
    }

    auto parsed = ParseSdp(sPayload);
    if(!parsed) { return; }     //not an audio session
    //a new version of a session we know replaces the old one. the o= line
    //alone does not tell (some devices use the same one for all their
    //streams): it must also be the same name or the same group and port
    auto sOriginId = OriginId(sPayload);
    for(auto it = m_mapSessions.begin(); it != m_mapSessions.end(); )
    {
        const auto& known = it->second;
        bool bSameStream = known.session.sName == parsed->sName ||
                           (known.session.vLegs[0].sMulticast == parsed->vLegs[0].sMulticast &&
                            known.session.vLegs[0].nPort == parsed->vLegs[0].nPort);
        if(known.sOrigin == sOrigin && OriginId(known.sSdp) == sOriginId && bSameStream) { it = m_mapSessions.erase(it); }
        else                                                                              { ++it; }
    }
    if(m_mapSessions.size() >= MAX_SESSIONS) { return; }
    Session session;
    session.sOrigin = sOrigin;
    session.nHash = nHash;
    session.sSdp = sPayload;
    session.session = *parsed;
    if(!sInterface.empty()) { session.setInterfaces.insert(sInterface); }
    session.tFirst = session.tLast = tNow;
    m_mapSessions[sKey] = session;
}

void SapService::Expire()
{
    std::lock_guard<std::mutex> lg(m_mutex);
    auto tNow = Clock::now();
    for(auto it = m_mapSessions.begin(); it != m_mapSessions.end(); )
    {
        const auto& session = it->second;
        double dTimeout = session.dIntervalS > 0.0 ? std::max(MIN_TIMEOUT_S, 5.0 * session.dIntervalS) : UNKNOWN_TIMEOUT_S;
        if(std::chrono::duration<double>(tNow - session.tLast).count() > dTimeout) { it = m_mapSessions.erase(it); }
        else                                                                        { ++it; }
    }
}

void SapService::Run()
{
    m_nTxSocket = socket(AF_INET, SOCK_DGRAM, 0);
    if(m_nTxSocket >= 0)
    {
        uint8_t nTtl = 64;
        setsockopt(m_nTxSocket, IPPROTO_IP, IP_MULTICAST_TTL, &nTtl, sizeof(nTtl));
        uint8_t nLoop = 1;      //other software on this machine sees our streams too
        setsockopt(m_nTxSocket, IPPROTO_IP, IP_MULTICAST_LOOP, &nLoop, sizeof(nLoop));
    }

    std::vector<uint8_t> vBuffer(65536);
    auto tLastExpire = Clock::now();
    auto tRetryListen = Clock::now();
    auto SendDue = [this](bool bLeaving)
    {
        std::vector<Withdrawal> vWithdraw;
        std::vector<Own> vDue;
        {
            std::lock_guard<std::mutex> lg(m_mutex);
            if(bLeaving)
            {
                for(const auto& [sKey, own] : m_mapOwn) { m_vWithdraw.push_back({own.sInterface, own.sSdp, own.nHash}); }
                m_mapOwn.clear();
            }
            vWithdraw.swap(m_vWithdraw);
            auto tNow = Clock::now();
            for(auto& [sKey, own] : m_mapOwn)
            {
                if(tNow < own.tNext) { continue; }
                own.tNext = tNow + ANNOUNCE_INTERVAL;
                vDue.push_back(own);
            }
        }
        for(const auto& withdrawal : vWithdraw)
        {
            //no retransmission in sap - say it twice, a lost deletion leaves a stale entry
            Send(withdrawal.sInterface, true, withdrawal.nHash, withdrawal.sSdp);
            Send(withdrawal.sInterface, true, withdrawal.nHash, withdrawal.sSdp);
        }
        for(const auto& own : vDue) { Send(own.sInterface, false, own.nHash, own.sSdp); }
    };

    while(m_bRun)
    {
        std::vector<std::string> vInterfaces;
        bool bListen = false;
        {
            std::lock_guard<std::mutex> lg(m_mutex);
            vInterfaces = m_vInterfaces;
            bListen = m_bListen;
        }

        //the listener follows the switch and the interface addresses: a
        //membership belongs to the address the interface had when it joined
        std::vector<std::string> vWanted;
        if(bListen)
        {
            for(const auto& sInterface : vInterfaces)
            {
                auto sIp = compat::InterfaceIp(sInterface);
                if(!sIp.empty()) { vWanted.push_back(sInterface + " " + sIp); }
            }
        }
        if(vWanted != m_vJoined && Clock::now() >= tRetryListen)
        {
            CloseListener();
            if(vWanted.empty() || OpenListener(vInterfaces))
            {
                m_vJoined = vWanted;
            }
            else
            {
                m_vJoined.clear();
                tRetryListen = Clock::now() + std::chrono::seconds(30);
            }
        }

        if(m_nRxSocket >= 0)
        {
            pollfd pfd{m_nRxSocket, POLLIN, 0};
            if(poll(&pfd, 1, 250) > 0 && (pfd.revents & POLLIN))
            {
                //drain what is there, but stay responsive in a flood
                for(int nPacket = 0; nPacket < 200; nPacket++)
                {
                    iovec iov{vBuffer.data(), vBuffer.size()};
                    char control[256];
                    msghdr msg{};
                    msg.msg_iov = &iov;
                    msg.msg_iovlen = 1;
                    msg.msg_control = control;
                    msg.msg_controllen = sizeof(control);
                    auto nRead = recvmsg(m_nRxSocket, &msg, MSG_DONTWAIT);
                    if(nRead <= 0) { break; }
                    Receive(vBuffer.data(), size_t(nRead), compat::RxIfIndex(msg));
                }
            }
        }
        else
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }

        SendDue(false);
        if(Clock::now() - tLastExpire > std::chrono::seconds(1))
        {
            tLastExpire = Clock::now();
            Expire();
        }
    }

    SendDue(true);
    CloseListener();
    m_vJoined.clear();
    if(m_nTxSocket >= 0) { close(m_nTxSocket); }
    m_nTxSocket = -1;
}

json SapService::GetSessionsJson() const
{
    std::lock_guard<std::mutex> lg(m_mutex);
    json js = json::array();
    auto tNow = Clock::now();
    for(const auto& [sKey, session] : m_mapSessions)
    {
        json jsLegs = json::array();
        for(const auto& leg : session.session.vLegs)
        {
            jsLegs.push_back({{"multicast", leg.sMulticast}, {"port", leg.nPort}});
        }
        js.push_back({{"id", sKey},
                      {"name", session.session.sName},
                      {"origin", session.sOrigin},
                      {"interfaces", session.setInterfaces},
                      {"sdp", session.sSdp},
                      {"channels", session.session.nChannels},
                      {"bits", session.session.nBitsPerSample},
                      {"sample_rate", session.session.nSampleRate},
                      {"ptime_ms", session.session.dPacketTimeMs},
                      {"grandmaster", session.session.sPtpGrandmaster},
                      {"legs", jsLegs},
                      {"age_s", int(std::chrono::duration<double>(tNow - session.tLast).count())}});
    }
    return js;
}

std::string SapService::InterfaceFor(const std::string& sMulticast, uint16_t nPort) const
{
    std::lock_guard<std::mutex> lg(m_mutex);
    std::set<std::string> setHeard;
    for(const auto& [sKey, session] : m_mapSessions)
    {
        for(const auto& leg : session.session.vLegs)
        {
            if(leg.sMulticast == sMulticast && leg.nPort == nPort)
            {
                setHeard.insert(session.setInterfaces.begin(), session.setInterfaces.end());
            }
        }
    }
    return setHeard.size() == 1 ? *setHeard.begin() : "";
}

json SapService::GetStatusJson() const
{
    std::lock_guard<std::mutex> lg(m_mutex);
    return {{"announce", m_bAnnounce}, {"listen", m_bListen}, {"port_busy", m_bPortBusy.load()},
            {"announcing", m_mapOwn.size()}, {"discovered", m_mapSessions.size()}};
}
