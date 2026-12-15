#include "dnssd.h"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <thread>
#include <arpa/inet.h>
#include <arpa/nameser.h>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <netdb.h>
#include <netinet/in.h>
#include <random>
#include <resolv.h>
#include <set>
#include <sys/socket.h>
#include "log.h"
#ifdef __APPLE__
#include <TargetConditionals.h>
#if TARGET_OS_OSX
#include <SystemConfiguration/SystemConfiguration.h>
#endif
#endif

using namespace pan::nmos;

namespace
{
    std::mutex g_testMutex;
    std::string g_sTestServer;          //see SetDnsServer
    uint16_t g_nTestPort = 53;
    std::vector<std::string> g_vTestDomains;

    std::string Trimmed(std::string sName)
    {
        while(!sName.empty() && sName.back() == '.') { sName.pop_back(); }
        return sName;
    }

    void AddUnique(std::vector<std::string>& vList, const std::string& sValue)
    {
        if(!sValue.empty() && std::find(vList.begin(), vList.end(), sValue) == vList.end())
        {
            vList.push_back(sValue);
        }
    }

    /** One place to ask: search domains and the name servers that go with
    *   them. No servers = the system's default resolver.
    **/
    struct Source
    {
        std::vector<std::string> vDomains;
        std::vector<std::string> vServers;
        uint16_t nPort = 53;
    };

    /** A resolver state of our own: res_query and friends share one per
    *   process. Reads the system's configuration anew every time it is made,
    *   so there are no stale name servers after a network change.
    **/
    class Resolver
    {
        public:
            explicit Resolver(const Source& source = {})
            {
                memset(&m_state, 0, sizeof(m_state));
                m_bOk = res_ninit(&m_state) == 0;
                if(!m_bOk) { return; }
                //a lookup must not hang for the resolver's default half minute
                m_state.retrans = 2;
                m_state.retry = 2;
                if(!source.vServers.empty()) { SetServers(source); }
            }
            ~Resolver()
            {
                if(!m_bOk) { return; }
#ifdef __APPLE__
                res_ndestroy(&m_state);
#else
                res_nclose(&m_state);
#endif
            }
            Resolver(const Resolver&) = delete;
            Resolver& operator=(const Resolver&) = delete;

            bool Ok() const { return m_bOk; }

            /** what the system resolver would search and ask **/
            Source System()
            {
                Source source;
                if(!m_bOk) { return source; }
                for(int n = 0; n < MAXDNSRCH && m_state.dnsrch[n]; n++)
                {
                    AddUnique(source.vDomains, Trimmed(m_state.dnsrch[n]));
                }
                //with no search list the resolver falls back to the domain of the host name
                if(source.vDomains.empty() && m_state.defdname[0])
                {
                    AddUnique(source.vDomains, Trimmed(m_state.defdname));
                }
#ifdef __APPLE__
                union res_sockaddr_union aServers[MAXNS];
                int nServers = res_getservers(&m_state, aServers, MAXNS);
                for(int n = 0; n < nServers; n++)
                {
                    char sIp[INET6_ADDRSTRLEN] = "";
                    if(aServers[n].sin.sin_family == AF_INET) { inet_ntop(AF_INET, &aServers[n].sin.sin_addr, sIp, sizeof(sIp)); }
                    else if(aServers[n].sin6.sin6_family == AF_INET6) { inet_ntop(AF_INET6, &aServers[n].sin6.sin6_addr, sIp, sizeof(sIp)); }
                    AddUnique(source.vServers, sIp);
                }
#else
                for(int n = 0; n < m_state.nscount && n < MAXNS; n++)
                {
                    char sIp[INET_ADDRSTRLEN] = "";
                    if(m_state.nsaddr_list[n].sin_family == AF_INET
                       && inet_ntop(AF_INET, &m_state.nsaddr_list[n].sin_addr, sIp, sizeof(sIp)))
                    {
                        AddUnique(source.vServers, sIp);
                    }
                }
#endif
                return source;
            }

