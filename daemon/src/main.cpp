#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <mutex>
#include <netinet/in.h>
#include <random>
#include <map>
#include <set>
#include <sstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include "audio/sources.h"
#include "bridge/rx_bridge.h"
#include "bridge/shm_capture.h"
#include "bridge/tx_bridge.h"
#include "compat/net_compat.h"
#include "compat/time_compat.h"
#include "config.h"
#include "coreaudio/channel_meters.h"
#ifdef __APPLE__
#include "coreaudio/hal_device.h"
#include "coreaudio/monitor_out.h"
#else
#include "linux/hal_device.h"
#include "linux/monitor_out.h"
#endif
#include "driver_iface.h"
#include "player.h"
#include "bridge/routing.h"
#include "log.h"
#ifdef __APPLE__
#include "menubar.h"
#else
#include "linux/menubar.h"
#endif
#include "nmos/connection.h"
#include "nmos/is12.h"
#include "nmos/node.h"
#include "nmos/system.h"
#include "ptp/ptpclient.h"
#include "rtp/rtpreceiver.h"
#include "rtp/rtpsender.h"
#include "rtp/sap.h"
#include "web/server.h"

using namespace pan;
using namespace aes67vsc;
using json = nlohmann::json;

#ifdef __APPLE__
constexpr bool kGatewayEngine = false;  //coreaudio tap paces the engine
#else
constexpr bool kGatewayEngine = true;   //no device - the engine paces itself
#endif

namespace
{
    volatile sig_atomic_t g_bStop = 0;
    volatile sig_atomic_t g_bRestart = 0;
    char** g_argv = nullptr;
    void OnSignal(int) { g_bStop = 1; }

    std::vector<std::string> Interfaces()
    {
        std::vector<std::string> vInterfaces{Config::Get().GetValue<std::string>("network.interface_primary", "en0")};
        auto sSecondary = Config::Get().GetValue<std::string>("network.interface_secondary", "");
        if(!sSecondary.empty() && sSecondary != vInterfaces[0]) { vInterfaces.push_back(sSecondary); }
        return vInterfaces;
    }

    std::string HomePath(const std::string& sSuffix)
    {
        const char* sHome = getenv("HOME");
        return std::string(sHome ? sHome : "/tmp") + sSuffix;
    }

    std::string RandomUid()
    {
        std::random_device rd;
        char buffer[20];
        snprintf(buffer, sizeof(buffer), "%08x%08x", rd(), rd());
        return buffer;
    }

    json StreamArray(const char* sKey)
    {
        auto js = Config::Get().GetJson();
        return js.contains(sKey) && js[sKey].is_array() ? js[sKey] : json::array();
    }

    //is-08 ids of the two device sides (the streams derive theirs from their uid)
    const char* const kPlayoutId = "playout";   //input: what apps play to the device
    const char* const kRecordId = "record";     //output: what apps record from it

    /** a sender's tap, buffered for how its frames arrive on this platform **/
    std::shared_ptr<TxTap> NewTxTap(std::vector<uint32_t> vMap)
    {
        auto pTap = std::make_shared<TxTap>(std::move(vMap));
        if(kGatewayEngine)
        {
            //self paced on a realtime thread: a fixed scheduling cushion
            pTap->SetMaxFill(size_t(Config::Get().GetValue<double>("gateway.buffer_ms", 30.0)*48.0) + 448);
        }
        else
        {
            //drained from coreaudiod every 2 ms, on a thread that waits for
            //ipc: keep 3 ms in hand (the tap adds more by itself where a host
            //needs it), never hold more than 50 ms
            pTap->SetCushion(144);
            pTap->SetMaxFill(2400);
        }
        return pTap;
    }

    /** non-owning adapter so a sender can "own" the shared device tap **/
    class SourceRef : public audio::Source
    {
        public:
            explicit SourceRef(audio::Source& source) : m_source(source) {}
            bool Read(float* pInterleaved, size_t nFrames) override { return m_source.Read(pInterleaved, nFrames); }
            std::string Describe() const override { return m_source.Describe(); }
            size_t Channels() const override { return m_source.Channels(); }
        private:
            audio::Source& m_source;
    };

    /** pre-v2 configs held a single "sender" object - move it onto slot 0;
    *   ensure every stream entry carries a persistent uid **/
    void MigrateConfig()
    {
        auto js = Config::Get().GetJson();
        if(js.contains("sender") && js["sender"].is_object())
        {
            json jsUpdates = json::object();
            for(const auto& [sKey, jsValue] : js["sender"].items())
            {
                jsUpdates["senders.0." + sKey] = jsValue;
            }
            Config::Get().Update(jsUpdates);
            Config::Get().Remove("sender");
            LOG_INFO("main") << "migrated single-sender config onto senders[0]";
        }
        //uuid seed: nmos ids derive from it. freeze the current hostname once,
        //so dhcp renaming the mac at another site can never change our ids
        if(Config::Get().GetValue<std::string>("device.uuid_seed", "").empty())
        {
            char sHost[128] = {0};
            gethostname(sHost, sizeof(sHost)-1);
            Config::Get().SetValue("device.uuid_seed", std::string(sHost));
            LOG_INFO("main") << "uuid seed frozen: " << sHost;
        }
        for(const char* sKey : {"senders", "receivers"})
        {
            auto jsStreams = StreamArray(sKey);
            bool bChanged = false;
            for(size_t n = 0; n < jsStreams.size(); n++)
            {
                if(jsStreams[n].value("uid", "").empty())
                {
                    jsStreams[n]["uid"] = n == 0 ? "legacy" : RandomUid();
                    bChanged = true;
                }
            }
            if(bChanged) { Config::Get().SetValue(sKey, jsStreams); }
        }
        //annotations: every nmos resource owns its label/description/tags.
        //older versions shared them between node and device and derived the
        //stream labels from the device label at runtime. write down, once,
        //what those resources were showing - nothing is renamed by the
        //update, and from here on no label follows another one
        if(!Config::Get().GetValue<bool>("nmos.annotations_per_resource", false))
        {
            auto jsNow = Config::Get().GetJson();
            json jsDevice = jsNow.contains("device") && jsNow["device"].is_object() ? jsNow["device"] : json::object();
            if(!jsNow.contains("node"))
            {
                Config::Get().SetValue("node", json{{"label", jsDevice.value("label", "")},
                                                    {"description", jsDevice.value("description", "")},
                                                    {"tags", jsDevice.value("tags", json::object())}});
            }
            auto sDevice = jsDevice.value("label", "");
            if(sDevice.empty()) { sDevice = "AES67eleven"; }
            auto jsSenders = StreamArray("senders");
            for(size_t n = 0; n < jsSenders.size(); n++)
            {
                auto sNumber = std::to_string(n+1);
                auto sSender = jsSenders[n].value("label", "");
                if(jsSenders[n].value("source_label", "").empty())
                {
                    jsSenders[n]["source_label"] = (sSender.empty() ? sDevice + " " + sNumber : sSender) + " source";
                }
                if(jsSenders[n].value("flow_label", "").empty()) { jsSenders[n]["flow_label"] = sDevice + " flow " + sNumber; }
                if(sSender.empty()) { jsSenders[n]["label"] = sDevice + " sender " + sNumber; }
            }
            if(!jsSenders.empty()) { Config::Get().SetValue("senders", jsSenders); }
            auto jsReceivers = StreamArray("receivers");
            for(size_t n = 0; n < jsReceivers.size(); n++)
            {
                if(jsReceivers[n].value("label", "").empty())
                {
                    jsReceivers[n]["label"] = sDevice + " receiver " + std::to_string(n+1);
                }
            }
            if(!jsReceivers.empty()) { Config::Get().SetValue("receivers", jsReceivers); }
            Config::Get().SetValue("nmos.annotations_per_resource", true);
            LOG_INFO("main") << "annotations migrated: one label/description/tags set per resource";
        }
    }

    void ApplySender(size_t n, rtp::RtpSender& sender, TxTap* pTap, const std::string& sFilesDir)
    {
        auto jsStreams = StreamArray("senders");
        json js = n < jsStreams.size() ? jsStreams[n] : json::object();
        if(!js.value("enabled", false))
        {
            sender.Stop();
            return;
        }
        auto vInterfaces = Interfaces();
        std::vector<rtp::RtpSender::Leg> vLegs{{vInterfaces[0],
                                                js.value("multicast_primary", "239.69.145." + std::to_string(10+n)),
                                                js.value("leg1_enabled", true)}};
        if(vInterfaces.size() > 1)
        {
            vLegs.push_back({vInterfaces[1],
                             js.value("multicast_secondary", "239.69.146." + std::to_string(10+n)),
                             js.value("leg2_enabled", true)});
        }

        //"device" streams the tap's channel pick of AES67 Out; the other
        //sources are built-in test signals
        std::unique_ptr<audio::Source> pSource;
        if(js.value("source", "device") == "device" && pTap)
        {
            pSource = std::make_unique<SourceRef>(*pTap);
        }
        else
        {
            pSource = audio::CreateFromConfig(js, sFilesDir);
        }
        int nChannels = pTap ? int(pTap->Channels()) : std::clamp(js.value("channels", 8), 1, int(kMaxStreamChannels));
        sender.Configure(vLegs, static_cast<uint16_t>(js.value("port", 5004)), js.value("payload_type", 96),
                         js.value("packet_time_us", 1000), nChannels,
                         js.value("bits", 24), js.value("label", ""),
                         js.value("multicast_loop", true), std::move(pSource));
    }
}

