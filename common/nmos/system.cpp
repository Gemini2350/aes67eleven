#include "system.h"
#include <algorithm>
#include <chrono>
#include "config.h"
#include "dnssd.h"
#include "log.h"
#include "node.h"

using namespace pan;
using namespace pan::nmos;
using json = nlohmann::json;

namespace
{
    constexpr int FAILURES_BEFORE_SEARCH = 3;   //reads in a row that fail before another api is looked for
    //no system api: look again after 5, 10, then every 20 seconds. A few dns
    //questions each time; often enough that a System API which appears later
    //is in use within half a minute
    constexpr int SEARCH_MAX_MS = 20000;

    std::optional<int> IntInRange(const json& jsObject, const char* sKey, int nMin, int nMax)
    {
        if(!jsObject.is_object() || !jsObject.contains(sKey) || !jsObject[sKey].is_number_integer()) { return std::nullopt; }
        auto nValue = jsObject[sKey].get<int64_t>();
        if(nValue < nMin || nValue > nMax)
        {
            LOG_WARN("system") << sKey << " " << nValue << " is outside " << nMin << ".." << nMax << " - left out";
            return std::nullopt;
        }
        return static_cast<int>(nValue);
    }
}

bool SystemApi::Global::SameValues(const Global& other) const
{
    return sUrl == other.sUrl && sId == other.sId && sVersion == other.sVersion && sLabel == other.sLabel
        && nHeartbeatInterval == other.nHeartbeatInterval && nPtpDomain == other.nPtpDomain
        && nAnnounceReceiptTimeout == other.nAnnounceReceiptTimeout
        && jsSyslog == other.jsSyslog && jsSyslogV2 == other.jsSyslogV2;
}

std::optional<SystemApi::Global> SystemApi::Parse(const json& jsGlobal)
{
    //id and version are what makes it the global resource
    if(!jsGlobal.is_object() || !jsGlobal.contains("id") || !jsGlobal["id"].is_string()
       || !jsGlobal.contains("version") || !jsGlobal["version"].is_string())
    {
        return std::nullopt;
    }
    Global global;
    global.sId = jsGlobal["id"].get<std::string>();
    global.sVersion = jsGlobal["version"].get<std::string>();
    if(jsGlobal.contains("label") && jsGlobal["label"].is_string()) { global.sLabel = jsGlobal["label"].get<std::string>(); }
    //the ranges are those of the IS-09 v1.0 schema
    if(jsGlobal.contains("is04"))
    {
        global.nHeartbeatInterval = IntInRange(jsGlobal["is04"], "heartbeat_interval", 1, 1000);
    }
    if(jsGlobal.contains("ptp"))
    {
        global.nPtpDomain = IntInRange(jsGlobal["ptp"], "domain_number", 0, 127);
        global.nAnnounceReceiptTimeout = IntInRange(jsGlobal["ptp"], "announce_receipt_timeout", 2, 10);
    }
    if(jsGlobal.contains("syslog") && jsGlobal["syslog"].is_object()) { global.jsSyslog = jsGlobal["syslog"]; }
    if(jsGlobal.contains("syslogv2") && jsGlobal["syslogv2"].is_object()) { global.jsSyslogV2 = jsGlobal["syslogv2"]; }
    return global;
}

SystemApi::~SystemApi()
{
    Stop();
}

void SystemApi::Run(bool bEnabled)
{
    if(m_bRun.exchange(true)) { return; }
    m_bEnabled = bEnabled;
    m_thread = std::thread([this]() { Loop(); });
}

void SystemApi::Stop()
{
    if(!m_bRun.exchange(false)) { return; }
    {
        std::lock_guard<std::mutex> lg(m_mutex);
        m_bWake = true;
        m_onChange = nullptr;
    }
    m_wake.notify_all();
    if(m_thread.joinable()) { m_thread.join(); }
    //stopped, it holds nothing: the next Run starts from scratch
    std::lock_guard<std::mutex> lg(m_mutex);
    m_current.reset();
    m_sStatus = "off";
    m_sNote.clear();
    m_bWake = false;
    m_bFirstRound = false;
}