            /** the answer section of a query, or false **/
            bool Query(const std::string& sName, int nType, ns_msg& msg)
            {
                if(!m_bOk) { return false; }
                m_state.res_h_errno = 0;
                int nSize = res_nquery(&m_state, sName.c_str(), ns_c_in, nType, m_answer, sizeof(m_answer));
                //TRY_AGAIN: a server failure or no reply at all - not "there is no such name"
                m_bNoAnswer = nSize <= 0 && m_state.res_h_errno == TRY_AGAIN;
                return nSize > 0 && ns_initparse(m_answer, nSize, &msg) == 0;
            }
            /** the last query got no usable reply from any server **/
            bool NoAnswer() const { return m_bNoAnswer; }

        private:
            void SetServers(const Source& source)
            {
#ifdef __APPLE__
                union res_sockaddr_union aServers[MAXNS];
                memset(aServers, 0, sizeof(aServers));
                int nServers = 0;
                for(const auto& sServer : source.vServers)
                {
                    if(nServers >= MAXNS) { break; }
                    if(inet_pton(AF_INET, sServer.c_str(), &aServers[nServers].sin.sin_addr) == 1)
                    {
                        aServers[nServers].sin.sin_family = AF_INET;
                        aServers[nServers].sin.sin_port = htons(source.nPort);
                        aServers[nServers].sin.sin_len = sizeof(sockaddr_in);
                        nServers++;
                    }
                    else if(inet_pton(AF_INET6, sServer.c_str(), &aServers[nServers].sin6.sin6_addr) == 1)
                    {
                        aServers[nServers].sin6.sin6_family = AF_INET6;
                        aServers[nServers].sin6.sin6_port = htons(source.nPort);
                        aServers[nServers].sin6.sin6_len = sizeof(sockaddr_in6);
                        nServers++;
                    }
                }
                if(nServers > 0) { res_setservers(&m_state, aServers, nServers); }
#else
                //the classic way: the application writes the list itself (ipv4)
                int nServers = 0;
                for(const auto& sServer : source.vServers)
                {
                    if(nServers >= MAXNS) { break; }
                    sockaddr_in address{};
                    if(inet_pton(AF_INET, sServer.c_str(), &address.sin_addr) != 1) { continue; }
                    address.sin_family = AF_INET;
                    address.sin_port = htons(source.nPort);
                    m_state.nsaddr_list[nServers++] = address;
                }
                if(nServers > 0) { m_state.nscount = nServers; }
#endif
            }

            struct __res_state m_state;
            bool m_bOk = false;
            bool m_bNoAnswer = false;
            unsigned char m_answer[4096];
    };

#if defined(__APPLE__) && TARGET_OS_OSX
    std::string ToString(CFTypeRef ref)
    {
        if(!ref || CFGetTypeID(ref) != CFStringGetTypeID()) { return ""; }
        char sBuffer[512];
        if(!CFStringGetCString(static_cast<CFStringRef>(ref), sBuffer, sizeof(sBuffer), kCFStringEncodingUTF8)) { return ""; }
        return sBuffer;
    }

    void AddStrings(std::vector<std::string>& vList, CFTypeRef ref)
    {
        if(!ref || CFGetTypeID(ref) != CFArrayGetTypeID()) { return; }
        auto array = static_cast<CFArrayRef>(ref);
        for(CFIndex i = 0; i < CFArrayGetCount(array); i++)
        {
            AddUnique(vList, Trimmed(ToString(CFArrayGetValueAtIndex(array, i))));
        }
    }