int main(int argc, char** argv)
{
    g_argv = argv;
    signal(SIGINT, OnSignal);
    signal(SIGTERM, OnSignal);
    signal(SIGPIPE, SIG_IGN);

    //finder double-click while the agent already runs: just raise the web ui.
    //(launchd starts us WITH a config argument, interactive starts without)
    if(argc <= 1)
    {
        int nProbe = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in probeAddr{};
        probeAddr.sin_family = AF_INET;
        probeAddr.sin_port = htons(8180);
        inet_pton(AF_INET, "127.0.0.1", &probeAddr.sin_addr);
        timeval tv{0, 300000};
        setsockopt(nProbe, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        bool bRunning = connect(nProbe, reinterpret_cast<sockaddr*>(&probeAddr), sizeof(probeAddr)) == 0;
        close(nProbe);
        if(bRunning)
        {
            (void)!system("open http://localhost:8180");
            return 0;
        }
#ifdef __APPLE__
        if(argc == 1)
        {
            //finder double-click (no args, nothing running): since macos 27 a
            //LaunchServices-started process never gets its status item scene
            //granted (appkit retries forever, no icon). hand over to launchd -
            //the agent context works - then open the ui and bow out.
            (void)!system("launchctl bootstrap gui/$(id -u) \"$HOME/Library/LaunchAgents/com.aes67vsc.daemon.plist\" 2>/dev/null;"
                          " launchctl kickstart gui/$(id -u)/com.aes67vsc.daemon");
            (void)!system("(sleep 2; open http://localhost:8180) >/dev/null 2>&1 &");
            return 0;
        }
#endif
    }

    auto sSupportDir = HomePath("/Library/Application Support/aes67-vsc");
    mkdir(sSupportDir.c_str(), 0755);
    std::string sConfig = argc > 1 ? argv[1] : sSupportDir + "/config.json";
    Config::Get().Load(sConfig);
    MigrateConfig();
    LOG_INFO("main") << "aes67-vsc-daemon " << APP_VERSION << " config " << sConfig;

    auto sFilesDir = Config::Get().GetValue<std::string>("web.audio_files_path", "");
#ifdef __APPLE__
    if(sFilesDir.empty()) { sFilesDir = sSupportDir + "/audio-files"; }
#else
    //no setting (e.g. a container started without a config): next to the
    //config file, which is the mounted volume
    if(sFilesDir.empty())
    {
        auto nSlash = sConfig.find_last_of('/');
        sFilesDir = (nSlash == std::string::npos ? std::string(".") : sConfig.substr(0, nSlash)) + "/audio-files";
    }
#endif
    {
        std::error_code ec;
        std::filesystem::create_directories(sFilesDir, ec);
        if(ec) { LOG_WARN("main") << "audio files folder " << sFilesDir << ": " << ec.message(); }
    }

    //---- file players (web ui "player" page, mixed onto the 64ch tx bus) ----
    std::array<PlayerDeck, kPlayers> playerDecks;
    {
        auto jsPlayers = StreamArray("players");
        for(size_t n = 0; n < playerDecks.size() && n < jsPlayers.size(); n++)
        {
            playerDecks[n].Settings(jsPlayers[n]);
            auto sFile = jsPlayers[n].value("file", "");
            if(!sFile.empty() && sFile.find('/') == std::string::npos)
            {
                if(playerDecks[n].Load(sFilesDir + "/" + sFile, sFile) &&
                   jsPlayers[n].value("autostart", false))
                {
                    playerDecks[n].Control("play");
                }
            }
        }
    }
    auto PersistPlayers = [&]()
    {
        json jsPlayers = json::array();
        for(const auto& deck : playerDecks) { jsPlayers.push_back(deck.Persist()); }
        Config::Get().SetValue("players", jsPlayers);
    };

    //---- engine ----
    //IS-09: the network's System API comes first - its ptp domain and announce
    //receipt timeout apply before the clock starts, so the clock does not lock
    //onto the configured domain only to leave it a moment later. No System API
    //(or none that answers within three seconds): the node's own settings.
    nmos::SystemApi systemApi;
    systemApi.Run(Config::Get().GetValue<bool>("nmos.use_system_api", true));
    systemApi.WaitForFirstRound(3000);

    ptp::PtpClient ptpClient;
    //the domain the clock is to run on: the System API's when it gives one
    //(then without auto domain - IS-09 wins), else the configured one
    auto PtpDomain = [&]() -> int
    {
        auto global = systemApi.Current();
        return global && global->nPtpDomain ? *global->nPtpDomain : Config::Get().GetValue<int>("ptp.domain", 0);
    };
    auto ApplySystemPtp = [&](const std::optional<nmos::SystemApi::Global>& global)
    {
        ptpClient.SetAnnounceReceiptTimeout(global && global->nAnnounceReceiptTimeout ? *global->nAnnounceReceiptTimeout : 0);
        if(global && global->nPtpDomain)
        {
            ptpClient.SetAutoDomain(false);
            ptpClient.SetDomain(*global->nPtpDomain);
        }
        else
        {
            //given back: with auto domain the clock stays where it is and
            //moves on its own if that domain falls silent
            bool bAuto = Config::Get().GetValue<bool>("ptp.domain_auto", true);
            ptpClient.SetAutoDomain(bAuto);
            if(!bAuto) { ptpClient.SetDomain(Config::Get().GetValue<int>("ptp.domain", 0)); }
        }
    };
    {
        auto global = systemApi.Current();
        ptpClient.SetAnnounceReceiptTimeout(global && global->nAnnounceReceiptTimeout ? *global->nAnnounceReceiptTimeout : 0);
        ptpClient.SetAutoDomain(!(global && global->nPtpDomain) && Config::Get().GetValue<bool>("ptp.domain_auto", true));
    }
    ptpClient.Run(Interfaces(), PtpDomain());

    TxFanout txFanout;
    RxMixer rxMixer;
    MonitorOut monitor;
    //the speaker receiver's output: a receiver that plays on the speakers of
    //this machine instead of landing on the device channels
    MonitorOut speaker;
    speaker.SetName("speaker");
    speaker.SetChannels(0, 1);
    //the vectors are long-lived (NmosNode holds references); topology changes
    //refill them under the topology mutex while the nmos server is stopped
    std::vector<std::unique_ptr<rtp::RtpSender>> vSenders;
    std::vector<std::unique_ptr<rtp::RtpReceiver>> vReceivers;
    std::vector<std::shared_ptr<TxTap>> vTxTaps;
    std::vector<std::shared_ptr<RxTap>> vRxTaps;
    std::mutex topologyMutex;
    //read-modify-write of the stream arrays in the config (web actions, is-08).
    //never held across ApplyTopology: that waits for the nmos handlers
    std::mutex routeConfigMutex;

    //hand every receiver tap the device channels it feeds. caller holds
    //topologyMutex. maps set in the web ui may overlap: the mixer renders the
    //taps in receiver order, so a later receiver covers an earlier one while
    //it delivers audio (two receivers on one pair work as a fallback)
    auto ApplyRxRoutes = [&]()
    {
        auto jsReceivers = StreamArray("receivers");
        for(size_t n = 0; n < vRxTaps.size(); n++)
        {
            RxTap::Routes vRoutes;
            if(n < jsReceivers.size())
            {
                auto vMap = routing::ReceiverMap(jsReceivers[n], n);
                for(size_t nCh = 0; nCh < vMap.size(); nCh++)
                {
                    for(auto nDevice : vMap[nCh]) { vRoutes.push_back({uint8_t(nCh), uint8_t(nDevice)}); }
                }
            }
            vRxTaps[n]->SetRoutes(std::move(vRoutes));
        }
    };

    auto BuildStreams = [&]()
    {
        //caller holds topologyMutex and has stopped the previous streams
        vSenders.clear();
        vReceivers.clear();
        vTxTaps.clear();
        vRxTaps.clear();

        auto jsSenders = StreamArray("senders");
        auto jsReceivers = StreamArray("receivers");
        for(size_t n = 0; n < jsSenders.size() && n < kMaxStreams; n++)
        {
            vTxTaps.push_back(NewTxTap(routing::SenderMap(jsSenders[n], n)));
            vSenders.push_back(std::make_unique<rtp::RtpSender>(ptpClient));
        }
        for(size_t n = 0; n < jsReceivers.size() && n < kMaxStreams; n++)
        {
            vRxTaps.push_back(std::make_shared<RxTap>(routing::ReceiverMap(jsReceivers[n], n).size()));
            vRxTaps.back()->SetSpeaker(!kGatewayEngine && jsReceivers[n].value("speaker", false));
            vReceivers.push_back(std::make_unique<rtp::RtpReceiver>(ptpClient, *vRxTaps.back()));
        }
        ApplyRxRoutes();
        txFanout.SetTaps(vTxTaps);
        rxMixer.SetTaps(vRxTaps);

        if(!vReceivers.empty())
        {
            vReceivers[0]->SetMonitor(Config::Get().GetValue<int>("receiver.monitor_left", -1),
                                      Config::Get().GetValue<int>("receiver.monitor_right", -1));
        }
        for(size_t n = 0; n < vSenders.size(); n++)
        {
            ApplySender(n, *vSenders[n], vTxTaps[n].get(), sFilesDir);
        }
        LOG_INFO("main") << vSenders.size() << " senders + " << vReceivers.size()
                         << " receivers on " << kChannels << "ch devices";
    };

    auto ApplyMonitor = [&]()
    {
        //the monitor follows ONE receiver: it taps that stream's first two
        //mapped device channels out of the composed render
        auto nStream = size_t(std::max(0, Config::Get().GetValue<int>("monitor.stream", 0)));
        auto jsReceivers = StreamArray("receivers");
        int nLeft = 0, nRight = 1;
        if(nStream < jsReceivers.size())
        {
            //the first two channels of that stream that land on the device
            std::vector<int> vTargets;
            for(const auto& vChannel : routing::ReceiverMap(jsReceivers[nStream], nStream))
            {
                if(!vChannel.empty()) { vTargets.push_back(int(vChannel[0])); }
            }
            if(!vTargets.empty())
            {
                nLeft = vTargets[0];
                nRight = vTargets.size() > 1 ? vTargets[1] : vTargets[0];
            }
        }
        monitor.SetChannels(nLeft, nRight);
        if(Config::Get().GetValue<bool>("monitor.enabled", false))
        {
            monitor.Start(Config::Get().GetValue<std::string>("monitor.device", "default"),
                          Config::Get().GetValue<double>("monitor.gain_db", 0.0));
        }
        else
        {
            monitor.Stop();
        }
    };
    rxMixer.SetMonitor(&monitor);
    rxMixer.SetSpeaker(&speaker);
    ApplyMonitor();

    {
        std::lock_guard<std::mutex> lg(topologyMutex);
        BuildStreams();
    }

    //---- core audio bridge device ----
    //the hidden bridge is the daemon's window onto the visible "AES67" device:
    //its input carries what apps play (-> rtp tx), its output feeds what apps
    //record (<- rtp rx). one io proc serves both directions.
    HalDevice bridge;       //output only: renders received audio (no mic io)
    HalDevice mainDevice;   //property handle for the capture tap
    std::atomic<bool> bDevicesUp{false};
    ChannelMeters outMeters;    //what apps play onto "AES67" (towards the network)
    ChannelMeters inMeters;     //what apps record from "AES67" (from the network)

    auto OpenDevices = [&]() -> bool
    {
        bool bOk = bridge.Open(kDeviceUidBridge) &&
                   bridge.Start([&](const AudioBufferList*, AudioBufferList* pOutput)
                   {
                       if(pOutput && pOutput->mNumberBuffers > 0)
                       {
                           auto& buffer = pOutput->mBuffers[0];
                           size_t nFrames = buffer.mDataByteSize / (kChannels * sizeof(float));
                           rxMixer.Render(static_cast<float*>(buffer.mData), nFrames);
                           inMeters.Feed(static_cast<const float*>(buffer.mData), nFrames);
                       }
                   }, /*bOutputOnly*/ true);
        bOk = bOk && mainDevice.Open(kDeviceUidMain);
        bDevicesUp = bOk;
        if(!bDevicesUp)
        {
            static uint64_t nFailures = 0;      //the 1 Hz retry would spam the log
            if(nFailures++ % 30 == 0)
            {
                LOG_ERROR("main") << "bridge device not found (driver installed? coreaudiod restarted?)";
            }
        }
        else
        {
            LOG_INFO("main") << "attached to " << kDeviceUidBridge;
        }
        return bDevicesUp;
    };
    OpenDevices();

    std::atomic<int> nCapturePath{0};           //0 legacy tap, 1 packed tap, 2 shared ring
    std::atomic<uint64_t> nShmResyncs{0};
    std::mutex captureDiagMutex;
    std::string sCaptureDiag;                   //the driver's own view (guarded)

    //capture drain: pull what apps play on the main device out of the driver
    //via the capture tap property (a plain hal property read - not an input
    //stream, so macos never shows the microphone indicator for us)
    std::thread captureThread([&]()
    {
        //when apps play on the device, the driver tap paces us and the file
        //players are mixed into those frames. with no app running the tap is
        //silent, so the players are paced by a host-clock frame budget
        //(clamped so the tap stays the master whenever it delivers)
        auto tLast = std::chrono::steady_clock::now();
        //gateway: prime the tx rings with a scheduling cushion - rtp stamps are
        //taken at ring read time, so this dwell does not add link latency
        const double dPrime = kGatewayEngine ?
            Config::Get().GetValue<double>("gateway.buffer_ms", 30.0) * 48.0 : 0.0;
        double dBudget = dPrime;
        std::vector<float> vPlayerMix;
        //the players' own outputs next to the device frames (see kAuxChannels)
        std::vector<float> vPlayerOwn;
        auto MixPlayers = [&](float* pFrames, size_t nFrames)
        {
            vPlayerOwn.assign(nFrames * kAuxChannels, 0.0f);
            for(size_t n = 0; n < playerDecks.size(); n++)
            {
                playerDecks[n].Mix(pFrames, vPlayerOwn.data() + n*kPlayerChannels, kAuxChannels, nFrames);
            }
        };
        compat::SetRealtimeThread(kGatewayEngine ? 8'000'000 : 2'000'000);
        uint64_t nNextNs = compat::HostNs();
        //macos tap state
        bool bPacked = false;           //driver offers the packed tap
        uint64_t nSentMask = 0;         //channel selection the driver knows
        auto tDriverCheck = std::chrono::steady_clock::time_point{};
        size_t nIdleReads = 0;          //consecutive reads without frames
        std::vector<float> vWide;       //packed frames spread back onto the 64ch bus
        bool bFlushBacklog = true;      //drop what piled up in the driver while nobody read
        size_t nFlushReads = 0;
        ShmCapture shm;                 //the driver's shared capture ring (fast path)
        uint64_t nShmSeen = 0;          //its write position at the last check
        while(!g_bStop)
        {
            if(kGatewayEngine)
            {
                //absolute pacing: a late wakeup is caught up, not accumulated
                nNextNs += 8'000'000;
                auto nNow = compat::HostNs();
                if(nNow > nNextNs + 500'000'000) { nNextNs = nNow; }    //suspended? resync
                compat::SleepUntilHostNs(nNextNs);
            }
            else
            {
                //drain every 2 ms while apps play - the chunk size is path
                //latency. absolute deadlines keep the read time out of the
                //period; a late read is not caught up, polling faster would
                //not bring frames sooner. idle, 10 ms keeps coreaudiod quiet
                const uint64_t nPeriodNs = shm.IsOpen() ? (nIdleReads > 500 ? 5'000'000 : 1'000'000)
                                                        : (nIdleReads > 100 ? 10'000'000 : 2'000'000);
                nNextNs = std::max(nNextNs + nPeriodNs, compat::HostNs() + 500'000);
                compat::SleepUntilHostNs(nNextNs);
            }
            auto tNow = std::chrono::steady_clock::now();
            dBudget += std::chrono::duration<double>(tNow - tLast).count() * kSampleRate;
            tLast = tNow;
            if(!bDevicesUp) { dBudget = 0.0; bFlushBacklog = true; nFlushReads = 0; continue; }

            bool bPlayers = std::any_of(playerDecks.begin(), playerDecks.end(),
                                        [](const PlayerDeck& deck) { return deck.Playing(); });
            std::vector<uint8_t> vBytes;
            float* pFrames = nullptr;
            size_t nFrames = 0;
            CapturePackedHeader header{};
            if(!kGatewayEngine)
            {
                //the driver can change underneath us (coreaudiod restart,
                //update) - look once a second and repeat the selection then
                uint64_t nMask = txFanout.ChannelMask();
                bool bCheck = tNow - tDriverCheck >= std::chrono::seconds(1);
                if(bCheck)
                {
                    tDriverCheck = tNow;
                    bPacked = mainDevice.HasProperty(kCapturePackedSelector);
                    std::string sDiag = mainDevice.HasProperty(kCaptureDiagSelector) ?
                                        mainDevice.GetStringProperty(kCaptureDiagSelector) : "";
                    bool bOffered = sDiag.rfind("kind=shm", 0) == 0 || sDiag.rfind("kind=file", 0) == 0;
                    //(re)map when the ring is new to us or stands still - after
                    //a coreaudiod restart the driver may have created a new one
                    if(!bOffered) { shm.Close(); }
                    else if(!shm.IsOpen() || shm.Written() == nShmSeen) { shm.Open(); }
                    nShmSeen = shm.Written();
                    txFanout.SetCushion(shm.IsOpen() ? 96 : 144);
                    nCapturePath = shm.IsOpen() ? 2 : bPacked ? 1 : 0;
                    nShmResyncs = shm.Resyncs();
                    std::lock_guard<std::mutex> lg(captureDiagMutex);
                    sCaptureDiag = sDiag;
                }
                if(!shm.IsOpen() && bPacked && (bCheck || nMask != nSentMask))
                {
                    char sMask[32];
                    snprintf(sMask, sizeof(sMask), "%llx", static_cast<unsigned long long>(nMask));
                    mainDevice.SetStringProperty(kCaptureMaskSelector, sMask);
                    nSentMask = nMask;
                }
            }
            if(shm.IsOpen())
            {
                nFrames = shm.Read(vWide);
                pFrames = vWide.data();
            }
            else if(bPacked)
            {
                vBytes = mainDevice.GetDataProperty(kCapturePackedSelector);
                if(vBytes.size() >= sizeof(header))
                {
                    memcpy(&header, vBytes.data(), sizeof(header));
                    if(header.nMagic == kCapturePackedMagic && header.nChannels <= kChannels &&
                       vBytes.size() == sizeof(header) + size_t(header.nFrames) * header.nChannels * sizeof(float))
                    {
                        nFrames = header.nFrames;
                        vWide.assign(nFrames * kChannels, 0.0f);
                        const uint8_t* pSrc = vBytes.data() + sizeof(header);
                        for(size_t nFrame = 0; nFrame < nFrames; nFrame++)
                        {
                            float* pDst = vWide.data() + nFrame*kChannels;
                            for(uint32_t n = 0; n < header.nChannels; n++, pSrc += sizeof(float))
                            {
                                memcpy(pDst + std::min<uint32_t>(header.aChannel[n], kChannels-1), pSrc, sizeof(float));
                            }
                        }
                        pFrames = vWide.data();
                    }
                }
            }
            else
            {
                //older driver: all 64 channels per read
                vBytes = mainDevice.GetDataProperty(kCaptureTapSelector);
                nFrames = vBytes.size() / (kChannels * sizeof(float));
                pFrames = reinterpret_cast<float*>(vBytes.data());
            }
            if(bFlushBacklog && nFrames > 0)
            {
                //the driver keeps up to 1.4 s while no daemon drains it. that
                //is old audio - sending it would only sit in the tap as delay
                //(at most 16 full reads; the shared ring starts at "now" anyway)
                if(shm.IsOpen() || ++nFlushReads > 20) { bFlushBacklog = false; }
                else { nFrames = 0; }
            }
            else if(bFlushBacklog)
            {
                bFlushBacklog = false;      //drained
            }
            nIdleReads = nFrames > 0 ? 0 : nIdleReads + 1;
            if(nFrames > 0)
            {
                dBudget = std::clamp(dBudget - double(nFrames), -4096.0, 4096.0);
                MixPlayers(pFrames, nFrames);
                txFanout.Push(pFrames, vPlayerOwn.data(), nFrames);
                outMeters.Feed(pFrames, nFrames);
                //channels no sender picks up were not fetched - the driver
                //measured them
                if(!shm.IsOpen() && bPacked) { outMeters.FeedPeaks(header.afPeak); }
            }
            else if((bPlayers || kGatewayEngine) && dBudget >= 384.0)
            {
                dBudget = std::min(dBudget, dPrime + 9600.0);
                auto nMix = static_cast<size_t>(std::min(dBudget, 4096.0));
                vPlayerMix.assign(nMix * kChannels, 0.0f);
                MixPlayers(vPlayerMix.data(), nMix);
                txFanout.Push(vPlayerMix.data(), vPlayerOwn.data(), nMix);
                outMeters.Feed(vPlayerMix.data(), nMix);
                if(kGatewayEngine)
                {
                    //no bridge device renders the rx side here - pull the
                    //receivers at the same pace so buffers and meters live
                    static std::vector<float> vRxRender;
                    vRxRender.assign(nMix * kChannels, 0.0f);
                    rxMixer.Render(vRxRender.data(), nMix);
                    inMeters.Feed(vRxRender.data(), nMix);
                }
                dBudget -= double(nMix);
            }
            else if(!bPlayers && !kGatewayEngine)
            {
                dBudget = std::min(dBudget, 0.0);
            }
        }
    });

    std::atomic<bool> bReopenPending{false};
    OnAudioServiceRestarted([&]() { bReopenPending = true; });

    //(no microphone permission needed - capture goes through the driver's
    //tap property, the bridge is output-only, so no orange mic indicator)

    //---- sap: discovery for gear without nmos ----
    rtp::SapService sap;
    sap.Configure(Interfaces(), Config::Get().GetValue<bool>("sap.listen", true),
                  Config::Get().GetValue<bool>("sap.announce", true));
    sap.Start();

    //---- nmos ----
    nmos::NmosNode node(ptpClient, vSenders, vReceivers);
    nmos::NmosNode::Callbacks callbacks;
    //from here on the System API's values go to the clock and the node as they come
    auto ApplySystem = [&](const std::optional<nmos::SystemApi::Global>& global)
    {
        node.SetHeartbeatInterval(global && global->nHeartbeatInterval ? *global->nHeartbeatInterval : 5);
        ApplySystemPtp(global);
    };
    systemApi.SetCallback(ApplySystem);
    ApplySystem(systemApi.Current());
    //what each receiver is connected to, to join again when the interface
    //address changes (index as vReceivers, guarded by topologyMutex)
    std::vector<std::optional<rtp::SdpSession>> vRxSessions;
    auto StartReceiver = [&](size_t n, const rtp::SdpSession& session)
    {
        //a single stream goes to the first interface - unless sap heard it
        //announced on the second network only, then that is where it is
        auto vInterfaces = Interfaces();
        if(session.vLegs.size() == 1)
        {
            auto sHeard = sap.InterfaceFor(session.vLegs[0].sMulticast, session.vLegs[0].nPort);
            if(!sHeard.empty() && sHeard != vInterfaces[0]) { vInterfaces = {sHeard}; }
        }
        vReceivers[n]->Configure(session, vInterfaces,
                                 Config::Get().GetValue<int>("receiver.playout_delay_ms", 20),
                                 [](){ return Config::Get().GetValue<double>("receiver.gain_db", 0.0); });
    };
    callbacks.onReceiver = [&](size_t n, bool bEnable, const std::optional<rtp::SdpSession>& session)
    {
        std::lock_guard<std::mutex> lg(topologyMutex);
        if(n >= vReceivers.size()) { return; }
        if(vRxSessions.size() < vReceivers.size()) { vRxSessions.resize(vReceivers.size()); }
        if(bEnable && session)
        {
            vRxTaps[n]->SetExpectAudio(true);
            vRxSessions[n] = *session;
            StartReceiver(n, *session);
        }
        else
        {
            vRxTaps[n]->SetExpectAudio(false);
            vRxSessions[n].reset();
            vReceivers[n]->Stop();
        }
    };
    callbacks.onSender = [&](size_t n, bool bEnable)
    {
        std::lock_guard<std::mutex> lg(topologyMutex);
        if(n >= vSenders.size()) { return; }
        Config::Get().SetValue("senders." + std::to_string(n) + ".enabled", bEnable);
        ApplySender(n, *vSenders[n], vTxTaps[n].get(), sFilesDir);
        node.BumpVersion();
    };

    //---- is-08 channel mapping ----
    //inputs:  "playout" (the 64 channels apps play to the device) and one per receiver
    //outputs: "record" (the 64 channels apps record from the device) and one per
    //         sender that streams the device. senders take channels from the
    //         playout, the record side takes channels from the receivers.
    auto DeviceSender = [](const json& jsSender) { return jsSender.value("source", "device") == "device"; };
    auto PlayerId = [](size_t n) { return "player-" + std::to_string(n + 1); };
    callbacks.mapping.getIo = [&]() -> json
    {
        auto jsSenders = StreamArray("senders");
        auto jsReceivers = StreamArray("receivers");
        auto Channels = [](size_t nCount)
        {
            json js = json::array();
            for(size_t nCh = 0; nCh < nCount; nCh++)
            {
                json jsChannel;
                jsChannel["label"] = "Ch " + std::to_string(nCh + 1);
                js.push_back(jsChannel);
            }
            return js;
        };
        auto Properties = [](const std::string& sName, const std::string& sDescription)
        {
            json js;
            js["name"] = sName;
            js["description"] = sDescription;
            return js;
        };
        json jsFree;                            //no input constraints anywhere
        jsFree["reordering"] = true;
        jsFree["block_size"] = 1;

        json jsInputs = json::object();
        json jsOutputs = json::object();
        {
            json& jsPlayout = jsInputs[kPlayoutId];
            jsPlayout["properties"] = Properties("Playout", kGatewayEngine
                ? "Player bus of the gateway"
                : "Audio that applications play to the AES67eleven device");
            jsPlayout["parent"]["id"] = nullptr;
            jsPlayout["parent"]["type"] = nullptr;
            jsPlayout["channels"] = Channels(kChannels);
            jsPlayout["caps"] = jsFree;
        }
        //the file players: senders can take them directly, next to (or
        //instead of) their mix onto the device channels
        json jsToSenders = json::array({kPlayoutId});
        for(size_t n = 0; n < playerDecks.size(); n++)
        {
            auto sFile = playerDecks[n].Status().value("file", "");
            json& jsPlayer = jsInputs[PlayerId(n)];
            jsPlayer["properties"] = Properties("Player " + std::to_string(n + 1),
                                                sFile.empty() ? "File player, no file loaded" : "File player: " + sFile);
            jsPlayer["parent"]["id"] = nullptr;
            jsPlayer["parent"]["type"] = nullptr;
            jsPlayer["channels"] = json::array();
            for(const char* sSide : {"L", "R"})
            {
                json jsChannel;
                jsChannel["label"] = sSide;
                jsPlayer["channels"].push_back(jsChannel);
            }
            jsPlayer["caps"] = jsFree;
            jsToSenders.push_back(PlayerId(n));
        }
        jsToSenders.push_back(nullptr);         //channels may stay unrouted
        json jsFromReceivers = json::array();
        for(size_t n = 0; n < jsReceivers.size() && n < node.ReceiverCount(); n++)
        {
            auto sId = routing::StreamId("rx-", jsReceivers[n], n);
            auto sLabel = jsReceivers[n].value("label", "");
            json& jsInput = jsInputs[sId];
            jsInput["properties"] = Properties(sLabel.empty() ? "Receiver " + std::to_string(n + 1) : sLabel,
                                               "Channels received by receiver " + std::to_string(n + 1));
            jsInput["parent"]["id"] = node.ReceiverId(n);
            jsInput["parent"]["type"] = "receiver";
            jsInput["channels"] = Channels(routing::ReceiverMap(jsReceivers[n], n).size());
            jsInput["caps"] = jsFree;
            jsFromReceivers.push_back(sId);
        }
        jsFromReceivers.push_back(nullptr);     //channels may stay unrouted
        {
            json& jsRecord = jsOutputs[kRecordId];
            jsRecord["properties"] = Properties("Record", kGatewayEngine
                ? "Receive bus of the gateway (meters and local monitor)"
                : "Audio that applications record from the AES67eleven device");
            jsRecord["source_id"] = nullptr;
            jsRecord["channels"] = Channels(kChannels);
            jsRecord["caps"]["routable_inputs"] = jsFromReceivers;
        }
        for(size_t n = 0; n < jsSenders.size() && n < node.SenderCount(); n++)
        {
            if(!DeviceSender(jsSenders[n])) { continue; }   //test signals are not mapped
            auto sLabel = jsSenders[n].value("label", "");
            json& jsOutput = jsOutputs[routing::StreamId("tx-", jsSenders[n], n)];
            jsOutput["properties"] = Properties(sLabel.empty() ? "Sender " + std::to_string(n + 1) : sLabel,
                                                "Channels streamed by sender " + std::to_string(n + 1));
            jsOutput["source_id"] = node.SourceId(n);
            jsOutput["channels"] = Channels(routing::SenderMap(jsSenders[n], n).size());
            jsOutput["caps"]["routable_inputs"] = jsToSenders;
        }
        json jsIo;
        jsIo["inputs"] = jsInputs;
        jsIo["outputs"] = jsOutputs;
        return jsIo;
    };
    callbacks.mapping.getMap = [&]() -> json
    {
        std::lock_guard<std::mutex> lg(topologyMutex);
        auto jsSenders = StreamArray("senders");
        auto jsReceivers = StreamArray("receivers");
        auto Entry = [](const json& jsInput, const json& jsIndex)
        {
            json js;
            js["input"] = jsInput;
            js["channel_index"] = jsIndex;
            return js;
        };
        json jsMap = json::object();
        const auto aRecord = routing::BuildRecordMap(jsReceivers);
        const size_t nReceivers = std::min<size_t>(jsReceivers.size(), node.ReceiverCount());
        for(size_t nDevice = 0; nDevice < kChannels; nDevice++)
        {
            const auto& route = aRecord[nDevice];
            jsMap[kRecordId][std::to_string(nDevice)] = route.nReceiver >= 0 && size_t(route.nReceiver) < nReceivers
                ? Entry(routing::StreamId("rx-", jsReceivers[size_t(route.nReceiver)], size_t(route.nReceiver)), route.nChannel)
                : Entry(nullptr, nullptr);
        }
        for(size_t n = 0; n < jsSenders.size() && n < node.SenderCount(); n++)
        {
            if(!DeviceSender(jsSenders[n])) { continue; }
            auto vMap = n < vTxTaps.size() ? vTxTaps[n]->Map() : routing::SenderMap(jsSenders[n], n);
            json& jsOutput = jsMap[routing::StreamId("tx-", jsSenders[n], n)];
            for(size_t nCh = 0; nCh < vMap.size(); nCh++)
            {
                const uint32_t nSrc = vMap[nCh];
                jsOutput[std::to_string(nCh)] =
                    nSrc < kChannels ? Entry(kPlayoutId, nSrc)
                    : nSrc < kBusChannels ? Entry(PlayerId((nSrc - kChannels) / kPlayerChannels),
                                                  (nSrc - kChannels) % kPlayerChannels)
                    : Entry(nullptr, nullptr);
            }
        }
        return jsMap;
    };
    callbacks.mapping.applyMap = [&](const json& jsAction) -> std::string
    {
        //the api has validated the request against getIo; this resolves it
        //onto the streams and commits all of it or nothing
        bool bRecordChanged = false;
        {
            std::lock_guard<std::mutex> cfg(routeConfigMutex);
            std::lock_guard<std::mutex> lg(topologyMutex);
            auto jsSenders = StreamArray("senders");
            auto jsReceivers = StreamArray("receivers");
            auto aRecord = routing::BuildRecordMap(jsReceivers);
            std::map<size_t, std::vector<uint32_t>> mapSenders;     //index -> new map

            for(const auto& [sOutput, jsChannels] : jsAction.items())
            {
                if(sOutput == kRecordId)
                {
                    for(const auto& [sChannel, jsEntry] : jsChannels.items())
                    {
                        auto nDevice = size_t(std::stoul(sChannel));
                        if(nDevice >= kChannels) { return "record has no channel " + sChannel; }
                        if(jsEntry["input"].is_null()) { aRecord[nDevice] = {}; continue; }
                        auto sInput = jsEntry["input"].get<std::string>();
                        auto nIndex = jsEntry["channel_index"].get<size_t>();
                        size_t nReceiver = 0;
                        for(; nReceiver < jsReceivers.size(); nReceiver++)
                        {
                            if(routing::StreamId("rx-", jsReceivers[nReceiver], nReceiver) == sInput) { break; }
                        }
                        if(nReceiver >= jsReceivers.size() ||
                           nIndex >= routing::ReceiverMap(jsReceivers[nReceiver], nReceiver).size())
                        {
                            return "input '" + sInput + "' cannot feed record channel " + sChannel;
                        }
                        aRecord[nDevice] = {int(nReceiver), int(nIndex)};
                    }
                    bRecordChanged = true;
                    continue;
                }
                size_t nSender = 0;
                for(; nSender < jsSenders.size(); nSender++)
                {
                    if(DeviceSender(jsSenders[nSender]) &&
                       routing::StreamId("tx-", jsSenders[nSender], nSender) == sOutput) { break; }
                }
                if(nSender >= jsSenders.size()) { return "unknown output '" + sOutput + "'"; }
                auto it = mapSenders.find(nSender);
                if(it == mapSenders.end())
                {
                    it = mapSenders.emplace(nSender, nSender < vTxTaps.size()
                        ? vTxTaps[nSender]->Map() : routing::SenderMap(jsSenders[nSender], nSender)).first;
                }
                for(const auto& [sChannel, jsEntry] : jsChannels.items())
                {
                    auto nCh = size_t(std::stoul(sChannel));
                    if(nCh >= it->second.size()) { return "output '" + sOutput + "' has no channel " + sChannel; }
                    if(jsEntry["input"].is_null()) { it->second[nCh] = routing::kUnrouted; continue; }
                    auto sInput = jsEntry["input"].get<std::string>();
                    auto nIndex = jsEntry["channel_index"].get<size_t>();
                    uint32_t nSrc = routing::kUnrouted;
                    if(sInput == kPlayoutId && nIndex < kChannels) { nSrc = uint32_t(nIndex); }
                    for(size_t nPlayer = 0; nPlayer < playerDecks.size(); nPlayer++)
                    {
                        if(sInput == PlayerId(nPlayer) && nIndex < kPlayerChannels)
                        {
                            nSrc = uint32_t(kChannels + nPlayer*kPlayerChannels + nIndex);
                        }
                    }
                    if(nSrc == routing::kUnrouted)
                    {
                        return "input '" + sInput + "' cannot feed output '" + sOutput + "'";
                    }
                    it->second[nCh] = nSrc;
                }
            }

            if(bRecordChanged)
            {
                //every device channel has one owner now - overlaps between
                //receiver maps are gone after this
                for(size_t n = 0; n < jsReceivers.size(); n++)
                {
                    auto nChannels = routing::ReceiverMap(jsReceivers[n], n).size();
                    jsReceivers[n]["channel_map"] = routing::ReceiverMapJson(aRecord, n, nChannels);
                    jsReceivers[n]["channels"] = int(nChannels);
                }
                Config::Get().SetValue("receivers", jsReceivers);
                ApplyRxRoutes();
            }
            if(!mapSenders.empty())
            {
                for(const auto& [nSender, vMap] : mapSenders)
                {
                    jsSenders[nSender]["channel_map"] = routing::SenderMapJson(vMap);
                    jsSenders[nSender]["channels"] = int(vMap.size());
                    if(nSender < vTxTaps.size()) { vTxTaps[nSender]->SetMap(vMap); }
                }
                Config::Get().SetValue("senders", jsSenders);
            }
        }
        if(bRecordChanged) { ApplyMonitor(); }     //the monitored receiver's channels may have moved
        return "";
    };

    bool bNmosUp = false;
    if(Config::Get().GetValue<bool>("nmos.enabled", true))
    {
        bNmosUp = node.Start(Config::Get().GetValue<int>("nmos.http_port", 8080), Interfaces(), callbacks);
    }

    //full topology rebuild: nmos server down -> streams rebuilt from config ->
    //nmos back up with fresh resources; orphaned resources are deleted from
    //the registry so controllers do not keep stale entries
    static std::mutex applyTopologyMutex;   //two rapid ui actions must not interleave
    auto ApplyTopology = [&]()
    {
        std::lock_guard<std::mutex> apply(applyTopologyMutex);
        auto sRegistry = node.GetStatusJson().value("registry", "");
        std::set<std::string> setOldIds;
        std::vector<std::pair<std::string, std::string>> vOld;  //type, id
        for(size_t n = 0; n < node.SenderCount(); n++)
        {
            vOld.push_back({"senders", node.SenderId(n)});
            setOldIds.insert(node.SenderId(n));
        }
        for(size_t n = 0; n < node.ReceiverCount(); n++)
        {
            vOld.push_back({"receivers", node.ReceiverId(n)});
            setOldIds.insert(node.ReceiverId(n));
        }

        node.Stop();
        {
            std::lock_guard<std::mutex> lg(topologyMutex);
            for(auto& pSender : vSenders) { pSender->Stop(); }
            for(auto& pTap : vRxTaps) { pTap->Shutdown(); }
            for(auto& pReceiver : vReceivers) { pReceiver->Stop(); }
            BuildStreams();
            vRxSessions.clear();    //the node activates what is still connected
        }
        bNmosUp = false;
        if(Config::Get().GetValue<bool>("nmos.enabled", true))
        {
            bNmosUp = node.Start(Config::Get().GetValue<int>("nmos.http_port", 8080), Interfaces(), callbacks);
        }

        ApplyMonitor();     //the monitored receiver's channels may have moved

        //registry cleanup for removed streams - fire and forget, never block
        //the topology change on a slow/unreachable registry
        if(!sRegistry.empty() && bNmosUp)
        {
            std::set<std::string> setNewIds;
            for(size_t n = 0; n < node.SenderCount(); n++) { setNewIds.insert(node.SenderId(n)); }
            for(size_t n = 0; n < node.ReceiverCount(); n++) { setNewIds.insert(node.ReceiverId(n)); }
            std::vector<std::pair<std::string, std::string>> vRemove;
            for(const auto& [sType, sId] : vOld)
            {
                if(!setNewIds.contains(sId)) { vRemove.push_back({sType, sId}); }
            }
            if(!vRemove.empty())
            {
                std::thread([sRegistry, vRemove]()
                {
                    for(const auto& [sType, sId] : vRemove)
                    {
                        int nStatus = 0;
                        nmos::HttpJson("DELETE", sRegistry + "/x-nmos/registration/v1.3/resource/" + sType + "/" + sId,
                                       nullptr, nStatus);
                        LOG_INFO("main") << "unregistered removed " << sType << " " << sId << " -> " << nStatus;
                    }
                }).detach();
            }
        }
    };

    //---- web ui ----
    auto sWebRoot = Config::Get().GetValue<std::string>("web.webui_path", "webui");
    web::WebServer web;
    auto StatusJson = [&]() -> json
    {
        std::lock_guard<std::mutex> lg(topologyMutex);
        json js;
        js["version"] = APP_VERSION;
        uint64_t nUiStamp = 0;
        for(const char* sFile : {"index.html", "app.js", "style.css"})
        {
            struct stat st{};
            if(stat((sWebRoot + "/" + std::string(sFile)).c_str(), &st) == 0)
            {
                nUiStamp = std::max(nUiStamp, static_cast<uint64_t>(st.st_mtime));
            }
        }
        js["build"] = std::string(__DATE__ " " __TIME__ " ui-") + std::to_string(nUiStamp);
        js["ptp"] = ptpClient.GetStatusJson();
        //stream 0 keeps the existing ui panels alive, the arrays carry them all
        js["sender"] = vSenders.empty() ? json::object() : vSenders[0]->GetStatusJson();
        js["receiver"] = vReceivers.empty() ? json::object() : vReceivers[0]->GetStatusJson();
        js["receiver"]["gain_db"] = Config::Get().GetValue<double>("receiver.gain_db", 0.0);
        js["senders"] = json::array();
        js["receivers"] = json::array();
        const auto jsTxConfig = StreamArray("senders");
        for(size_t n = 0; n < vSenders.size(); n++)
        {
            auto jsSender = vSenders[n]->GetStatusJson();
            jsSender["index"] = n;
            jsSender["id"] = node.SenderCount() > n ? node.SenderId(n) : "";
            jsSender["source_id"] = node.SenderCount() > n ? node.SourceId(n) : "";
            jsSender["flow_id"] = node.SenderCount() > n ? node.FlowId(n) : "";
            jsSender["channel_map"] = routing::SenderMapJson(vTxTaps[n]->Map());
            //the map may have changed since the sender was configured
            if(n < jsTxConfig.size() && jsTxConfig[n].value("source", "device") == "device")
            {
                jsSender["source"] = vTxTaps[n]->Describe();
            }
            jsSender["tap_fill"] = vTxTaps[n]->FillFrames();
            jsSender["tap_underruns"] = vTxTaps[n]->Underruns();
            jsSender["tap_trimmed"] = vTxTaps[n]->Trimmed();
            js["senders"].push_back(jsSender);
        }
        const auto jsRxConfig = StreamArray("receivers");
        for(size_t n = 0; n < vReceivers.size(); n++)
        {
            auto jsReceiver = vReceivers[n]->GetStatusJson();
            jsReceiver["index"] = n;
            jsReceiver["id"] = node.ReceiverCount() > n ? node.ReceiverId(n) : "";
            //channel_map: the first device channel per stream channel (null =
            //not routed); channel_routes: all of them (is-08 allows several)
            jsReceiver["channel_map"] = json::array();
            jsReceiver["channel_routes"] = json::array();
            if(n < jsRxConfig.size())
            {
                for(const auto& vChannel : routing::ReceiverMap(jsRxConfig[n], n))
                {
                    jsReceiver["channel_map"].push_back(vChannel.empty() ? json(nullptr) : json(vChannel[0]));
                    jsReceiver["channel_routes"].push_back(vChannel);
                }
            }
            jsReceiver["tap_fill"] = vRxTaps[n]->DelayFrames();
            jsReceiver["tap_underruns"] = vRxTaps[n]->Underruns();
            js["receivers"].push_back(jsReceiver);
        }
        js["players"] = json::array();
        for(const auto& deck : playerDecks) { js["players"].push_back(deck.Status()); }
        js["config"] = Config::Get().GetJson();
        js["nmos"] = node.GetStatusJson();
        js["nmos"]["system"] = systemApi.GetStatusJson();
        {
            //where the clock's domain comes from: system (IS-09) | auto | manual
            auto global = systemApi.Current();
            js["ptp"]["domain_source"] = global && global->nPtpDomain ? "system"
                                       : Config::Get().GetValue<bool>("ptp.domain_auto", true) ? "auto" : "manual";
        }
        js["sap"] = sap.GetStatusJson();
        js["nmos"]["server_up"] = bNmosUp;      //false = node api port is taken
        js["device"] = {
            {"attached", bDevicesUp.load()},
            {"channels", kChannels},
            {"tx_fill_frames", vTxTaps.empty() ? 0 : vTxTaps[0]->FillFrames()},
            {"tx_underruns", vTxTaps.empty() ? 0 : vTxTaps[0]->Underruns()},
            {"tx_trimmed", vTxTaps.empty() ? 0 : vTxTaps[0]->Trimmed()},
            {"tx_primed", vTxTaps.empty() ? 0 : vTxTaps[0]->Primed()},
            {"rx_fill_frames", vRxTaps.empty() ? 0 : vRxTaps[0]->DelayFrames()},
            {"rx_underruns", vRxTaps.empty() ? 0 : vRxTaps[0]->Underruns()},
            {"clock", bridge.GetStringProperty(kClockSyncSelector)}
        };
        //how the audio apps play reaches us (see the capture drain)
        const int nPath = nCapturePath.load();
        js["device"]["tx_pushed"] = vTxTaps.empty() ? uint64_t(0) : vTxTaps[0]->Pushed();
        js["device"]["capture_path"] = std::string(nPath == 2 ? "shared ring" : nPath == 1 ? "packed tap" : "tap");
        js["device"]["capture_resyncs"] = nShmResyncs.load();
        {
            std::lock_guard<std::mutex> lg(captureDiagMutex);
            js["device"]["capture_driver"] = sCaptureDiag;
        }
        js["monitor"] = monitor.GetStatusJson();
        js["speaker"] = speaker.GetStatusJson();
        if(auto* pIs12 = node.GetIs12()) { js["monitors"] = pIs12->GetMonitorJson(); }
        return js;
    };
    auto Action = [&](const std::string& sAction, const json& jsBody) -> json
    {
        int nPort = Config::Get().GetValue<int>("nmos.http_port", 8080);
        int nStatus = 0;

        if(sAction == "sap-sessions")
        {
            return {{"sessions", sap.GetSessionsJson()}};
        }
        if(sAction == "list-interfaces")
        {
            //selectable interface list for the setup page
            json jsList = json::array();
            ifaddrs* pList = nullptr;
            if(getifaddrs(&pList) == 0)
            {
                std::set<std::string> setSeen;
                for(auto* p = pList; p; p = p->ifa_next)
                {
                    std::string sName = p->ifa_name ? p->ifa_name : "";
                    if(sName.empty() || !setSeen.insert(sName).second) { continue; }
                    for(const char* sSkip : {"lo", "utun", "awdl", "llw", "gif", "stf", "anpi", "bridge", "ap"})
                    {
                        if(sName.rfind(sSkip, 0) == 0) { sName.clear(); break; }
                    }
                    if(sName.empty()) { continue; }
                    jsList.push_back({{"name", sName}, {"ip", compat::InterfaceIp(sName)}});
                }
                freeifaddrs(pList);
            }
            std::sort(jsList.begin(), jsList.end(),
                      [](const json& a, const json& b) { return a["name"] < b["name"]; });
            return {{"interfaces", jsList}};
        }
        if(sAction == "daemon-restart")
        {
            //reply first, then wind down and start again (see the end of main)
            std::thread([]()
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                g_bRestart = 1;
                g_bStop = 1;
            }).detach();
            return {{"ok", true}, {"restarting", true}};
        }

        //---- dynamic stream management ----
        if(sAction == "stream-add")
        {
            auto sType = jsBody.value("type", "receiver");
            const char* sKey = sType == "sender" ? "senders" : "receivers";
            std::unique_lock<std::mutex> cfg(routeConfigMutex);
            auto jsStreams = StreamArray(sKey);
            if(jsStreams.size() >= kMaxStreams) { return {{"error", "stream limit reached"}}; }
            //a receiver that plays on the speakers of this machine. one of
            //them: there is one pair of speakers
            bool bSpeaker = sType == "receiver" && jsBody.value("speaker", false);
            if(bSpeaker)
            {
                if(kGatewayEngine) { return {{"error", "no local audio output on this platform"}}; }
                for(const auto& jsStream : jsStreams)
                {
                    if(jsStream.value("speaker", false)) { return {{"error", "there is a speaker receiver already"}}; }
                }
            }

            size_t nIndex = jsStreams.size();
            //deterministic slot uid: re-creating a removed stream yields the
            //same nmos uuid again, so controller-side saved routes stay valid
            std::set<std::string> setUids;
            for(const auto& jsStream : jsStreams) { setUids.insert(jsStream.value("uid", "")); }
            std::string sUidPrefix = sType == "sender" ? "tx-" : "rx-";
            std::string sUid;
            for(size_t k = 1; ; k++)
            {
                sUid = sUidPrefix + std::to_string(k);
                if(!setUids.count(sUid)) { break; }
            }
            json jsEntry = {{"uid", sUid},
                            {"channels", std::clamp(jsBody.value("channels", 8), 1, int(kMaxStreamChannels))},
                            {"channel_offset", jsBody.value("channel_offset", 0)}};
            //a new stream gets its names once, here. they are stored like any
            //other label and do not follow the device label afterwards
            auto sStreamLabel = jsBody.value("label", "");
            if(sStreamLabel.empty())
            {
                auto sDevice = Config::Get().GetValue<std::string>("device.label", "");
                sStreamLabel = (sDevice.empty() ? "AES67eleven" : sDevice) + " " +
                               (bSpeaker ? std::string("speaker") : sType + " " + std::to_string(nIndex + 1));
            }
            if(jsBody.contains("channel_map")) { jsEntry["channel_map"] = jsBody["channel_map"]; }
            if(sType == "sender")
            {
                jsEntry["enabled"] = jsBody.value("enabled", false);
                jsEntry["source"] = "device";
                jsEntry["label"] = sStreamLabel;
                jsEntry["source_label"] = sStreamLabel + " source";
                jsEntry["flow_label"] = sStreamLabel + " flow";
                jsEntry["bits"] = jsBody.value("bits", 24);
                jsEntry["port"] = 5004;
                jsEntry["packet_time_us"] = 1000;
                jsEntry["payload_type"] = 96;
                jsEntry["multicast_primary"] = jsBody.value("multicast",
                    "239.69.145." + std::to_string(10 + nIndex));
                jsEntry["multicast_secondary"] = "";
                jsEntry["multicast_loop"] = true;
                jsEntry["leg1_enabled"] = true;
                jsEntry["leg2_enabled"] = true;
            }
            else
            {
                jsEntry["label"] = sStreamLabel;
                if(bSpeaker)
                {
                    jsEntry["speaker"] = true;
                    jsEntry["speaker_on"] = true;
                    jsEntry["channels"] = 2;
                    jsEntry["channel_map"] = json::array({nullptr, nullptr});   //not on the device
                }
            }
            jsStreams.push_back(jsEntry);
            Config::Get().SetValue(sKey, jsStreams);
            cfg.unlock();
            ApplyTopology();
            return {{"ok", true}, {"index", nIndex}};
        }
        if(sAction == "stream-remove")
        {
            auto sType = jsBody.value("type", "receiver");
            const char* sKey = sType == "sender" ? "senders" : "receivers";
            {
                std::lock_guard<std::mutex> cfg(routeConfigMutex);
                auto jsStreams = StreamArray(sKey);
                auto nIndex = size_t(jsBody.value("index", -1));
                if(nIndex >= jsStreams.size()) { return {{"error", "unknown stream index"}}; }
                jsStreams.erase(nIndex);
                Config::Get().SetValue(sKey, jsStreams);
            }
            ApplyTopology();
            return {{"ok", true}};
        }
        if(sAction == "stream-map")
        {
            auto sType = jsBody.value("type", "receiver");
            const char* sKey = sType == "sender" ? "senders" : "receivers";
            std::unique_lock<std::mutex> cfg(routeConfigMutex);
            auto jsStreams = StreamArray(sKey);
            auto nIndex = size_t(jsBody.value("index", -1));
            if(nIndex >= jsStreams.size()) { return {{"error", "unknown stream index"}}; }
            if(!jsBody.contains("channel_map") || !jsBody["channel_map"].is_array() ||
               jsBody["channel_map"].empty() || jsBody["channel_map"].size() > kMaxStreamChannels)
            {
                return {{"error", "channel_map array with 1 to 8 entries required"}};
            }
            jsStreams[nIndex]["channel_map"] = jsBody["channel_map"];
            jsStreams[nIndex]["channels"] = int(jsBody["channel_map"].size());
            Config::Get().SetValue(sKey, jsStreams);

            //fast path: nmos keeps running (resource ids are stable, the
            //channel list re-registers asynchronously via the version bump).
            //with an unchanged channel count the stream is re-routed while it
            //runs; otherwise only that stream is rebuilt
            {
                std::lock_guard<std::mutex> lg(topologyMutex);
                if(sType == "sender" && nIndex < vSenders.size())
                {
                    auto vMap = routing::SenderMap(jsStreams[nIndex], nIndex);
                    if(!vTxTaps[nIndex]->SetMap(vMap))
                    {
                        vSenders[nIndex]->Stop();               //stop reader before the tap swap
                        vTxTaps[nIndex] = NewTxTap(vMap);
                        txFanout.SetTaps(vTxTaps);
                        ApplySender(nIndex, *vSenders[nIndex], vTxTaps[nIndex].get(), sFilesDir);
                    }
                }
                else if(sType == "receiver" && nIndex < vReceivers.size())
                {
                    auto nChannels = routing::ReceiverMap(jsStreams[nIndex], nIndex).size();
                    if(nChannels != vRxTaps[nIndex]->Channels())
                    {
                        vReceivers[nIndex]->Stop();             //stop writer before the tap swap
                        vRxTaps[nIndex]->Shutdown();
                        vRxTaps[nIndex] = std::make_shared<RxTap>(nChannels);
                        rxMixer.SetTaps(vRxTaps);
                        vReceivers[nIndex]->SetSink(*vRxTaps[nIndex]);      //object stays - nmos threads hold it
                    }
                    ApplyRxRoutes();
                }
            }
            cfg.unlock();
            //is-08: the map changed outside of the api - same version bumps
            node.MappingChanged(sType == "sender" && nIndex < node.SenderCount()
                                ? std::vector<std::string>{node.SourceId(nIndex)} : std::vector<std::string>{});
            ApplyMonitor();     //the monitored receiver's channels may have moved
            return {{"ok", true}};
        }

        //---- stream-scoped ui actions (default: stream 0) ----
        size_t nStream = size_t(std::max(0, jsBody.value("stream", 0)));
        {
            std::lock_guard<std::mutex> lg(topologyMutex);
            if(sAction == "sender-sdp")
            {
                if(nStream >= vSenders.size()) { return {{"error", "unknown sender"}}; }
                auto session = vSenders[nStream]->DescribeSession();
                if(session.vLegs.empty()) { return {{"error", "sender is not running"}}; }
                auto vIps = vSenders[nStream]->GetSourceIps();
                return {{"sdp", rtp::GenerateSdp(session, vIps.empty() ? "0.0.0.0" : vIps[0], vIps)}};
            }
            if(nStream >= vReceivers.size()) { nStream = 0; }
        }
        if(node.ReceiverCount() == 0) { return {{"error", "no receivers configured"}}; }
        auto sBase = "http://127.0.0.1:" + std::to_string(nPort) +
                     "/x-nmos/connection/v1.1/single/receivers/" +
                     node.ReceiverId(std::min(nStream, node.ReceiverCount()-1)) + "/staged";

        if(sAction == "receiver-connect")
        {
            json jsPatch = {{"master_enable", true}, {"activation", {{"mode", "activate_immediate"}}},
                            {"transport_file", {{"type", "application/sdp"}, {"data", jsBody.value("sdp", "")}}}};
            nmos::HttpJson("PATCH", sBase, &jsPatch, nStatus);
        }
        else if(sAction == "receiver-disconnect")
        {
            json jsPatch = {{"master_enable", false}, {"sender_id", nullptr},
                            {"activation", {{"mode", "activate_immediate"}}}};
            nmos::HttpJson("PATCH", sBase, &jsPatch, nStatus);
        }
        else if(sAction == "nmos-senders")
        {
            //browse every audio sender the registry knows via the is-04 query api
            auto sRegistry = node.GetStatusJson().value("registry", "");
            if(sRegistry.empty()) { return {{"error", "not registered with a registry"}}; }

            auto ParseVersion = [](const std::string& s) -> std::pair<uint64_t, uint64_t>
            {
                auto nColon = s.find(':');
                if(nColon == std::string::npos) { return {0, 0}; }
                return {strtoull(s.c_str(), nullptr, 10), strtoull(s.c_str()+nColon+1, nullptr, 10)};
            };
            auto FetchAll = [&](const std::string& sUrl) -> std::optional<json>
            {
                json jsAll = json::array();
                std::set<std::string> setIds;
                std::string sQuery = sUrl + "?paging.limit=100";
                for(int nPage = 0; nPage < 20; nPage++)
                {
                    auto jsPage = nmos::HttpJson("GET", sQuery, nullptr, nStatus);
                    if(!jsPage || !jsPage->is_array()) { return jsAll.empty() ? std::nullopt : std::optional(jsAll); }
                    std::string sOldest;
                    size_t nNew = 0;
                    for(const auto& js : *jsPage)
                    {
                        auto sVersion = js.value("version", "");
                        if(sOldest.empty() || ParseVersion(sVersion) < ParseVersion(sOldest)) { sOldest = sVersion; }
                        if(setIds.insert(js.value("id", "")).second) { jsAll.push_back(js); nNew++; }
                    }
                    if(jsPage->size() < 100 || nNew == 0 || sOldest.empty()) { break; }
                    sQuery = sUrl + "?paging.limit=100&paging.until=" + sOldest;
                }
                return jsAll;
            };

            auto jsSenders = FetchAll(sRegistry + "/x-nmos/query/v1.3/senders");
            if(!jsSenders)
            {
                return {{"error", "query api not reachable (status " + std::to_string(nStatus) + ")"}};
            }
            auto jsFlows = FetchAll(sRegistry + "/x-nmos/query/v1.3/flows");
            auto jsSources = FetchAll(sRegistry + "/x-nmos/query/v1.3/sources");   //channel layout
            auto jsDevices = FetchAll(sRegistry + "/x-nmos/query/v1.3/devices");

            auto Find = [](const std::optional<json>& jsList, const std::string& sId) -> json
            {
                if(!jsList || !jsList->is_array() || sId.empty()) { return json::object(); }
                for(const auto& js : *jsList)
                {
                    if(js.value("id", "") == sId) { return js; }
                }
                return json::object();
            };
            auto StringOr = [](const json& js, const char* sKey) -> std::string
            {
                return js.contains(sKey) && js[sKey].is_string() ? js[sKey].get<std::string>() : "";
            };

            json jsList = json::array();
            for(const auto& jsSender : *jsSenders)
            {
                auto jsFlow = Find(jsFlows, StringOr(jsSender, "flow_id"));
                auto sFormat = jsFlow.value("format", "");
                if(!sFormat.empty() && sFormat != "urn:x-nmos:format:audio") { continue; }
                bool bActive = true;
                if(jsSender.contains("subscription") && jsSender["subscription"].is_object())
                {
                    bActive = jsSender["subscription"].value("active", true);
                }
                //format details for the browser: channel count lives on the
                //source, bit depth and sample rate on the flow (all optional)
                json jsChannels, jsBits, jsRate;
                auto jsSource = Find(jsSources, StringOr(jsFlow, "source_id"));
                if(jsSource.contains("channels") && jsSource["channels"].is_array())
                {
                    jsChannels = jsSource["channels"].size();
                }
                if(jsFlow.contains("bit_depth") && jsFlow["bit_depth"].is_number())
                {
                    jsBits = jsFlow["bit_depth"];
                }
                if(jsFlow.contains("sample_rate") && jsFlow["sample_rate"].is_object())
                {
                    double dNumerator = jsFlow["sample_rate"].value("numerator", 0.0);
                    double dDenominator = jsFlow["sample_rate"].value("denominator", 1.0);
                    if(dNumerator > 0 && dDenominator > 0) { jsRate = dNumerator / dDenominator; }
                }
                jsList.push_back({
                    {"id", jsSender.value("id", "")},
                    {"label", jsSender.value("label", "")},
                    {"device", Find(jsDevices, StringOr(jsSender, "device_id")).value("label", "")},
                    {"media_type", jsFlow.value("media_type", "")},
                    {"channels", jsChannels},
                    {"bit_depth", jsBits},
                    {"sample_rate", jsRate},
                    {"manifest_href", StringOr(jsSender, "manifest_href")},
                    {"active", bActive},
                    {"is_self", node.SenderIndex(jsSender.value("id", "")) != std::string::npos}
                });
            }
            return {{"senders", jsList}};
        }
        else if(sAction == "nmos-connect")
        {
            auto sSenderId = jsBody.value("sender_id", "");
            auto sManifest = jsBody.value("manifest_href", "");
            if(sManifest.rfind("http://", 0) != 0) { return {{"error", "sender has no usable manifest url"}}; }

            auto sSdp = nmos::HttpText("GET", sManifest, nullptr, nStatus);
            if(!sSdp || nStatus != 200 || sSdp->find("m=audio") == std::string::npos)
            {
                return {{"error", "could not fetch sdp from sender (status " + std::to_string(nStatus) + ")"}};
            }
            json jsPatch = {{"master_enable", true}, {"sender_id", sSenderId},
                            {"activation", {{"mode", "activate_immediate"}}},
                            {"transport_file", {{"type", "application/sdp"}, {"data", *sSdp}}}};
            nmos::HttpJson("PATCH", sBase, &jsPatch, nStatus);
            return {{"status", nStatus}};
        }
        else if(sAction.rfind("player-", 0) == 0)
        {
            auto nPlayer = jsBody.value("player", 0);
            if(nPlayer < 0 || size_t(nPlayer) >= playerDecks.size()) { return {{"error", "no such player"}}; }
            auto& deck = playerDecks[size_t(nPlayer)];
            if(sAction == "player-load")
            {
                auto sFile = jsBody.value("file", "");
                if(sFile.empty() || sFile.find('/') != std::string::npos ||
                   sFile.find("..") != std::string::npos)
                {
                    return {{"error", "bad file name"}};
                }
                if(!deck.Load(sFilesDir + "/" + sFile, sFile))
                {
                    return {{"error", "cannot load " + sFile}};
                }
            }
            else if(sAction == "player-ctrl") { deck.Control(jsBody.value("command", "")); }
            else if(sAction == "player-seek") { deck.Seek(jsBody.value("seconds", 0.0)); }
            else if(sAction == "player-set")  { deck.Settings(jsBody); }
            else { return {{"error", "unknown player action"}}; }
            PersistPlayers();
            return {{"ok", true}};
        }
        else if(sAction == "network-status")
        {
            //static readout - network configuration stays with macos system settings
            json jsIfs = json::array();
            auto vInterfaces = Interfaces();
            const char* ROLES[] = {"amber", "blue"};
            for(size_t nRole = 0; nRole < vInterfaces.size() && nRole < 2; nRole++)
            {
                auto sIp = compat::InterfaceIp(vInterfaces[nRole]);
                jsIfs.push_back({{"role", ROLES[nRole]}, {"interface", vInterfaces[nRole]},
                                 {"link", !sIp.empty()}, {"connection", ""}, {"method", "system"},
                                 {"address", sIp}, {"gateway", ""}});
            }
            return {{"interfaces", jsIfs}};
        }
        else if(sAction == "network-apply")
        {
            return {{"error", "network configuration is managed in macOS system settings"}};
        }
        return {{"status", nStatus}};
    };

    auto MetersJson = [&]() -> json
    {
        std::lock_guard<std::mutex> lg(topologyMutex);
        json jsRx = {-120.0, -120.0}, jsTx = {-120.0, -120.0};
        json jsRxAll = json::array(), jsTxAll = json::array();
        for(auto& pReceiver : vReceivers)
        {
            jsRxAll.push_back({pReceiver->GetMeters().LeftDb(), pReceiver->GetMeters().RightDb()});
        }
        for(auto& pSender : vSenders)
        {
            jsTxAll.push_back({pSender->GetMeters().LeftDb(), pSender->GetMeters().RightDb()});
        }
        if(!jsRxAll.empty()) { jsRx = jsRxAll[0]; }
        if(!jsTxAll.empty()) { jsTx = jsTxAll[0]; }
        return {{"meters", {{"rx", jsRx}, {"tx", jsTx}, {"rx_all", jsRxAll}, {"tx_all", jsTxAll},
                            {"in64", inMeters.Db()}, {"out64", outMeters.Db()}}}};
    };
    web.Start(Config::Get().GetValue<int>("web.port", 8180), sWebRoot, sFilesDir, StatusJson, MetersJson,
              [&](const json& jsChanged)
              {
                  //leg toggles apply live - other sender keys restart that sender
                  auto SenderKey = [](const std::string& sKey, std::string& sSub) -> int
                  {
                      if(sKey.rfind("senders.", 0) != 0) { return -1; }
                      auto nDot = sKey.find('.', 8);
                      if(nDot == std::string::npos) { return -1; }
                      sSub = sKey.substr(nDot+1);
                      return atoi(sKey.c_str()+8);
                  };
                  std::lock_guard<std::mutex> lg(topologyMutex);
                  std::set<size_t> setRestart;
                  bool bMonitorChanged = false;
                  bool bBump = false;
                  for(const auto& [sKey, jsValue] : jsChanged.items())
                  {
                      std::string sSub;
                      int n = SenderKey(sKey, sSub);
                      if(n >= 0 && size_t(n) < vSenders.size())
                      {
                          if(sSub == "leg1_enabled" || sSub == "leg2_enabled")
                          {
                              auto jsStreams = StreamArray("senders");
                              vSenders[size_t(n)]->SetLegEnabled(0, jsStreams[size_t(n)].value("leg1_enabled", true));
                              vSenders[size_t(n)]->SetLegEnabled(1, jsStreams[size_t(n)].value("leg2_enabled", true));
                              bBump = true;
                          }
                          else
                          {
                              setRestart.insert(size_t(n));
                          }
                      }
                      if(sKey.rfind("monitor.", 0) == 0) { bMonitorChanged = true; }
                      if(sKey.rfind("device.", 0) == 0 || sKey.rfind("node.", 0) == 0) { bBump = true; }
                      if(sKey == "receiver.playout_delay_ms")
                      {
                          //the delay is set when a receiver starts: start the
                          //connected ones again (a short gap), the others
                          //pick it up when they connect
                          for(size_t nRx = 0; nRx < vReceivers.size() && nRx < vRxSessions.size(); nRx++)
                          {
                              if(vRxSessions[nRx]) { StartReceiver(nRx, *vRxSessions[nRx]); }
                          }
                      }
                      //the System API's domain wins: the node's own are kept
                      //for when it is gone, they do not move the clock now
                      {
                          auto global = systemApi.Current();
                          bool bSystemDomain = global && global->nPtpDomain;
                          if(sKey == "ptp.domain" && !bSystemDomain) { ptpClient.SetDomain(jsValue.get<int>()); }
                          if(sKey == "ptp.domain_auto" && !bSystemDomain) { ptpClient.SetAutoDomain(jsValue.get<bool>()); }
                      }
                      if(sKey == "nmos.use_system_api") { systemApi.SetEnabled(jsValue.get<bool>()); }
                      if(sKey == "receiver.monitor_left" || sKey == "receiver.monitor_right")
                      {
                          if(!vReceivers.empty())
                          {
                              vReceivers[0]->SetMonitor(Config::Get().GetValue<int>("receiver.monitor_left", -1),
                                                        Config::Get().GetValue<int>("receiver.monitor_right", -1));
                          }
                      }
                  }
                  bool bNetworkChanged = false;
                  for(const auto& [sKey, jsValue] : jsChanged.items())
                  {
                      if(sKey.rfind("network.", 0) == 0) { bNetworkChanged = true; }
                  }
                  if(bNetworkChanged)
                  {
                      //new interface set: restart ptp (amber+blue monitoring) and
                      //every running sender; receivers re-join when their
                      //interface shows a new address, or on the next patch
                      ptpClient.Run(Interfaces(), PtpDomain());
                      for(size_t n = 0; n < vSenders.size(); n++) { setRestart.insert(n); }
                  }
                  for(size_t n : setRestart)
                  {
                      ApplySender(n, *vSenders[n], vTxTaps[n].get(), sFilesDir);
                      bBump = true;
                  }
                  if(bBump) { node.BumpVersion(); }
                  if(bMonitorChanged) { ApplyMonitor(); }
              }, Action);

    //---- 1 Hz housekeeping: clock discipline, bcp-008 status feed ----
    auto HousekeepingLoop = [&]()
    {
    std::vector<std::array<uint64_t, 2>> vLastLost;
    std::vector<uint64_t> vLastLate, vLastPlayed, vLastSent, vLastErrors;
    while(!g_bStop)
    {
        std::this_thread::sleep_for(std::chrono::seconds(1));

        //reattach after a coreaudiod restart, retry while the driver is absent
        if(bReopenPending.exchange(false))
        {
            LOG_WARN("main") << "coreaudiod restarted - reattaching devices";
            bridge.Close();
            mainDevice.Close();
            OpenDevices();
            //the output devices are gone with it as well
            speaker.Stop();         //started again below
            ApplyMonitor();
        }
        else if(!bDevicesUp)
        {
            bridge.Close();
            mainDevice.Close();
            OpenDevices();
        }

        //re-announce when our addresses change (dhcp, dock swap, new site) -
        //otherwise the registry keeps hrefs that no longer exist
        {
            static std::vector<std::string> vLastIps;
            static int nIpTick = 0;
            if(++nIpTick % 5 == 0)
            {
                auto vIps = node.GetHostIps();
                if(vIps != vLastIps)
                {
                    if(!vLastIps.empty())
                    {
                        LOG_INFO("main") << "host addresses changed - re-announcing nmos resources";
                        node.BumpVersion();
                        systemApi.Refresh();    //another network may have another System API, or none
                    }
                    vLastIps = vIps;
                }
            }
        }

        //a stream's sockets belong to the address its interface had when the
        //stream started: a sender goes on sending from the old source address,
        //a receiver has lost its group when the interface went away. open them
        //again as soon as an interface shows an address it did not have before
        //(new network, dhcp change, dock plugged back in)
        {
            static std::map<std::string, std::string> mapLastIp;
            std::string sChanged;
            for(const auto& sInterface : Interfaces())
            {
                auto sIp = compat::InterfaceIp(sInterface);
                auto itLast = mapLastIp.find(sInterface);
                if(itLast != mapLastIp.end() && !sIp.empty() && sIp != itLast->second)
                {
                    sChanged += (sChanged.empty() ? "" : ", ") + sInterface + " " + sIp;
                }
                mapLastIp[sInterface] = sIp;
            }
            if(!sChanged.empty())
            {
                LOG_INFO("main") << "interface address changed (" << sChanged << ") - reopening the streams";
                {
                    std::lock_guard<std::mutex> lg(topologyMutex);
                    for(size_t n = 0; n < vSenders.size(); n++)
                    {
                        ApplySender(n, *vSenders[n], vTxTaps[n].get(), sFilesDir);
                    }
                    for(size_t n = 0; n < vReceivers.size() && n < vRxSessions.size(); n++)
                    {
                        if(vRxSessions[n]) { StartReceiver(n, *vRxSessions[n]); }
                    }
                }
                node.BumpVersion();
            }
        }

        //the speaker receiver's output runs while that receiver is connected
        //and switched on - not all day, these are somebody's speakers
        {
            bool bWanted = false;
            {
                std::lock_guard<std::mutex> lg(topologyMutex);
                auto jsReceivers = StreamArray("receivers");
                for(size_t n = 0; n < vReceivers.size() && n < jsReceivers.size(); n++)
                {
                    bWanted = bWanted || (vRxTaps[n]->IsSpeaker() && jsReceivers[n].value("speaker_on", true) &&
                                          vReceivers[n]->IsRunning());
                }
            }
            auto sDevice = Config::Get().GetValue<std::string>("speaker.device", "builtin");
            auto dGain = Config::Get().GetValue<double>("speaker.gain_db", 0.0);
            static int nRetryIn = 0;    //a device that does not open is tried again every 10 s
            if(!bWanted)
            {
                if(speaker.IsRunning()) { speaker.Stop(); LOG_INFO("speaker") << "off"; }
                nRetryIn = 0;
            }
            else if(!speaker.IsRunning() || speaker.Device() != sDevice)
            {
                if(nRetryIn-- <= 0 && !speaker.Start(sDevice, dGain)) { nRetryIn = 10; }
            }
            else
            {
                speaker.SetGainDb(dGain);
            }
        }

        //sap: announce what is on air, leg by leg - each network gets the plain
        //single-stream sdp of the leg that leaves there (gear that finds
        //streams through sap rarely understands a=group:DUP)
        {
            bool bAnnounce = Config::Get().GetValue<bool>("sap.announce", true);
            sap.Configure(Interfaces(), Config::Get().GetValue<bool>("sap.listen", true), bAnnounce);
            static std::map<std::string, rtp::SapService::Announcement> mapAnnounce;
            std::map<std::string, rtp::SapService::Announcement> mapNow;
            std::lock_guard<std::mutex> lg(topologyMutex);
            //while ptp is away the senders pause and their sdp loses its
            //grandmaster: keep what is announced, only drop stopped senders
            bool bSynced = ptpClient.IsSynced();
            for(size_t n = 0; bAnnounce && n < vSenders.size(); n++)
            {
                if(!vSenders[n]->IsRunning()) { continue; }
                auto sPrefix = "tx" + std::to_string(n) + "/";
                if(!bSynced)
                {
                    for(const auto& [sKey, announcement] : mapAnnounce)
                    {
                        if(sKey.rfind(sPrefix, 0) == 0) { mapNow[sKey] = announcement; }
                    }
                    continue;
                }
                auto session = vSenders[n]->DescribeSession();
                for(const auto& leg : session.vLegs)
                {
                    for(const auto& sInterface : Interfaces())
                    {
                        if(leg.sSourceFilter.empty() || compat::InterfaceIp(sInterface) != leg.sSourceFilter) { continue; }
                        auto single = session;
                        single.vLegs = {leg};
                        single.vLegs[0].sMid.clear();
                        mapNow[sPrefix + sInterface] = {sInterface, rtp::GenerateSdp(single, leg.sSourceFilter, {leg.sSourceFilter})};
                        break;
                    }
                }
            }
            mapAnnounce = mapNow;
            sap.SetAnnouncements(mapAnnounce);
        }

        if(!bNmosUp && Config::Get().GetValue<bool>("nmos.enabled", true))
        {
            bNmosUp = node.Start(Config::Get().GetValue<int>("nmos.http_port", 8080), Interfaces(), callbacks);
            if(bNmosUp) { LOG_INFO("main") << "nmos server started (port was busy at launch)"; }
        }

        //retry senders that are enabled but not running (e.g. their interface
        //was unplugged at start and came back)
        static int nRetryTick = 0;
        if(++nRetryTick % 10 == 0)
        {
            std::lock_guard<std::mutex> lg(topologyMutex);
            auto jsSenders = StreamArray("senders");
            for(size_t n = 0; n < vSenders.size() && n < jsSenders.size(); n++)
            {
                if(jsSenders[n].value("enabled", false) && !vSenders[n]->IsRunning())
                {
                    ApplySender(n, *vSenders[n], vTxTaps[n].get(), sFilesDir);
                }
            }
        }

        //discipline the driver clock with the current ptp mapping
        if(bDevicesUp)
        {
            auto mapping = ptpClient.GetMapping();
            auto nRatePpb = static_cast<long long>((mapping.dRate - 1.0) * 1e9);
            std::ostringstream ss;
            ss << nRatePpb << " " << (mapping.bLocked ? 1 : 0);
            bridge.SetStringProperty(kClockSyncSelector, ss.str());
        }

        std::lock_guard<std::mutex> lg(topologyMutex);
        vLastLost.resize(vReceivers.size(), {0, 0});
        vLastLate.resize(vReceivers.size(), 0);
        vLastPlayed.resize(vReceivers.size(), 0);
        vLastSent.resize(vSenders.size(), 0);
        vLastErrors.resize(vSenders.size(), 0);

        auto* pIs12 = node.GetIs12();
        if(!pIs12) { continue; }

        //sync domain (all monitors)
        bool bSynced = ptpClient.IsSynced();
        auto sGm = ptpClient.GrandmasterId();
        pIs12->SetSyncSource(sGm.empty() ? std::nullopt : std::optional(sGm));
        int nSync = sGm.empty() ? 0 : (bSynced ? 1 : 3);
        for(size_t n = 0; n < vReceivers.size(); n++)
        {
            pIs12->UpdateReceiverDomain(n, nmos::Is12Server::SYNC, nSync, bSynced || sGm.empty() ? "" : "not locked to ptp");
        }
        for(size_t n = 0; n < vSenders.size(); n++)
        {
            pIs12->UpdateSenderDomain(n, nmos::Is12Server::SYNC, nSync, bSynced || sGm.empty() ? "" : "not locked to ptp");
        }

        //receiver path + stream per stream
        for(size_t n = 0; n < vReceivers.size(); n++)
        {
            auto& receiver = *vReceivers[n];
            auto jsRx = receiver.GetStatusJson();
            if(!receiver.IsRunning())
            {
                pIs12->UpdateReceiverDomain(n, nmos::Is12Server::PATH, 0, "");
                pIs12->UpdateReceiverDomain(n, nmos::Is12Server::STREAM, 0, "");
                continue;
            }
            if(!receiver.IsReceiving())
            {
                pIs12->UpdateReceiverDomain(n, nmos::Is12Server::PATH, 3, "no rtp packets arriving");
                continue;
            }
            auto nPlayed = jsRx.value("played", 0ULL);
            if(nPlayed < vLastPlayed[n]) { vLastPlayed[n] = 0; }    //receiver was reconfigured
            pIs12->UpdateReceiverDomain(n, nmos::Is12Server::PATH, 1, "");
            pIs12->UpdateReceiverDomain(n, nmos::Is12Server::STREAM,
                nPlayed > vLastPlayed[n] ? 1 : 2, nPlayed > vLastPlayed[n] ? "" : "no audio decoded");
            vLastPlayed[n] = nPlayed;

            bool bPrimary = false, bSecondary = true;
            const auto& jsLegs = jsRx["legs"];
            for(size_t nLeg = 0; nLeg < jsLegs.size() && nLeg < 2; nLeg++)
            {
                auto nLost = receiver.LostPackets(nLeg);
                if(nLost < vLastLost[n][nLeg]) { vLastLost[n][nLeg] = 0; }
                if(nLost > vLastLost[n][nLeg])
                {
                    pIs12->AddReceiverLost(n, jsLegs[nLeg].value("interface", "leg"+std::to_string(nLeg)),
                                           nLost - vLastLost[n][nLeg]);
                    vLastLost[n][nLeg] = nLost;
                }
                if(nLeg == 0) { bPrimary = jsLegs[nLeg].value("active", false); }
                else          { bSecondary = jsLegs[nLeg].value("active", false); }
            }
            int nLink = (bPrimary && bSecondary) ? 1 : ((bPrimary || bSecondary) ? 2 : 3);
            pIs12->UpdateReceiverDomain(n, nmos::Is12Server::LINK, nLink,
                nLink == 1 ? "" : (nLink == 2 ? "one leg down" : "all legs down"));

            auto nLate = receiver.LatePackets();
            if(nLate < vLastLate[n]) { vLastLate[n] = 0; }
            if(nLate > vLastLate[n])
            {
                pIs12->AddReceiverLate(n, nLate - vLastLate[n]);
                vLastLate[n] = nLate;
            }
        }

        //sender path + essence per stream
        for(size_t n = 0; n < vSenders.size(); n++)
        {
            auto& sender = *vSenders[n];
            auto jsTx = sender.GetStatusJson();
            if(!sender.IsRunning())
            {
                pIs12->UpdateSenderDomain(n, nmos::Is12Server::PATH, 0, "");
                pIs12->UpdateSenderDomain(n, nmos::Is12Server::STREAM, 0, "");
                continue;
            }
            if(jsTx.value("waiting_for_ptp", false))
            {
                pIs12->UpdateSenderDomain(n, nmos::Is12Server::PATH, 3, "waiting for ptp lock");
                continue;
            }
            auto nSent = jsTx.value("packets_sent", 0ULL);
            if(nSent < vLastSent[n]) { vLastSent[n] = 0; }          //sender was reconfigured
            pIs12->UpdateSenderDomain(n, nmos::Is12Server::PATH, nSent > vLastSent[n] ? 1 : 3,
                                      nSent > vLastSent[n] ? "" : "transmission stalled");
            vLastSent[n] = nSent;
            pIs12->UpdateSenderDomain(n, nmos::Is12Server::STREAM, sender.IsSendingAudio() ? 1 : 2,
                                      sender.IsSendingAudio() ? "" : "source exhausted");
            auto nErrors = jsTx.value("send_errors", 0ULL);
            if(nErrors < vLastErrors[n]) { vLastErrors[n] = 0; }
            if(nErrors > vLastErrors[n])
            {
                pIs12->AddSenderErrors(n, "socket_errors", nErrors - vLastErrors[n]);
                vLastErrors[n] = nErrors;
            }
        }
    }

    };

    //menu bar app: engine threads keep running, the main thread hosts the
    //status item; quitting from the menu (or SIGTERM) winds everything down
    auto MenuStatus = [&]() -> std::string
    {
        size_t nRxActive = 0, nTxActive = 0, nRx = 0, nTx = 0;
        {
            std::lock_guard<std::mutex> lg(topologyMutex);
            nRx = vReceivers.size();
            nTx = vSenders.size();
            for(auto& pReceiver : vReceivers) { if(pReceiver->IsReceiving()) { nRxActive++; } }
            for(auto& pSender : vSenders) { if(pSender->IsRunning()) { nTxActive++; } }
        }
        char buffer[128];
        snprintf(buffer, sizeof(buffer), "PTP %s · TX %zu/%zu · RX %zu/%zu",
                 ptpClient.IsSynced() ? "locked" : "–", nTxActive, nTx, nRxActive, nRx);
        return buffer;
    };
    std::thread housekeeping([&]() { HousekeepingLoop(); StopMenuBar(); });
    RunMenuBar([]() { g_bStop = 1; }, MenuStatus);
    housekeeping.join();

    LOG_INFO("main") << "shutting down";
    systemApi.Stop();   //its callback reaches into the clock and the node
    if(captureThread.joinable()) { captureThread.join(); }
    web.Stop();
    node.Stop();
    sap.Stop();     //withdraws our announcements while the streams still run
    for(auto& pSender : vSenders) { pSender->Stop(); }
    for(auto& pTap : vRxTaps) { pTap->Shutdown(); }     //unblocks stuck playout writes
    for(auto& pReceiver : vReceivers) { pReceiver->Stop(); }
    monitor.Stop();
    speaker.Stop();
    bridge.Close();
    mainDevice.Close();
    ptpClient.Stop();

    if(g_bRestart && g_argv)
    {
        LOG_INFO("main") << "restarting";
#ifdef __APPLE__
        //under launchd leave with a failure code and let KeepAlive start a
        //fresh process: after an exec the pid stays, and macos then never
        //places the menu bar item again (frame 0x0, no icon)
        if(const char* sService = getenv("XPC_SERVICE_NAME"); sService && strcmp(sService, "com.aes67vsc.daemon") == 0)
        {
            return 75;
        }
#endif
        execv(g_argv[0], g_argv);
    }
    return 0;
}