void SystemApi::SetCallback(Callback onChange)
{
    std::lock_guard<std::mutex> lg(m_mutex);
    m_onChange = std::move(onChange);
}

void SystemApi::SetEnabled(bool bEnabled)
{
    if(m_bEnabled.exchange(bEnabled) == bEnabled) { return; }
    Refresh();
}

void SystemApi::Refresh()
{
    {
        std::lock_guard<std::mutex> lg(m_mutex);
        m_bWake = true;
    }
    m_wake.notify_all();
}

void SystemApi::WaitForFirstRound(int nMilliseconds)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    m_firstRound.wait_for(lock, std::chrono::milliseconds(nMilliseconds), [this]() { return m_bFirstRound; });
}

std::optional<SystemApi::Global> SystemApi::Current() const
{
    std::lock_guard<std::mutex> lg(m_mutex);
    return m_current;
}

bool SystemApi::Sleep(int nMilliseconds)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    bool bWoken = m_wake.wait_for(lock, std::chrono::milliseconds(nMilliseconds), [this]() { return m_bWake; });
    m_bWake = false;
    return !bWoken;
}

void SystemApi::Set(const std::optional<Global>& global, const std::string& sStatus, const std::string& sNote)
{
    Callback onChange;
    bool bChanged = false;
    {
        std::lock_guard<std::mutex> lg(m_mutex);
        bChanged = global.has_value() != m_current.has_value() || (global && !global->SameValues(*m_current));
        m_current = global;
        m_sStatus = sStatus;
        m_sNote = sNote;
        if(global) { m_nFetched++; }
        onChange = m_onChange;
    }
    if(!bChanged) { return; }
    if(global)
    {
        LOG_INFO("system") << "in use: " << global->sUrl << " \"" << global->sLabel << "\""
                           << " heartbeat " << (global->nHeartbeatInterval ? std::to_string(*global->nHeartbeatInterval) + " s" : "-")
                           << ", ptp domain " << (global->nPtpDomain ? std::to_string(*global->nPtpDomain) : "-")
                           << ", announce receipt timeout " << (global->nAnnounceReceiptTimeout ? std::to_string(*global->nAnnounceReceiptTimeout) : "-");
    }
    else
    {
        LOG_INFO("system") << "no system api in use any more (" << sStatus << ") - the node's own settings apply";
    }
    if(onChange) { onChange(global); }
}

std::optional<SystemApi::Global> SystemApi::Fetch(const std::string& sUrl, int& nStatus)
{
    nStatus = 0;
    auto jsGlobal = HttpJson("GET", sUrl + "/x-nmos/system/v1.0/global", nullptr, nStatus);
    if(nStatus < 200 || nStatus >= 300 || !jsGlobal) { return std::nullopt; }
    auto global = Parse(*jsGlobal);
    if(global) { global->sUrl = sUrl; }
    return global;
}

/** IS-09: tell whether the system is the one this node saw last - its id and
*   version are kept in the configuration across restarts **/
void SystemApi::Remember(const Global& global)
{
    auto sSeenId = Config::Get().GetValue<std::string>("nmos.system_seen.id", "");
    auto sSeenVersion = Config::Get().GetValue<std::string>("nmos.system_seen.version", "");
    if(sSeenId == global.sId && sSeenVersion == global.sVersion) { return; }
    if(!sSeenId.empty())
    {
        LOG_INFO("system") << (sSeenId != global.sId ? "a different system than last time: " + global.sId + " (was " + sSeenId + ")"
                                                     : "the system's configuration changed since last time: version " + global.sVersion);
    }
    Config::Get().Update({{"nmos.system_seen.id", global.sId}, {"nmos.system_seen.version", global.sVersion}});
}