    /** macOS hands the system resolver only the primary network service. A
    *   registry announced in the domain of another interface (media network
    *   on ethernet, wifi as primary) is missed that way - so ask every
    *   service for its own domains and name servers.
    **/
    std::vector<Source> ServiceSources()
    {
        std::vector<Source> vSources;
        SCDynamicStoreRef store = SCDynamicStoreCreate(nullptr, CFSTR("aes67eleven-dnssd"), nullptr, nullptr);
        if(!store) { return vSources; }

        CFStringRef pattern = CFSTR("State:/Network/Service/[^/]+/DNS");
        CFArrayRef patterns = CFArrayCreate(nullptr, reinterpret_cast<const void**>(&pattern), 1, &kCFTypeArrayCallBacks);
        CFDictionaryRef services = SCDynamicStoreCopyMultiple(store, nullptr, patterns);
        if(services)
        {
            CFIndex nCount = CFDictionaryGetCount(services);
            std::vector<const void*> vValues(static_cast<size_t>(nCount));
            CFDictionaryGetKeysAndValues(services, nullptr, vValues.data());
            for(const void* pValue : vValues)
            {
                if(!pValue || CFGetTypeID(pValue) != CFDictionaryGetTypeID()) { continue; }
                auto dns = static_cast<CFDictionaryRef>(pValue);
                Source source;
                AddStrings(source.vDomains, CFDictionaryGetValue(dns, kSCPropNetDNSSearchDomains));
                AddUnique(source.vDomains, Trimmed(ToString(CFDictionaryGetValue(dns, kSCPropNetDNSDomainName))));
                AddStrings(source.vServers, CFDictionaryGetValue(dns, kSCPropNetDNSServerAddresses));
                if(!source.vDomains.empty() && !source.vServers.empty()) { vSources.push_back(source); }
            }
            CFRelease(services);
        }
        CFRelease(patterns);
        CFRelease(store);
        return vSources;
    }
#endif

    /** Where to ask, in order: the system resolver first, then (macOS) the
    *   network services. A domain is asked once per set of name servers.
    **/
    std::vector<Source> Sources()
    {
        std::vector<Source> vSources;
        Source system;
        {
            Resolver resolver;
            system = resolver.System();
        }
        {
            std::lock_guard<std::mutex> lg(g_testMutex);
            if(!g_sTestServer.empty())
            {
                Source test;
                test.vDomains = g_vTestDomains.empty() ? system.vDomains : g_vTestDomains;
                test.vServers = {g_sTestServer};
                test.nPort = g_nTestPort;
                return {test};
            }
        }
        //the name servers stay empty here: this one is asked the system's way
        std::vector<std::string> vSystemServers = system.vServers;
        system.vServers.clear();
        vSources.push_back(system);
#if defined(__APPLE__) && TARGET_OS_OSX
        for(auto source : ServiceSources())
        {
            //what the system resolver already asks at the same servers needs no second round
            if(source.vServers == vSystemServers)
            {
                source.vDomains.erase(std::remove_if(source.vDomains.begin(), source.vDomains.end(), [&](const std::string& sDomain)
                {
                    return std::find(system.vDomains.begin(), system.vDomains.end(), sDomain) != system.vDomains.end();
                }), source.vDomains.end());
            }
            if(!source.vDomains.empty()) { vSources.push_back(source); }
        }
#endif
        //"local" is mdns, not a domain a name server answers for
        for(auto& source : vSources)
        {
            source.vDomains.erase(std::remove(source.vDomains.begin(), source.vDomains.end(), std::string("local")), source.vDomains.end());
        }
        return vSources;
    }

    std::vector<std::string> QueryPtr(Resolver& resolver, const std::string& sName)
    {
        std::vector<std::string> vTargets;
        ns_msg msg;
        if(!resolver.Query(sName, ns_t_ptr, msg)) { return vTargets; }
        for(int i = 0; i < ns_msg_count(msg, ns_s_an); i++)
        {
            ns_rr rr;
            if(ns_parserr(&msg, ns_s_an, i, &rr) != 0 || ns_rr_type(rr) != ns_t_ptr) { continue; }
            char sTarget[NS_MAXDNAME];
            if(ns_name_uncompress(ns_msg_base(msg), ns_msg_end(msg), ns_rr_rdata(rr), sTarget, sizeof(sTarget)) > 0)
            {
                vTargets.emplace_back(sTarget);
            }
        }
        return vTargets;
    }

