#include "channelmapping.h"
#include <cctype>
#include <vector>
#include "civetweb.h"
#include "log.h"
#include "node.h"

using namespace pan::nmos;
using json = nlohmann::json;

namespace
{
    const char* const BASE = "/x-nmos/channelmapping";
    const char* const CORS = "Access-Control-Allow-Origin: *\r\n"
                             "Access-Control-Allow-Methods: GET, POST, DELETE, HEAD, OPTIONS\r\n"
                             "Access-Control-Allow-Headers: Content-Type, Accept\r\n"
                             "Access-Control-Max-Age: 3600\r\n";

    const char* Reason(int nStatus)
    {
        switch(nStatus)
        {
            case 200: return "OK";
            case 202: return "Accepted";
            case 204: return "No Content";
            case 400: return "Bad Request";
            case 404: return "Not Found";
            case 405: return "Method Not Allowed";
            case 423: return "Locked";
            default:  return "Error";
        }
    }

    void SendJson(mg_connection* pConn, int nStatus, const json& js)
    {
        auto sBody = js.dump();
        mg_printf(pConn, "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\n%s"
                         "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                  nStatus, Reason(nStatus), CORS, sBody.size());
        mg_write(pConn, sBody.data(), sBody.size());
    }

    void SendEmpty(mg_connection* pConn, int nStatus)
    {
        mg_printf(pConn, "HTTP/1.1 %d %s\r\n%sContent-Length: 0\r\nConnection: close\r\n\r\n",
                  nStatus, Reason(nStatus), CORS);
    }

    void SendError(mg_connection* pConn, int nStatus, const std::string& sError)
    {
        SendJson(pConn, nStatus, {{"code", nStatus}, {"error", sError}, {"debug", nullptr}});
    }

    std::string ReadBody(mg_connection* pConn)
    {
        std::string sBody;
        char buffer[4096];
        int nRead;
        while(sBody.size() < (1u << 20) && (nRead = mg_read(pConn, buffer, sizeof(buffer))) > 0)
        {
            sBody.append(buffer, static_cast<size_t>(nRead));
        }
        return sBody;
    }

    //is-08 timestamps are tai. the host clock runs on utc; tai has been 37 s
    //ahead since 2017 (no leap second announced since)
    constexpr std::chrono::seconds TAI_OFFSET{37};
    using Clock = std::chrono::system_clock;

    std::string TaiString(Clock::time_point tp)
    {
        auto nNs = std::chrono::duration_cast<std::chrono::nanoseconds>((tp + TAI_OFFSET).time_since_epoch()).count();
        return std::to_string(nNs / 1000000000LL) + ":" + std::to_string(nNs % 1000000000LL);
    }

    /** "<seconds>:<nanoseconds>" **/
    bool ParseTime(const json& jsTime, std::chrono::nanoseconds& tOut)
    {
        if(!jsTime.is_string()) { return false; }
        auto sTime = jsTime.get<std::string>();
        auto nColon = sTime.find(':');
        if(nColon == std::string::npos || nColon == 0 || nColon+1 >= sTime.size() || sTime.size() > 40) { return false; }
        for(size_t i = 0; i < sTime.size(); i++)
        {
            if(i != nColon && !isdigit(static_cast<unsigned char>(sTime[i]))) { return false; }
        }
        if(nColon > 12 || sTime.size() - nColon - 1 > 12) { return false; }
        tOut = std::chrono::seconds(std::stoll(sTime.substr(0, nColon))) +
               std::chrono::nanoseconds(std::stoll(sTime.substr(nColon+1)));
        return true;
    }

    /** a channel key: the json array index of the channel, no leading zeros **/
    bool ParseIndex(const std::string& sKey, size_t& nOut)
    {
        if(sKey.empty() || sKey.size() > 6 || (sKey.size() > 1 && sKey[0] == '0')) { return false; }
        for(char c : sKey) { if(!isdigit(static_cast<unsigned char>(c))) { return false; } }
        nOut = size_t(std::stoul(sKey));
        return true;
    }

    json IdList(const json& jsObject)
    {
        json js = json::array();
        for(const auto& [sId, jsValue] : jsObject.items()) { js.push_back(sId + "/"); }
        return js;
    }

    json ActivationIdle()
    {
        return {{"mode", nullptr}, {"requested_time", nullptr}, {"activation_time", nullptr}};
    }
}

ChannelMappingApi::ChannelMappingApi(NmosNode& node, Callbacks callbacks) :
    m_node(node),
    m_callbacks(std::move(callbacks)),
    m_jsLastActivation(ActivationIdle())
{
    m_thread = std::thread(&ChannelMappingApi::SchedulerLoop, this);
}

ChannelMappingApi::~ChannelMappingApi()
{
    {
        std::lock_guard<std::mutex> lg(m_mutex);
        m_bRun = false;
    }
    m_cv.notify_all();
    if(m_thread.joinable()) { m_thread.join(); }
}

void ChannelMappingApi::Register(mg_context* pServer)
{
    mg_set_request_handler(pServer, BASE, [](mg_connection* pConn, void* pUser) -> int
    {
        return static_cast<ChannelMappingApi*>(pUser)->Handle(pConn);
    }, this);
}

std::string ChannelMappingApi::NextId()
{
    //unique for all time, also across restarts: start time + counter
    static const auto nEpoch = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now().time_since_epoch()).count();
    return std::to_string(nEpoch) + "-" + std::to_string(++m_nCounter);
}

