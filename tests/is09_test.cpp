// Host test of the DNS-SD lookup (common/nmos/dnssd.h) and the IS-09 client
// (common/nmos/system.h). A small dns server and a few http servers on the
// loopback interface play a network: registries, System APIs that work, one
// that answers 500, one that never answers, ones this node must not talk to.
// Nothing leaves this machine, apart from one connection attempt to
// 192.0.2.1 (TEST-NET-1, routed nowhere) that has to time out.
#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <set>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include "fake_dns.h"
#include "nmos/dnssd.h"
#include "nmos/system.h"

using namespace pan::nmos;
using namespace fakedns;
using json = nlohmann::json;

namespace
{
    int g_nFailed = 0;
    int g_nChecks = 0;

    void Check(bool bOk, const std::string& sWhat)
    {
        g_nChecks++;
        if(!bOk) { g_nFailed++; }
        printf("%s  %s\n", bOk ? "ok  " : "FAIL", sWhat.c_str());
        fflush(stdout);
    }

    bool WaitFor(const std::function<bool()>& condition, int nMilliseconds)
    {
        auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(nMilliseconds);
        while(std::chrono::steady_clock::now() < end)
        {
            if(condition()) { return true; }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return condition();
    }

    /** a System API of one answer: a status and a body, changeable while it runs **/
    class FakeApi
    {
        public:
            std::atomic<int> nRequests{0};

            bool Start(uint16_t nPort)
            {
                m_nSocket = socket(AF_INET, SOCK_STREAM, 0);
                int nOne = 1;
                setsockopt(m_nSocket, SOL_SOCKET, SO_REUSEADDR, &nOne, sizeof(nOne));
                sockaddr_in address{};
                address.sin_family = AF_INET;
                address.sin_port = htons(nPort);
                address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                if(bind(m_nSocket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 || listen(m_nSocket, 8) != 0) { return false; }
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
            ~FakeApi() { Stop(); }

            void Answer(int nStatus, const json& jsBody)
            {
                std::lock_guard<std::mutex> lg(m_mutex);
                m_nStatus = nStatus;
                m_sBody = jsBody.dump();
            }
            std::vector<std::string> Paths()
            {
                std::lock_guard<std::mutex> lg(m_mutex);
                return m_vPaths;
            }

        private:
            void Loop()
            {
                while(m_bRun)
                {
                    //accept does not time out by itself on every system
                    pollfd waiting{m_nSocket, POLLIN, 0};
                    if(poll(&waiting, 1, 200) <= 0) { continue; }
                    int nClient = accept(m_nSocket, nullptr, nullptr);
                    if(nClient < 0) { continue; }
                    timeval timeout{1, 0};
                    setsockopt(nClient, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
                    std::string sRequest;
                    char buffer[2048];
                    while(sRequest.find("\r\n\r\n") == std::string::npos)
                    {
                        ssize_t nSize = recv(nClient, buffer, sizeof(buffer), 0);
                        if(nSize <= 0) { break; }
                        sRequest.append(buffer, static_cast<size_t>(nSize));
                    }
                    nRequests++;
                    std::string sReply;
                    {
                        std::lock_guard<std::mutex> lg(m_mutex);
                        auto nSpace = sRequest.find(' ');
                        auto nEnd = sRequest.find(' ', nSpace + 1);
                        if(nSpace != std::string::npos && nEnd != std::string::npos)
                        {
                            m_vPaths.push_back(sRequest.substr(0, nEnd));     //"GET /path"
                        }
                        sReply = "HTTP/1.1 " + std::to_string(m_nStatus) + " X\r\nContent-Type: application/json\r\nContent-Length: "
                               + std::to_string(m_sBody.size()) + "\r\nConnection: close\r\n\r\n" + m_sBody;
                    }
                    send(nClient, sReply.data(), sReply.size(), 0);
                    close(nClient);
                }
            }

            int m_nSocket = -1;
            std::atomic<bool> m_bRun{false};
            std::thread m_thread;
            std::mutex m_mutex;
            int m_nStatus = 200;
            std::string m_sBody = "{}";
            std::vector<std::string> m_vPaths;
    };

    json GlobalResource(const std::string& sLabel, int nHeartbeat, int nDomain, int nTimeout)
    {
        return {
            {"id", "3b8be755-08ff-452b-b217-c9151eb21193"},
            {"version", "1700000000:" + std::to_string(nHeartbeat * 1000 + nDomain)},
            {"label", sLabel},
            {"description", "test system"},
            {"tags", json::object()},
            {"is04", {{"heartbeat_interval", nHeartbeat}}},
            {"ptp", {{"announce_receipt_timeout", nTimeout}, {"domain_number", nDomain}}}
        };
    }
}

int main()
{
    const uint16_t kDns = static_cast<uint16_t>(25300 + getpid() % 400);
    const uint16_t kApi = static_cast<uint16_t>(kDns + 400);      //kApi .. kApi+6

    // ---- what the lookup works with on this machine: depends on it, so it is only shown ----
    auto dns = SystemDns();
    printf("      this machine: %zu search domains, %zu name servers\n", dns.vSearchDomains.size(), dns.vServers.size());
    Check(std::find(dns.vSearchDomains.begin(), dns.vSearchDomains.end(), std::string("local")) == dns.vSearchDomains.end(),
          "\"local\" is not offered as a search domain");

    FakeDns server;
    // registries: two in studio.example, one of them also under the old service name
    const std::string sRegA = "reg-a._nmos-register._tcp.studio.example";
    const std::string sRegB = "reg-b._nmos-register._tcp.studio.example";
    server.mapRecords[{"_nmos-register._tcp.studio.example", kPtr}] = {Labels(sRegA), Labels(sRegB)};
    server.mapRecords[{"_nmos-registration._tcp.studio.example", kPtr}] = {Labels(sRegA)};
    server.mapRecords[{sRegA, kSrv}] = {Srv(8010, "registry-a.studio.example")};
    server.mapRecords[{sRegA, kTxt}] = {Txt({"api_proto=http", "api_ver=v1.2,v1.3", "pri=20"})};
    server.mapRecords[{sRegB, kSrv}] = {Srv(8011, "registry-b.studio.example")};
    server.mapRecords[{sRegB, kTxt}] = {Txt({"api_proto=http", "api_ver=v1.3", "pri=10"})};
    server.mapRecords[{"registry-b.studio.example", kA}] = {Address("127.0.0.1")};
    //two this node cannot register with: https, and one that ends at v1.2
    const std::string sRegS = "reg-s._nmos-register._tcp.studio.example";
    const std::string sRegOld = "reg-old._nmos-register._tcp.studio.example";
    server.mapRecords[{"_nmos-register._tcp.studio.example", kPtr}].push_back(Labels(sRegS));
    server.mapRecords[{"_nmos-register._tcp.studio.example", kPtr}].push_back(Labels(sRegOld));
    server.mapRecords[{sRegS, kSrv}] = {Srv(443, "registry-s.studio.example")};
    server.mapRecords[{sRegS, kTxt}] = {Txt({"api_proto=https", "api_ver=v1.3", "pri=0"})};
    server.mapRecords[{sRegOld, kSrv}] = {Srv(8012, "registry-old.studio.example")};
    server.mapRecords[{sRegOld, kTxt}] = {Txt({"api_proto=http", "api_ver=v1.0,v1.1,v1.2", "pri=0"})};
    server.mapRecords[{"_nmos-register._tcp.old.example", kPtr}] = {Labels(sRegOld)};
    //an instance without a usable SRV is left out
    server.mapRecords[{"_nmos-register._tcp.half.example", kPtr}] = {Labels("reg-c._nmos-register._tcp.half.example")};

    // system apis in studio.example, by priority:
    //   0  wrong version (v9.0)          must never be contacted
    //   0  https                          must never be contacted
    //   1  192.0.2.1:444                  never answers
    //   5  answers 500
    //  10  good "ten-a"  \  equal priority: either may be taken
    //  10  good "ten-b"  /
    //  20  good "twenty"
    struct Announced { std::string sName; int nPort; std::string sHost; std::string sIp; std::vector<std::string> vTxt; };
    const std::vector<Announced> vAnnounced = {
        {"sys-v9",     kApi + 0, "sys-v9.studio.example",     "127.0.0.1", {"api_proto=http",  "api_ver=v9.0", "pri=0"}},
        {"sys-https",  kApi + 1, "sys-https.studio.example",  "127.0.0.1", {"api_proto=https", "api_ver=v1.0", "pri=0"}},
        {"sys-silent", 444,      "sys-silent.studio.example", "192.0.2.1", {"api_proto=http",  "api_ver=v1.0", "pri=1"}},
        {"sys-500",    kApi + 2, "sys-500.studio.example",    "127.0.0.1", {"api_proto=http",  "api_ver=v1.0", "pri=5"}},
        {"sys-ten-a",  kApi + 3, "sys-ten-a.studio.example",  "127.0.0.1", {"api_proto=http",  "api_ver=v1.0", "pri=10"}},
        {"sys-ten-b",  kApi + 4, "sys-ten-b.studio.example",  "127.0.0.1", {"api_proto=http",  "api_ver=v1.0,v1.1", "pri=10"}},
        {"sys-twenty", kApi + 5, "sys-twenty.studio.example", "127.0.0.1", {"api_proto=http",  "api_ver=v1.0", "pri=20"}}
    };
    std::vector<std::vector<uint8_t>> vInstances;
    for(const auto& announced : vAnnounced)
    {
        const std::string sInstance = announced.sName + "._nmos-system._tcp.studio.example";
        vInstances.push_back(Labels(sInstance));
        server.mapRecords[{sInstance, kSrv}] = {Srv(static_cast<uint16_t>(announced.nPort), announced.sHost)};
        server.mapRecords[{sInstance, kTxt}] = {Txt(announced.vTxt)};
        server.mapRecords[{announced.sHost, kA}] = {Address(announced.sIp)};
    }
    server.mapRecords[{"_nmos-system._tcp.studio.example", kPtr}] = vInstances;
    //a domain whose only system api this node cannot use
    server.mapRecords[{"_nmos-system._tcp.future.example", kPtr}] = {Labels("sys-x._nmos-system._tcp.future.example")};
    server.mapRecords[{"sys-x._nmos-system._tcp.future.example", kSrv}] = {Srv(kApi, "sys-v9.studio.example")};
    server.mapRecords[{"sys-x._nmos-system._tcp.future.example", kTxt}] = {Txt({"api_proto=http", "api_ver=v2.0", "pri=0"})};
    Check(server.Start(kDns), "the test's dns server listens on the loopback interface");

    FakeApi apiV9, apiHttps, api500, apiTenA, apiTenB, apiTwenty;
    bool bApis = apiV9.Start(kApi + 0) && apiHttps.Start(kApi + 1) && api500.Start(kApi + 2)
              && apiTenA.Start(kApi + 3) && apiTenB.Start(kApi + 4) && apiTwenty.Start(kApi + 5);
    Check(bApis, "the test's system apis listen on the loopback interface");
    apiV9.Answer(200, GlobalResource("wrong version", 99, 99, 9));
    apiHttps.Answer(200, GlobalResource("https", 98, 98, 8));
    api500.Answer(500, {{"code", 500}, {"error", "broken"}, {"debug", nullptr}});
    apiTenA.Answer(200, GlobalResource("ten", 3, 5, 4));
    apiTenB.Answer(200, GlobalResource("ten", 3, 5, 4));
    apiTwenty.Answer(200, GlobalResource("twenty", 7, 9, 2));

    // ================= the lookup =================
    printf("\n--- registries ---\n");
    SetDnsServer("127.0.0.1", kDns, {"studio.example"});
    {
        std::string sNote = "x";
        auto vRegistries = DiscoverRegistries(&sNote);
        Check(vRegistries.size() == 2, "of four announced two are usable (not the https one, not the one that ends at v1.2), the one under both service names once");
        Check(vRegistries.size() == 2 && vRegistries[0].sUrl == "http://127.0.0.1:8011" && vRegistries[0].nPriority == 10,
              "the better priority comes first; a host only the asked name server knows is given by its address");
        Check(vRegistries.size() == 2 && vRegistries[1].sUrl == "http://registry-a.studio.example:8010" && vRegistries[1].sApiVersions == "v1.2,v1.3",
              "the other one keeps its name, with its api versions");
        Check(vRegistries.size() == 2 && vRegistries[0].sDomain == "studio.example", "each tells the domain it was found in");
        Check(sNote.empty(), "no note when something was found");
    }
    SetDnsServer("127.0.0.1", kDns, {"empty.example", "half.example"});
    {
        std::string sNote;
        auto vRegistries = DiscoverRegistries(&sNote);
        Check(vRegistries.empty(), "a domain that announces nothing and one without a usable SRV give no registry");
        printf("      note: %s\n", sNote.c_str());
        Check(sNote.find("No registry is announced in empty.example") != std::string::npos
              && sNote.find("half.example") != std::string::npos, "the note names both domains");
    }
    SetDnsServer("127.0.0.1", kDns, {"old.example"});
    {
        std::string sNote;
        auto vRegistries = DiscoverRegistries(&sNote);
        printf("      note: %s\n", sNote.c_str());
        Check(vRegistries.empty() && sNote.find("cannot be used") != std::string::npos, "a domain with only an unusable registry says so");
    }
    SetDnsServer("127.0.0.1", kDns, {"broken.example", "studio.example"});
    {
        std::string sNote;
        auto start = std::chrono::steady_clock::now();
        auto vRegistries = DiscoverRegistries(&sNote);
        auto nSeconds = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start).count();
        printf("      that took %lld s\n", static_cast<long long>(nSeconds));
        Check(vRegistries.empty() || vRegistries.size() == 2, "a name server that fails for one domain does not crash the lookup");
        Check(nSeconds < 20, "and the lookup gives up within seconds");
    }
    SetDnsServer("127.0.0.1", static_cast<uint16_t>(kDns + 399), {"studio.example"});     //nobody listens there
    {
        std::string sNote;
        auto start = std::chrono::steady_clock::now();
        auto vRegistries = DiscoverRegistries(&sNote);
        auto nSeconds = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start).count();
        printf("      note: %s (%lld s)\n", sNote.c_str(), static_cast<long long>(nSeconds));
        Check(vRegistries.empty() && sNote.find("gave no answer for studio.example") != std::string::npos,
              "a name server that does not answer at all is told as such");
        Check(nSeconds < 12, "after one question, not one per service name");
    }

    printf("\n--- system apis ---\n");
    SetDnsServer("127.0.0.1", kDns, {"studio.example"});
    {
        std::string sNote = "x";
        std::set<std::string> setFirstOfTen;
        bool bOrder = true, bFiltered = true;
        for(int n = 0; n < 24; n++)
        {
            auto vApis = DiscoverSystemApis(&sNote);
            bFiltered = bFiltered && vApis.size() == 5;
            if(vApis.size() != 5) { continue; }
            bOrder = bOrder && vApis[0].nPriority == 1 && vApis[1].nPriority == 5 && vApis[2].nPriority == 10
                            && vApis[3].nPriority == 10 && vApis[4].nPriority == 20;
            setFirstOfTen.insert(vApis[2].sUrl);
        }
        Check(bFiltered, "of seven announced, the one with another version and the https one are left out");
        Check(bOrder, "the rest comes by priority");
        Check(setFirstOfTen.size() == 2, "two of equal priority come in either order (24 lookups)");
        Check(sNote.empty(), "no note when something usable was found");
    }
    SetDnsServer("127.0.0.1", kDns, {"future.example"});
    {
        std::string sNote;
        auto vApis = DiscoverSystemApis(&sNote);
        printf("      note: %s\n", sNote.c_str());
        Check(vApis.empty() && sNote.find("cannot be used") != std::string::npos, "a domain with only an unusable system api says so");
    }
    SetDnsServer("127.0.0.1", kDns, {"empty.example"});
    {
        std::string sNote;
        auto vApis = DiscoverSystemApis(&sNote);
        printf("      note: %s\n", sNote.c_str());
        Check(vApis.empty() && sNote.find("No system api is announced in empty.example (_nmos-system._tcp)") != std::string::npos,
              "a domain without one says so");
    }

    // ================= the global resource =================
    printf("\n--- the global resource ---\n");
    {
        auto global = SystemApi::Parse(GlobalResource("lab", 5, 127, 3));
        Check(global && global->sLabel == "lab" && global->nHeartbeatInterval == 5 && global->nPtpDomain == 127
              && global->nAnnounceReceiptTimeout == 3, "a resource as IS-09 defines it is read");
        auto jsOdd = GlobalResource("odd", 0, 128, 11);
        auto odd = SystemApi::Parse(jsOdd);
        Check(odd && !odd->nHeartbeatInterval && !odd->nPtpDomain && !odd->nAnnounceReceiptTimeout,
              "values outside their range are left out: heartbeat 0, domain 128, timeout 11");
        jsOdd["is04"]["heartbeat_interval"] = "5";
        jsOdd["ptp"] = "none";
        odd = SystemApi::Parse(jsOdd);
        Check(odd && !odd->nHeartbeatInterval && !odd->nPtpDomain, "so are values of the wrong type");
        json jsBare = {{"id", "x"}, {"version", "1:0"}};
        auto bare = SystemApi::Parse(jsBare);
        Check(bare && !bare->nHeartbeatInterval && !bare->nPtpDomain, "a resource without is04 and ptp gives no values");
        Check(!SystemApi::Parse(json::array()) && !SystemApi::Parse({{"code", 404}}), "anything else is not taken for the resource");
        auto jsLog = GlobalResource("log", 5, 0, 3);
        jsLog["syslog"] = {{"hostname", "log.example"}, {"port", 514}};
        auto log = SystemApi::Parse(jsLog);
        Check(log && log->jsSyslog.value("hostname", "") == "log.example", "the syslog server is carried along");
    }

    // ================= the client =================
    printf("\n--- the client ---\n");
    SetDnsServer("127.0.0.1", kDns, {"studio.example"});
    {
        std::mutex mutex;
        std::vector<std::optional<SystemApi::Global>> vChanges;
        auto Changes = [&]() { std::lock_guard<std::mutex> lg(mutex); return vChanges.size(); };
        auto Last = [&]() { std::lock_guard<std::mutex> lg(mutex); return vChanges.empty() ? std::nullopt : vChanges.back(); };

        SystemApi client;
        client.SetIntervals(300, 200);
        client.SetCallback([&](const std::optional<SystemApi::Global>& global)
        {
            std::lock_guard<std::mutex> lg(mutex);
            vChanges.push_back(global);
        });
        auto start = std::chrono::steady_clock::now();
        client.Run(true);
        client.WaitForFirstRound(15000);
        auto nMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        printf("      first round: %lld ms\n", static_cast<long long>(nMs));

        auto current = client.Current();
        Check(current && current->sLabel == "ten", "the silent one and the 500 one are passed over, a priority-10 one is in use");
        Check(current && current->nHeartbeatInterval == 3 && current->nPtpDomain == 5 && current->nAnnounceReceiptTimeout == 4,
              "with its values: heartbeat 3 s, domain 5, timeout 4");
        Check(nMs < 8000, "the silent one cost its connect timeout, not more");
        Check(Changes() == 1 && Last() && Last()->sLabel == "ten", "the callback got them once");
        Check(apiV9.nRequests == 0 && apiHttps.nRequests == 0, "the unusable ones were never contacted");
        Check(api500.nRequests == 1, "the 500 one was asked once");
        Check(apiTwenty.nRequests == 0, "the priority-20 one was not asked");
        FakeApi& inUse = current && current->sUrl.find(":" + std::to_string(kApi + 3)) != std::string::npos ? apiTenA : apiTenB;
        FakeApi& other = &inUse == &apiTenA ? apiTenB : apiTenA;
        auto vPaths = inUse.Paths();
        Check(!vPaths.empty() && vPaths[0] == "GET /x-nmos/system/v1.0/global", "the request is GET /x-nmos/system/v1.0/global");
        auto jsStatus = client.GetStatusJson();
        Check(jsStatus.value("status", "") == "in use" && jsStatus.value("ptp_domain", -1) == 5, "the status tells it");

        //the same answer again: nothing to tell
        int nBefore = inUse.nRequests;
        Check(WaitFor([&]() { return inUse.nRequests >= nBefore + 2; }, 3000), "it is read again while in use");
        Check(Changes() == 1, "an unchanged resource is not reported again");

        //a change made at the system api arrives without a restart
        inUse.Answer(200, GlobalResource("ten", 2, 6, 4));
        Check(WaitFor([&]() { return Changes() == 2; }, 3000) && Last() && Last()->nPtpDomain == 6 && Last()->nHeartbeatInterval == 2,
              "a change of the resource arrives: heartbeat 2 s, domain 6");

        //the one in use stops answering: the next by priority takes over
        inUse.Answer(503, {{"code", 503}});
        other.Answer(503, {{"code", 503}});
        Check(WaitFor([&]() { return Last() && Last()->sLabel == "twenty"; }, 12000),
              "when it and its twin answer 503, the priority-20 one takes over");
        Check(Last() && Last()->nHeartbeatInterval == 7 && Last()->nPtpDomain == 9 && Last()->nAnnounceReceiptTimeout == 2,
              "with its values: heartbeat 7 s, domain 9, timeout 2");

        //none left: the values are given back
        apiTwenty.Answer(500, {{"code", 500}});
        Check(WaitFor([&]() { return Changes() > 0 && !Last(); }, 12000), "when none answers any more the values are given back");
        Check(!client.Current() && client.GetStatusJson().value("status", "") == "not reachable", "the status says not reachable");

        //one comes back: found again by the repeated search
        apiTwenty.Answer(200, GlobalResource("twenty", 7, 9, 2));
        Check(WaitFor([&]() { return Last() && Last()->sLabel == "twenty"; }, 15000), "when one answers again it is found without a restart");

        //switched off: given back, and nothing is asked
        client.SetEnabled(false);
        Check(WaitFor([&]() { return !Last(); }, 3000) && client.GetStatusJson().value("status", "") == "off",
              "switched off, the values are given back");
        int nQuiet = apiTwenty.nRequests;
        int nQueries = server.nQueries;
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));
        Check(apiTwenty.nRequests == nQuiet && server.nQueries == nQueries, "and nothing is asked any more");
        client.SetEnabled(true);
        Check(WaitFor([&]() { return Last() && Last()->sLabel == "twenty"; }, 15000), "switched on again, it is back in use");

        //a wake (the network changed) makes it look anew at once
        apiTenA.Answer(200, GlobalResource("ten", 3, 5, 4));
        apiTenB.Answer(200, GlobalResource("ten", 3, 5, 4));
        client.Refresh();
        Check(WaitFor([&]() { return Last() && Last()->sLabel == "ten"; }, 12000), "after a wake the better one that is back is taken");

        client.Stop();
        size_t nAtStop = Changes();
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        Check(Changes() == nAtStop, "stopped, it reports nothing more");
    }