    struct SrvResult
    {
        std::string sTarget;
        uint16_t nPort = 0;
    };

    SrvResult QuerySrv(Resolver& resolver, const std::string& sName)
    {
        SrvResult result;
        ns_msg msg;
        if(!resolver.Query(sName, ns_t_srv, msg)) { return result; }
        for(int i = 0; i < ns_msg_count(msg, ns_s_an); i++)
        {
            ns_rr rr;
            if(ns_parserr(&msg, ns_s_an, i, &rr) != 0 || ns_rr_type(rr) != ns_t_srv || ns_rr_rdlen(rr) < 7) { continue; }
            const unsigned char* pData = ns_rr_rdata(rr);
            char sTarget[NS_MAXDNAME];
            if(ns_name_uncompress(ns_msg_base(msg), ns_msg_end(msg), pData+6, sTarget, sizeof(sTarget)) > 0)
            {
                result.nPort = static_cast<uint16_t>((pData[4]<<8)|pData[5]);
                result.sTarget = Trimmed(sTarget);
                break;
            }
        }
        return result;
    }

    std::vector<std::string> QueryTxt(Resolver& resolver, const std::string& sName)
    {
        std::vector<std::string> vStrings;
        ns_msg msg;
        if(!resolver.Query(sName, ns_t_txt, msg)) { return vStrings; }
        for(int i = 0; i < ns_msg_count(msg, ns_s_an); i++)
        {
            ns_rr rr;
            if(ns_parserr(&msg, ns_s_an, i, &rr) != 0 || ns_rr_type(rr) != ns_t_txt) { continue; }
            const unsigned char* pData = ns_rr_rdata(rr);
            size_t nRemaining = ns_rr_rdlen(rr);
            while(nRemaining > 0)
            {
                size_t nLen = *pData;
                if(nLen+1 > nRemaining) { break; }
                vStrings.emplace_back(reinterpret_cast<const char*>(pData+1), nLen);
                pData += nLen+1;
                nRemaining -= nLen+1;
            }
        }
        return vStrings;
    }

    std::string QueryA(Resolver& resolver, const std::string& sName)
    {
        ns_msg msg;
        if(!resolver.Query(sName, ns_t_a, msg)) { return ""; }
        for(int i = 0; i < ns_msg_count(msg, ns_s_an); i++)
        {
            ns_rr rr;
            if(ns_parserr(&msg, ns_s_an, i, &rr) != 0 || ns_rr_type(rr) != ns_t_a || ns_rr_rdlen(rr) != 4) { continue; }
            char sAddress[INET_ADDRSTRLEN];
            if(inet_ntop(AF_INET, ns_rr_rdata(rr), sAddress, sizeof(sAddress))) { return sAddress; }
        }
        return "";
    }

    /** The name the api is reached by. Normally the srv target itself; only
    *   when the system cannot resolve that name (it is known to the name
    *   server of one interface only) its address as that server gives it.
    *   https keeps the name - the certificate is checked against it.
    **/
    std::string HostFor(Resolver& resolver, const Source& source, const std::string& sTarget, const std::string& sProtocol)
    {
        if(source.vServers.empty() || sProtocol != "http") { return sTarget; }
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* pResult = nullptr;
        if(getaddrinfo(sTarget.c_str(), nullptr, &hints, &pResult) == 0 && pResult)
        {
            freeaddrinfo(pResult);
            return sTarget;
        }
        auto sAddress = QueryA(resolver, sTarget);
        return sAddress.empty() ? sTarget : sAddress;
    }

    bool HasVersion(const std::string& sVersions, const std::string& sVersion)
    {
        size_t nStart = 0;
        while(nStart <= sVersions.size())
        {
            size_t nEnd = sVersions.find(',', nStart);
            if(nEnd == std::string::npos) { nEnd = sVersions.size(); }
            if(sVersions.substr(nStart, nEnd - nStart) == sVersion) { return true; }
            nStart = nEnd + 1;
        }
        return false;
    }
}

