#include "dnssd.h"
#include <algorithm>
#include <arpa/nameser.h>
#include <cstring>
#include <fstream>
#include <netdb.h>
#include <resolv.h>
#include <sstream>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "log.h"
#ifdef __APPLE__
#include <SystemConfiguration/SystemConfiguration.h>
#endif

using namespace pan::nmos;

namespace
{
    /** One place to ask: search domains and the name servers that go with
    *   them. No servers = the system's default resolver.
    **/
    struct Resolver
    {
        std::vector<std::string> vDomains;
        std::vector<std::string> vServers;
    };

    void AddUnique(std::vector<std::string>& vList, const std::string& sValue)
    {
        if(!sValue.empty() && std::find(vList.begin(), vList.end(), sValue) == vList.end())
        {
            vList.push_back(sValue);
        }
    }

    Resolver ResolvConf()
    {
        Resolver resolver;
        std::ifstream ifs("/etc/resolv.conf");
        std::string sLine;
        while(std::getline(ifs, sLine))
        {
            std::istringstream iss(sLine);
            std::string sKey;
            iss >> sKey;
            if(sKey == "search" || sKey == "domain")
            {
                std::string sDomain;
                while(iss >> sDomain) { AddUnique(resolver.vDomains, sDomain); }
            }
        }
        return resolver;
    }

#ifdef __APPLE__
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
            AddUnique(vList, ToString(CFArrayGetValueAtIndex(array, i)));
        }
    }

    /** macOS writes only the primary network service into resolv.conf. A
    *   registry announced in the domain of another interface (media network
    *   on ethernet, wifi as primary) is missed that way - so ask every
    *   service for its own domains and name servers.
    **/
    std::vector<Resolver> ServiceResolvers()
    {
        std::vector<Resolver> vResolvers;
        SCDynamicStoreRef store = SCDynamicStoreCreate(nullptr, CFSTR("aes67eleven-dnssd"), nullptr, nullptr);
        if(!store) { return vResolvers; }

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
                Resolver resolver;
                AddStrings(resolver.vDomains, CFDictionaryGetValue(dns, kSCPropNetDNSSearchDomains));
                AddUnique(resolver.vDomains, ToString(CFDictionaryGetValue(dns, kSCPropNetDNSDomainName)));
                AddStrings(resolver.vServers, CFDictionaryGetValue(dns, kSCPropNetDNSServerAddresses));
                if(!resolver.vDomains.empty() && !resolver.vServers.empty()) { vResolvers.push_back(resolver); }
            }
            CFRelease(services);
        }
        CFRelease(patterns);
        CFRelease(store);
        return vResolvers;
    }