    // ---- no system api at all: quick, and the node's own settings stay ----
    SetDnsServer("127.0.0.1", kDns, {"empty.example"});
    {
        SystemApi client;
        client.SetIntervals(300, 200);
        auto start = std::chrono::steady_clock::now();
        client.Run(true);
        client.WaitForFirstRound(15000);
        auto nMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        printf("      first round without a system api: %lld ms\n", static_cast<long long>(nMs));
        Check(!client.Current() && client.GetStatusJson().value("status", "") == "none announced", "a network without a System API: none announced");
        Check(nMs < 1000, "and that is known within a second");
        client.Stop();
    }

    // ---- a name server that never answers must not hold up a stop ----
    SetDnsServer("127.0.0.1", static_cast<uint16_t>(kDns + 399), {"studio.example"});
    {
        SystemApi client;
        client.Run(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        auto start = std::chrono::steady_clock::now();
        client.Stop();
        auto nMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        printf("      stop during a lookup that gets no answer: %lld ms\n", static_cast<long long>(nMs));
        Check(nMs < 1000, "stopping does not wait for a name server that never answers");

        std::atomic<bool> bRun{true};
        std::thread stopper([&bRun] { std::this_thread::sleep_for(std::chrono::milliseconds(200)); bRun = false; });
        start = std::chrono::steady_clock::now();
        auto found = DiscoverWhile(bRun, [](std::string* psNote) { return DiscoverRegistries(psNote); });
        nMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        stopper.join();
        Check(!found && nMs < 1000, "a lookup that is left returns nothing, at once");
    }
    SetDnsServer("127.0.0.1", kDns, {"studio.example"});
    {
        std::atomic<bool> bRun{true};
        std::string sNote = "x";
        auto found = DiscoverWhile(bRun, [](std::string* psNote) { return DiscoverRegistries(psNote); }, &sNote);
        Check(found && found->size() == 2 && sNote.empty(), "one that is waited for returns what it found");
    }
    //the lookups that were left still run: let them end before the servers go
    std::this_thread::sleep_for(std::chrono::seconds(7));

    SetDnsServer("");
    printf("\n%d checks, %d failed\n", g_nChecks, g_nFailed);
    return g_nFailed == 0 ? 0 : 1;
}