std::string ChannelMappingApi::Validate(const json& jsAction, const json& jsIo) const
{
    if(!jsAction.is_object()) { return "'action' must be an object"; }
    const json& jsOutputs = jsIo["outputs"];
    const json& jsInputs = jsIo["inputs"];
    for(const auto& [sOutput, jsChannels] : jsAction.items())
    {
        if(!jsOutputs.contains(sOutput)) { return "unknown output '" + sOutput + "'"; }
        if(!jsChannels.is_object()) { return "output '" + sOutput + "': channels must be an object"; }
        const json& jsOutput = jsOutputs[sOutput];
        const size_t nOutputChannels = jsOutput["channels"].size();
        const json& jsRoutable = jsOutput["caps"]["routable_inputs"];     //null = no restriction
        auto Routable = [&](const json& jsInput)
        {
            if(!jsRoutable.is_array()) { return true; }
            for(const auto& jsEntry : jsRoutable) { if(jsEntry == jsInput) { return true; } }
            return false;
        };

        for(const auto& [sChannel, jsEntry] : jsChannels.items())
        {
            const std::string sWhere = "output '" + sOutput + "' channel " + sChannel + ": ";
            size_t nChannel = 0;
            if(!ParseIndex(sChannel, nChannel) || nChannel >= nOutputChannels)
            {
                return sWhere + "no such channel";
            }
            if(!jsEntry.is_object() || !jsEntry.contains("input") || !jsEntry.contains("channel_index"))
            {
                return sWhere + "'input' and 'channel_index' are required";
            }
            const json& jsInput = jsEntry["input"];
            const json& jsIndex = jsEntry["channel_index"];
            if(jsInput.is_null() != jsIndex.is_null())
            {
                return sWhere + "'input' and 'channel_index' must both be null or both be set";
            }
            if(jsInput.is_null())
            {
                if(!Routable(jsInput)) { return sWhere + "this output does not allow unrouted channels"; }
                continue;
            }
            if(!jsInput.is_string() || !jsInputs.contains(jsInput.get<std::string>()))
            {
                return sWhere + "unknown input";
            }
            auto sInput = jsInput.get<std::string>();
            if(!Routable(jsInput))
            {
                return sWhere + "input '" + sInput + "' cannot be routed to this output";
            }
            //every input here has reordering = true and block_size = 1, so
            //the channel range is the only input constraint to check
            if(!jsIndex.is_number_integer() || jsIndex.get<long long>() < 0 ||
               size_t(jsIndex.get<long long>()) >= jsInputs[sInput]["channels"].size())
            {
                return sWhere + "input '" + sInput + "' has no such channel";
            }
        }
    }
    return "";
}

std::string ChannelMappingApi::Apply(const json& jsAction, const json& jsActivation)
{
    std::lock_guard<std::mutex> apply(m_applyMutex);
    auto jsIo = m_callbacks.getIo();
    auto sError = Validate(jsAction, jsIo);     //a scheduled request may have aged
    if(sError.empty()) { sError = m_callbacks.applyMap(jsAction); }
    if(!sError.empty()) { return sError; }

    //is-04: the device and the sources behind the changed outputs get a new version
    std::vector<std::string> vSources;
    for(const auto& [sOutput, jsChannels] : jsAction.items())
    {
        const json& jsSource = jsIo["outputs"][sOutput]["source_id"];
        if(jsSource.is_string()) { vSources.push_back(jsSource.get<std::string>()); }
    }
    m_node.MappingChanged(vSources);

    std::lock_guard<std::mutex> lg(m_mutex);
    m_jsLastActivation = jsActivation;
    return "";
}