#endif

    std::vector<Resolver> Resolvers()
    {
        std::vector<Resolver> vResolvers;
        auto system = ResolvConf();
        if(!system.vDomains.empty()) { vResolvers.push_back(system); }
#ifdef __APPLE__
        for(const auto& resolver : ServiceResolvers()) { vResolvers.push_back(resolver); }
#endif
        return vResolvers;
    }

    /** One dns question. With name servers given (macOS, per network service)
    *   it goes to exactly those, otherwise to the system's default resolver.
    **/
    int Query(const Resolver& resolver, const std::string& sName, int nType, unsigned char* pAnswer, int nLength)
    {
#ifdef __APPLE__
        if(!resolver.vServers.empty())
        {
            struct __res_state state;
            memset(&state, 0, sizeof(state));
            if(res_ninit(&state) != 0) { return -1; }

            union res_sockaddr_union servers[MAXNS];
            memset(servers, 0, sizeof(servers));
            int nServers = 0;
            for(const auto& sServer : resolver.vServers)
            {
                if(nServers >= MAXNS) { break; }
                if(inet_pton(AF_INET, sServer.c_str(), &servers[nServers].sin.sin_addr) == 1)
                {
                    servers[nServers].sin.sin_family = AF_INET;
                    servers[nServers].sin.sin_port = htons(53);
                    servers[nServers].sin.sin_len = sizeof(sockaddr_in);
                    nServers++;
                }
                else if(inet_pton(AF_INET6, sServer.c_str(), &servers[nServers].sin6.sin6_addr) == 1)
                {
                    servers[nServers].sin6.sin6_family = AF_INET6;
                    servers[nServers].sin6.sin6_port = htons(53);
                    servers[nServers].sin6.sin6_len = sizeof(sockaddr_in6);
                    nServers++;
                }
            }
            int nSize = -1;
            if(nServers > 0)
            {
                res_setservers(&state, servers, nServers);
                state.retrans = 2;      //an unreachable server must not stall the loop
                state.retry = 1;
                nSize = res_nquery(&state, sName.c_str(), ns_c_in, nType, pAnswer, nLength);
            }
            res_ndestroy(&state);
            return nSize;
        }
#endif
        return res_query(sName.c_str(), ns_c_in, nType, pAnswer, nLength);
    }

    struct SrvResult
    {
        std::string sTarget;
        uint16_t nPort = 0;
    };

    std::vector<std::string> QueryPtr(const Resolver& resolver, const std::string& sName)
    {
        std::vector<std::string> vTargets;
        unsigned char answer[4096];
        int nSize = Query(resolver, sName, ns_t_ptr, answer, sizeof(answer));
        if(nSize <= 0) { return vTargets; }

        ns_msg msg;
        if(ns_initparse(answer, nSize, &msg) != 0) { return vTargets; }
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

    SrvResult QuerySrv(const Resolver& resolver, const std::string& sName)
    {
        SrvResult result;
        unsigned char answer[4096];
        int nSize = Query(resolver, sName, ns_t_srv, answer, sizeof(answer));
        if(nSize <= 0) { return result; }
        ns_msg msg;
        if(ns_initparse(answer, nSize, &msg) != 0) { return result; }
        for(int i = 0; i < ns_msg_count(msg, ns_s_an); i++)
        {
            ns_rr rr;
            if(ns_parserr(&msg, ns_s_an, i, &rr) != 0 || ns_rr_type(rr) != ns_t_srv) { continue; }
            const unsigned char* pData = ns_rr_rdata(rr);
            result.nPort = static_cast<uint16_t>((pData[4]<<8)|pData[5]);
            char sTarget[NS_MAXDNAME];
            if(ns_name_uncompress(ns_msg_base(msg), ns_msg_end(msg), pData+6, sTarget, sizeof(sTarget)) > 0)
            {
                result.sTarget = sTarget;
            }
            break;
        }
        return result;
    }

    std::vector<std::string> QueryTxt(const Resolver& resolver, const std::string& sName)
    {
        std::vector<std::string> vStrings;
        unsigned char answer[4096];
        int nSize = Query(resolver, sName, ns_t_txt, answer, sizeof(answer));
        if(nSize <= 0) { return vStrings; }
        ns_msg msg;
        if(ns_initparse(answer, nSize, &msg) != 0) { return vStrings; }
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

    std::string QueryA(const Resolver& resolver, const std::string& sName)
    {
        unsigned char answer[4096];
        int nSize = Query(resolver, sName, ns_t_a, answer, sizeof(answer));
        if(nSize <= 0) { return ""; }
        ns_msg msg;
        if(ns_initparse(answer, nSize, &msg) != 0) { return ""; }
        for(int i = 0; i < ns_msg_count(msg, ns_s_an); i++)
        {
            ns_rr rr;
            if(ns_parserr(&msg, ns_s_an, i, &rr) != 0 || ns_rr_type(rr) != ns_t_a || ns_rr_rdlen(rr) != 4) { continue; }
            char sAddress[INET_ADDRSTRLEN];
            if(inet_ntop(AF_INET, ns_rr_rdata(rr), sAddress, sizeof(sAddress))) { return sAddress; }
        }
        return "";
    }

    /** The name the registry is reached by. Normally the srv target itself;
    *   only when the system cannot resolve that name (it is known to the name
    *   server of one interface only) its address as that server gives it.
    *   https keeps the name - the certificate is checked against it.
    **/
    std::string HostFor(const Resolver& resolver, const std::string& sTarget, const std::string& sProto)
    {
        if(resolver.vServers.empty() || sProto != "http") { return sTarget; }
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
}

std::vector<RegistryEntry> pan::nmos::DiscoverRegistries()
{
    std::vector<RegistryEntry> vRegistries;
    res_init();     //re-read resolv.conf every discovery - no stale nameservers

    for(const auto& resolver : Resolvers())
    {
        for(const auto& sDomain : resolver.vDomains)
        {
            for(const char* sService : {"_nmos-register._tcp.", "_nmos-registration._tcp."})
            {
                for(const auto& sInstance : QueryPtr(resolver, sService + sDomain))
                {
                    auto srv = QuerySrv(resolver, sInstance);
                    if(srv.sTarget.empty() || srv.nPort == 0) { continue; }

                    RegistryEntry entry;
                    entry.nPriority = 100;
                    std::string sProto = "http";
                    for(const auto& sTxt : QueryTxt(resolver, sInstance))
                    {
                        if(sTxt.rfind("pri=", 0) == 0) { entry.nPriority = atoi(sTxt.c_str()+4); }
                        if(sTxt.rfind("api_proto=", 0) == 0) { sProto = sTxt.substr(10); }
                        if(sTxt.rfind("api_ver=", 0) == 0) { entry.sApiVersions = sTxt.substr(8); }
                    }
                    if(!srv.sTarget.empty() && srv.sTarget.back() == '.') { srv.sTarget.pop_back(); }
                    entry.sUrl = sProto + "://" + HostFor(resolver, srv.sTarget, sProto) + ":" + std::to_string(srv.nPort);

                    if(std::none_of(vRegistries.begin(), vRegistries.end(),
                                    [&entry](const auto& e){ return e.sUrl == entry.sUrl; }))
                    {
                        vRegistries.push_back(entry);
                        LOG_INFO("dnssd") << "registry " << entry.sUrl << " (pri " << entry.nPriority << ")";
                    }
                }
            }
        }
    }
    std::sort(vRegistries.begin(), vRegistries.end(),
              [](const auto& a, const auto& b){ return a.nPriority < b.nPriority; });
    return vRegistries;
}