void pan::nmos::SetDnsServer(const std::string& sIp, uint16_t nPort, const std::vector<std::string>& vDomains)
{
    std::lock_guard<std::mutex> lg(g_testMutex);
    g_sTestServer = sIp;
    g_nTestPort = nPort;
    g_vTestDomains = vDomains;
}

DnsInfo pan::nmos::SystemDns()
{
    DnsInfo dns;
    Source system;
    {
        Resolver resolver;
        system = resolver.System();
    }
    for(const auto& source : Sources())
    {
        for(const auto& sDomain : source.vDomains) { AddUnique(dns.vSearchDomains, sDomain); }
        for(const auto& sServer : source.vServers.empty() ? system.vServers : source.vServers) { AddUnique(dns.vServers, sServer); }
    }
    return dns;
}

std::vector<ServiceEntry> pan::nmos::DiscoverServices(const std::vector<std::string>& vServiceTypes,
                                                      const std::string& sWhat, std::string* psNote)
{
    std::vector<ServiceEntry> vFound;
    std::vector<std::string> vNotes;
    std::set<std::string> setFoundIn;       //domains that announced something
    std::set<std::string> setAsked;
    const std::string sFirstType = vServiceTypes.empty() ? "" : vServiceTypes[0];

    for(const auto& source : Sources())
    {
        Resolver resolver(source);
        if(!resolver.Ok())
        {
            vNotes.emplace_back("The system resolver could not be set up.");
            continue;
        }
        bool bDead = false;     //the name servers do not answer: the other questions would only wait as long
        for(const auto& sDomain : source.vDomains)
        {
            setAsked.insert(sDomain);
            const size_t nBefore = vFound.size();
            for(const auto& sType : vServiceTypes)
            {
                if(bDead) { break; }
                auto vInstances = QueryPtr(resolver, sType + "." + sDomain);
                if(vInstances.empty() && resolver.NoAnswer()) { bDead = true; break; }
                for(const auto& sInstance : vInstances)
                {
                    auto srv = QuerySrv(resolver, sInstance);
                    if(srv.sTarget.empty() || srv.nPort == 0) { continue; }

                    ServiceEntry entry;
                    entry.sDomain = sDomain;
                    for(const auto& sTxt : QueryTxt(resolver, sInstance))
                    {
                        if(sTxt.rfind("pri=", 0) == 0) { entry.nPriority = atoi(sTxt.c_str()+4); }
                        if(sTxt.rfind("api_proto=", 0) == 0) { entry.sProtocol = sTxt.substr(10); }
                        if(sTxt.rfind("api_ver=", 0) == 0) { entry.sApiVersions = sTxt.substr(8); }
                    }
                    entry.sUrl = entry.sProtocol + "://" + HostFor(resolver, source, srv.sTarget, entry.sProtocol)
                               + ":" + std::to_string(srv.nPort);

                    //the same api under a second service name counts once; the same
                    //address announced with other versions is another announcement
                    if(std::none_of(vFound.begin(), vFound.end(), [&entry](const auto& e)
                       { return e.sUrl == entry.sUrl && e.sApiVersions == entry.sApiVersions; }))
                    {
                        LOG_INFO("dnssd") << sWhat << " " << entry.sUrl << " (pri " << entry.nPriority << ") in " << sDomain;
                        vFound.push_back(entry);
                    }
                    setFoundIn.insert(sDomain);
                }
            }
            if(vFound.size() == nBefore && setFoundIn.count(sDomain) == 0)
            {
                vNotes.push_back(bDead ? "The DNS server gave no answer for " + sDomain + " (server failure or timeout)."
                                       : "No " + sWhat + " is announced in " + sDomain + " (" + sFirstType + ").");
            }
        }
    }
    if(setAsked.empty()) { vNotes.insert(vNotes.begin(), "This network gives no search domain to look in."); }

    if(psNote)
    {
        psNote->clear();
        if(vFound.empty())
        {
            for(const auto& sNote : vNotes)
            {
                if(psNote->find(sNote) != std::string::npos) { continue; }
                if(!psNote->empty()) { *psNote += " "; }
                *psNote += sNote;
            }
        }
    }
    std::stable_sort(vFound.begin(), vFound.end(), [](const auto& a, const auto& b){ return a.nPriority < b.nPriority; });
    return vFound;
}