void ChannelMappingApi::SchedulerLoop()
{
    std::unique_lock<std::mutex> lk(m_mutex);
    while(m_bRun)
    {
        if(m_mapPending.empty())
        {
            m_cv.wait(lk);
            continue;
        }
        auto itDue = m_mapPending.begin();
        for(auto it = m_mapPending.begin(); it != m_mapPending.end(); ++it)
        {
            if(it->second.tpDue < itDue->second.tpDue) { itDue = it; }
        }
        if(itDue->second.tpDue > Clock::now())
        {
            m_cv.wait_until(lk, itDue->second.tpDue);
            continue;       //the list may have changed meanwhile
        }
        auto sId = itDue->first;
        auto pending = std::move(itDue->second);
        m_mapPending.erase(itDue);
        lk.unlock();
        pending.jsActivation["activation_time"] = TaiString(Clock::now());
        auto sError = Apply(pending.jsAction, pending.jsActivation);
        if(sError.empty()) { LOG_INFO("is08") << "scheduled activation " << sId << " applied"; }
        else               { LOG_WARN("is08") << "scheduled activation " << sId << " failed: " << sError; }
        lk.lock();
    }
}

void ChannelMappingApi::HandleActivationPost(mg_connection* pConn)
{
    json jsBody;
    try { jsBody = json::parse(ReadBody(pConn)); }
    catch(const std::exception&) { SendError(pConn, 400, "body is not valid json"); return; }
    if(!jsBody.is_object() || !jsBody.contains("activation") || !jsBody["activation"].is_object() ||
       !jsBody.contains("action"))
    {
        SendError(pConn, 400, "'activation' and 'action' are required");
        return;
    }
    const json& jsRequest = jsBody["activation"];
    auto sMode = jsRequest.contains("mode") && jsRequest["mode"].is_string() ? jsRequest["mode"].get<std::string>() : "";
    const bool bImmediate = sMode == "activate_immediate";
    const bool bRelative = sMode == "activate_scheduled_relative";
    if(!bImmediate && !bRelative && sMode != "activate_scheduled_absolute")
    {
        SendError(pConn, 400, "unknown activation mode");
        return;
    }
    std::chrono::nanoseconds tRequested{0};
    if(!bImmediate && (!jsRequest.contains("requested_time") || !ParseTime(jsRequest["requested_time"], tRequested)))
    {
        SendError(pConn, 400, "'requested_time' must be '<seconds>:<nanoseconds>' for a scheduled activation");
        return;
    }
    const json& jsAction = jsBody["action"];
    if(auto sError = Validate(jsAction, m_callbacks.getIo()); !sError.empty())
    {
        SendError(pConn, 400, sError);
        return;
    }

    std::string sId;
    json jsActivation = {{"mode", sMode}, {"requested_time", nullptr}, {"activation_time", nullptr}};
    {
        //an output with a pending activation is locked until that one is done or cancelled
        std::lock_guard<std::mutex> lg(m_mutex);
        for(const auto& [sPending, pending] : m_mapPending)
        {
            for(const auto& [sOutput, jsChannels] : jsAction.items())
            {
                if(pending.jsAction.contains(sOutput))
                {
                    SendError(pConn, 423, "output '" + sOutput + "' is locked by scheduled activation " + sPending);
                    return;
                }
            }
        }
        sId = NextId();
        if(!bImmediate)
        {
            auto tpNow = Clock::now();
            auto tpDue = bRelative
                ? tpNow + std::chrono::duration_cast<Clock::duration>(tRequested)
                : Clock::time_point(std::chrono::duration_cast<Clock::duration>(tRequested)) - TAI_OFFSET;
            tpDue = std::max(tpDue, tpNow);     //a time in the past activates right away
            jsActivation["requested_time"] = jsRequest["requested_time"];
            jsActivation["activation_time"] = TaiString(tpDue);
            m_mapPending[sId] = Pending{jsActivation, jsAction, tpDue};
        }
    }
    if(!bImmediate)
    {
        m_cv.notify_all();
        SendJson(pConn, 202, {{sId, {{"activation", jsActivation}, {"action", jsAction}}}});
        return;
    }

    jsActivation["activation_time"] = TaiString(Clock::now());
    if(auto sError = Apply(jsAction, jsActivation); !sError.empty())
    {
        SendError(pConn, 400, sError);
        return;
    }
    SendJson(pConn, 200, {{sId, {{"activation", jsActivation}, {"action", jsAction}}}});
}