/** one round of the IS-09 client procedure: find, order, take the first that answers **/
bool SystemApi::Discover()
{
    //a name server that does not answer takes seconds: do not make Stop() wait for it
    std::string sNote;
    auto found = DiscoverWhile(m_bRun, [](std::string* psNote) { return DiscoverSystemApis(psNote); }, &sNote);
    if(!found) { return false; }
    const auto vApis = std::move(*found);
    for(const auto& api : vApis)
    {
        if(!m_bRun || !m_bEnabled) { return false; }
        int nStatus = 0;
        auto global = Fetch(api.sUrl, nStatus);
        if(!global)
        {
            LOG_WARN("system") << api.sUrl << " -> " << nStatus << (nStatus >= 200 && nStatus < 300 ? " but no global resource" : "")
                               << " - trying the next one";
            continue;
        }
        Remember(*global);
        Set(global, "in use", "");
        return true;
    }
    Set(std::nullopt, vApis.empty() ? "none announced" : "not reachable",
        vApis.empty() ? sNote : "None of the " + std::to_string(vApis.size()) + " System APIs announced here answered.");
    return false;
}

void SystemApi::Loop()
{
    int nFailures = 0;
    int nSearchWait = m_nSearchMs.load();
    bool bSearch = true;        //look for a System API (again): at the start, after a wake, after failures
    auto FirstRoundDone = [this]()
    {
        {
            std::lock_guard<std::mutex> lg(m_mutex);
            m_bFirstRound = true;
        }
        m_firstRound.notify_all();
    };

    while(m_bRun)
    {
        if(!m_bEnabled)
        {
            Set(std::nullopt, "off", "");
            FirstRoundDone();
            Sleep(3600000);
            bSearch = true;
            continue;
        }
        auto current = Current();
        if(bSearch || !current)
        {
            if(!current)
            {
                std::lock_guard<std::mutex> lg(m_mutex);
                if(m_sStatus == "off") { m_sStatus = "searching"; }
            }
            bool bFound = Discover();
            FirstRoundDone();
            nFailures = 0;
            if(bFound)
            {
                nSearchWait = m_nSearchMs.load();
                bSearch = !Sleep(m_nRefreshMs.load());
            }
            else
            {
                //woken (network change, switched on): start the back-off anew
                nSearchWait = Sleep(nSearchWait) ? std::min(nSearchWait * 2, SEARCH_MAX_MS) : m_nSearchMs.load();
                bSearch = true;
            }
            continue;
        }

        //in use: read it again, so a change made there arrives without a restart
        int nStatus = 0;
        auto global = Fetch(current->sUrl, nStatus);
        if(global)
        {
            nFailures = 0;
            Remember(*global);
            Set(global, "in use", "");
            bSearch = !Sleep(m_nRefreshMs.load());
        }
        else if(++nFailures >= FAILURES_BEFORE_SEARCH)
        {
            LOG_WARN("system") << current->sUrl << " stopped answering (" << nStatus << ") - looking for another";
            bSearch = true;
        }
        else
        {
            bSearch = !Sleep(m_nRefreshMs.load() / FAILURES_BEFORE_SEARCH);
        }
    }
}

json SystemApi::GetStatusJson() const
{
    std::lock_guard<std::mutex> lg(m_mutex);
    json js = {
        {"enabled", m_bEnabled.load()},
        {"status", m_sStatus},
        {"note", m_sNote},
        {"reads", m_nFetched}
    };
    if(m_current)
    {
        js["url"] = m_current->sUrl;
        js["id"] = m_current->sId;
        js["version"] = m_current->sVersion;
        js["label"] = m_current->sLabel;
        js["heartbeat_interval"] = m_current->nHeartbeatInterval ? json(*m_current->nHeartbeatInterval) : json();
        js["ptp_domain"] = m_current->nPtpDomain ? json(*m_current->nPtpDomain) : json();
        js["announce_receipt_timeout"] = m_current->nAnnounceReceiptTimeout ? json(*m_current->nAnnounceReceiptTimeout) : json();
        js["syslog"] = m_current->jsSyslog;
        js["syslogv2"] = m_current->jsSyslogV2;
    }
    return js;
}