std::vector<RegistryEntry> pan::nmos::DiscoverRegistries(std::string* psNote)
{
    std::string sNote;
    auto vAll = DiscoverServices({"_nmos-register._tcp", "_nmos-registration._tcp"}, "registry", &sNote);
    std::vector<RegistryEntry> vUsable;
    for(const auto& entry : vAll)
    {
        //the node registers with v1.3 over http (the build has no tls). A
        //registry that names no versions at all is given the benefit of the doubt
        if(entry.sProtocol != "http" || (!entry.sApiVersions.empty() && !HasVersion(entry.sApiVersions, "v1.3")))
        {
            LOG_INFO("dnssd") << "registry " << entry.sUrl << " left out: api_proto=" << entry.sProtocol
                              << " api_ver=" << entry.sApiVersions;
            continue;
        }
        vUsable.push_back(entry);
    }
    if(vUsable.empty() && !vAll.empty())
    {
        sNote = "The registry announced here cannot be used: this node speaks IS-04 v1.3 over http.";
    }
    if(psNote) { *psNote = vUsable.empty() ? sNote : ""; }
    return vUsable;
}

std::vector<ServiceEntry> pan::nmos::DiscoverSystemApis(std::string* psNote)
{
    std::string sNote;
    auto vAll = DiscoverServices({"_nmos-system._tcp"}, "system api", &sNote);
    std::vector<ServiceEntry> vUsable;
    for(const auto& entry : vAll)
    {
        //this node speaks v1.0 over http (the build has no tls)
        if(entry.sProtocol != "http" || !HasVersion(entry.sApiVersions, "v1.0"))
        {
            LOG_INFO("dnssd") << "system api " << entry.sUrl << " left out: api_proto=" << entry.sProtocol
                              << " api_ver=" << entry.sApiVersions;
            continue;
        }
        vUsable.push_back(entry);
    }
    if(vUsable.empty() && !vAll.empty())
    {
        sNote = "The System API announced here cannot be used: this node speaks v1.0 over http.";
    }
    //equal priorities in random order, the best priority first
    static std::mt19937 generator{std::random_device{}()};
    std::shuffle(vUsable.begin(), vUsable.end(), generator);
    std::stable_sort(vUsable.begin(), vUsable.end(), [](const auto& a, const auto& b){ return a.nPriority < b.nPriority; });
    if(psNote) { *psNote = vUsable.empty() ? sNote : ""; }
    return vUsable;
}

std::optional<std::vector<ServiceEntry>> pan::nmos::DiscoverWhile(const std::atomic<bool>& bRun,
                                                                  std::function<std::vector<ServiceEntry>(std::string*)> lookup,
                                                                  std::string* psNote)
{
    //all the lookup's thread knows: it may outlive whoever asked
    struct Shared
    {
        std::mutex mutex;
        std::condition_variable done;
        bool bDone = false;
        std::vector<ServiceEntry> vFound;
        std::string sNote;
    };
    auto pShared = std::make_shared<Shared>();
    std::thread([pShared, lookup = std::move(lookup)]
    {
        std::string sNote;
        auto vFound = lookup(&sNote);
        {
            std::lock_guard<std::mutex> lg(pShared->mutex);
            pShared->vFound = std::move(vFound);
            pShared->sNote = std::move(sNote);
            pShared->bDone = true;
        }
        pShared->done.notify_all();
    }).detach();

    std::unique_lock<std::mutex> lock(pShared->mutex);
    while(!pShared->bDone)
    {
        if(!bRun) { return std::nullopt; }
        pShared->done.wait_for(lock, std::chrono::milliseconds(50));
    }
    if(psNote) { *psNote = pShared->sNote; }
    return std::move(pShared->vFound);
}