int ChannelMappingApi::Handle(mg_connection* pConn)
{
    const auto* pInfo = mg_get_request_info(pConn);
    std::string sUri(pInfo->local_uri);
    std::string sMethod(pInfo->request_method);
    while(sUri.size() > 1 && sUri.back() == '/') { sUri.pop_back(); }

    if(sMethod == "OPTIONS") { SendEmpty(pConn, 200); return 200; }

    const std::string sApi = std::string(BASE) + "/v1.0";
    const std::string sActivations = sApi + "/map/activations";

    if(sUri == sActivations && sMethod == "POST")
    {
        HandleActivationPost(pConn);
        return 200;
    }
    if(sUri.rfind(sActivations + "/", 0) == 0 && sMethod == "DELETE")
    {
        bool bErased;
        {
            std::lock_guard<std::mutex> lg(m_mutex);
            bErased = m_mapPending.erase(sUri.substr(sActivations.size() + 1)) > 0;
        }
        if(bErased) { m_cv.notify_all(); SendEmpty(pConn, 204); }
        else        { SendError(pConn, 404, "no such pending activation"); }
        return 200;
    }
    if(sMethod != "GET" && sMethod != "HEAD")
    {
        SendError(pConn, 405, "method not allowed");
        return 200;
    }

    if(sUri == BASE)            { SendJson(pConn, 200, json::array({"v1.0/"})); return 200; }
    if(sUri == sApi)            { SendJson(pConn, 200, json::array({"inputs/", "outputs/", "map/", "io/"})); return 200; }
    if(sUri == sApi + "/map")   { SendJson(pConn, 200, json::array({"activations/", "active/"})); return 200; }

    if(sUri == sActivations || sUri.rfind(sActivations + "/", 0) == 0)
    {
        json jsList = json::object();
        {
            std::lock_guard<std::mutex> lg(m_mutex);
            for(const auto& [sId, pending] : m_mapPending)
            {
                jsList[sId] = {{"activation", pending.jsActivation}, {"action", pending.jsAction}};
            }
        }
        if(sUri == sActivations) { SendJson(pConn, 200, jsList); return 200; }
        auto sId = sUri.substr(sActivations.size() + 1);
        if(jsList.contains(sId)) { SendJson(pConn, 200, jsList[sId]); }
        else                     { SendError(pConn, 404, "no such pending activation"); }
        return 200;
    }

    const std::string sActive = sApi + "/map/active";
    if(sUri == sActive || sUri.rfind(sActive + "/", 0) == 0)
    {
        json jsActivation;
        {
            std::lock_guard<std::mutex> lg(m_mutex);
            jsActivation = m_jsLastActivation;
        }
        auto jsMap = m_callbacks.getMap();
        if(sUri == sActive)
        {
            SendJson(pConn, 200, {{"activation", jsActivation}, {"map", jsMap}});
            return 200;
        }
        auto sOutput = sUri.substr(sActive.size() + 1);
        if(jsMap.contains(sOutput))
        {
            SendJson(pConn, 200, {{"activation", jsActivation}, {"map", {{sOutput, jsMap[sOutput]}}}});
        }
        else
        {
            SendError(pConn, 404, "no such output");
        }
        return 200;
    }

    auto jsIo = m_callbacks.getIo();
    if(sUri == sApi + "/io") { SendJson(pConn, 200, jsIo); return 200; }

    for(const char* sKind : {"inputs", "outputs"})
    {
        const std::string sList = sApi + "/" + sKind;
        const json& jsList = jsIo[sKind];
        const bool bInputs = std::string(sKind) == "inputs";
        if(sUri == sList) { SendJson(pConn, 200, IdList(jsList)); return 200; }
        if(sUri.rfind(sList + "/", 0) != 0) { continue; }

        auto sRest = sUri.substr(sList.size() + 1);
        auto nSlash = sRest.find('/');
        auto sId = sRest.substr(0, nSlash);
        auto sSub = nSlash == std::string::npos ? "" : sRest.substr(nSlash + 1);
        if(!jsList.contains(sId)) { break; }
        const json& jsItem = jsList[sId];
        const char* sRelation = bInputs ? "parent" : "sourceid";
        if(sSub.empty())
        {
            SendJson(pConn, 200, json::array({"properties/", std::string(sRelation) + "/", "channels/", "caps/"}));
        }
        else if(sSub == "properties" || sSub == "channels" || sSub == "caps") { SendJson(pConn, 200, jsItem[sSub]); }
        else if(sSub == sRelation) { SendJson(pConn, 200, jsItem[bInputs ? "parent" : "source_id"]); }
        else { break; }
        return 200;
    }

    SendError(pConn, 404, "not found");
    return 200;
}
