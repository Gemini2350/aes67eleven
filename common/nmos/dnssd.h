#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace pan::nmos
{
    /** One api found by DNS-SD **/
    struct ServiceEntry
    {
        std::string sUrl;               //http://host:port  (no trailing path)
        int nPriority = 100;            //txt "pri": lower is better
        std::string sApiVersions;       //txt "api_ver", e.g. "v1.2,v1.3"
        std::string sProtocol = "http"; //txt "api_proto"
        std::string sDomain;            //the search domain it was found in
    };
    using RegistryEntry = ServiceEntry;

    /** What the lookup works with: the search domains it asks and the name
    *   servers it asks them at. For the status display.
    **/
    struct DnsInfo
    {
        std::vector<std::string> vSearchDomains;
        std::vector<std::string> vServers;      //ip addresses
    };
    DnsInfo SystemDns();

    /** Unicast DNS-SD (RFC 6763 over plain dns): ask the search domains for
    *   the given service types, PTR -> SRV/TXT/A, and return every api found,
    *   best priority first. One implementation for macOS, Linux and iOS:
    *
    *   - the search domains and name servers come from the system resolver
    *     (res_ninit) - that works without an /etc/resolv.conf, which iOS
    *     does not have
    *   - on macOS the domains of every network service are asked as well,
    *     each at its own name servers; the system resolver only knows the
    *     primary service
    *
    *   No avahi involved, so no stale-daemon-cache surprises. Asks the name
    *   servers and waits for them: seconds when one is slow.
    *
    *   sWhat names the thing for the note ("registry"); psNote tells in a
    *   sentence per domain why nothing was found, and is empty otherwise.
    **/
    std::vector<ServiceEntry> DiscoverServices(const std::vector<std::string>& vServiceTypes,
                                               const std::string& sWhat, std::string* psNote = nullptr);

    /** IS-04 registration apis this node can register with (v1.3 over http):
    *   _nmos-register._tcp, and _nmos-registration._tcp as IS-04 called it up
    *   to v1.2 **/
    std::vector<RegistryEntry> DiscoverRegistries(std::string* psNote = nullptr);

    /** IS-09 system apis (_nmos-system._tcp) this node can talk to: v1.0 over
    *   http. Equal priorities come in random order, as IS-09 asks for. **/
    std::vector<ServiceEntry> DiscoverSystemApis(std::string* psNote = nullptr);

    /** A lookup that can be left: it runs on a thread of its own, and this
    *   waits for it only as long as bRun stays true. A name server that does
    *   not answer costs seconds - too long for a thread that is being stopped
    *   (a node shutting down, an app whose network just went away). Left
    *   alone, the lookup ends unheard. Nothing when it was left.
    **/
    std::optional<std::vector<ServiceEntry>> DiscoverWhile(const std::atomic<bool>& bRun,
                                                           std::function<std::vector<ServiceEntry>(std::string*)> lookup,
                                                           std::string* psNote = nullptr);

    /** For tests: ask this name server (ipv4 address and port) instead of the
    *   system's, and - when given - these search domains instead of the
    *   system's. An empty address goes back to the system's.
    **/
    void SetDnsServer(const std::string& sIp, uint16_t nPort = 53, const std::vector<std::string>& vDomains = {});
}
