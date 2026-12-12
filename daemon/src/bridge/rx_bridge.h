#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>
#include "audio/sink.h"
#ifdef __APPLE__
#include "coreaudio/monitor_out.h"
#else
#include "linux/monitor_out.h"
#endif
#include "coreaudio/spsc_ring.h"
#include "driver_iface.h"

namespace aes67vsc
{
    /** One receiver's landing zone on "AES67 In": a list of routes (stream
    *   channel -> device channel, arbitrary matrix routing). The routes can
    *   change while audio runs (IS-08). The receiver's playout loop writes
    *   blocking (that backpressure paces it); the mixer's render pass pops
    *   and scatters the slice.
    **/
    class RxTap : public pan::audio::Sink
    {
        public:
            struct Route { uint8_t nStream; uint8_t nDevice; };
            using Routes = std::vector<Route>;

            explicit RxTap(size_t nChannels) :
                m_nWidth(std::clamp<size_t>(nChannels, 1, kMaxStreamChannels)),
                m_ring(8192, m_nWidth),
                m_pRoutes(std::make_shared<const Routes>())
            {}

            //--- receiver side (audio::Sink) ---
            bool Write(const float* pInterleaved, size_t nFrames, size_t nChannels, double dGainDb) override
            {
                const size_t nWidth = m_nWidth;
                m_nStreamChannels.store(nChannels, std::memory_order_relaxed);
                float fGain = static_cast<float>(std::pow(10.0, dGainDb/20.0));
                if(m_vScratch.size() < nFrames*nWidth) { m_vScratch.resize(nFrames*nWidth); }
                size_t nCopy = std::min(nChannels, nWidth);
                for(size_t nFrame = 0; nFrame < nFrames; nFrame++)
                {
                    float* pOut = m_vScratch.data() + nFrame*nWidth;
                    const float* pIn = pInterleaved + nFrame*nChannels;
                    size_t nCh = 0;
                    for(; nCh < nCopy; nCh++) { pOut[nCh] = pIn[nCh] * fGain; }
                    for(; nCh < nWidth; nCh++) { pOut[nCh] = 0.f; }
                }

                //block until there is room - the render pass drains at the ptp
                //rate. bounded so a detached device cannot deadlock the playout
                size_t nPushed = 0;
                for(int nWait = 0; m_bRun.load(std::memory_order_relaxed) && nWait < 1250; nWait++)
                {
                    nPushed += m_ring.PushFrames(m_vScratch.data() + nPushed*nWidth, nFrames - nPushed);
                    if(nPushed >= nFrames) { return true; }
                    std::this_thread::sleep_for(std::chrono::microseconds(200));
                }
                return false;
            }

            long DelayFrames() override { return static_cast<long>(m_ring.FillFrames()); }
            uint64_t Underruns() const override { return m_nUnderruns.load(); }

            //--- render side ---
            /** pop up to nFrames of this slice and scatter onto the device
            *   buffer. a speaker tap adds its first two channels to pSpeaker
            *   (stereo, interleaved) as well; a mono stream goes to both sides **/
            void Render(float* pDeviceFrames, size_t nFrames, float* pSpeaker = nullptr)
            {
                auto pRoutes = std::atomic_load(&m_pRoutes);
                const bool bSpeaker = pSpeaker && m_bSpeaker.load(std::memory_order_relaxed);
                const size_t nRight = m_nWidth > 1 && m_nStreamChannels.load(std::memory_order_relaxed) > 1 ? 1 : 0;
                float aFrame[kMaxStreamChannels];
                for(size_t nFrame = 0; nFrame < nFrames; nFrame++)
                {
                    if(m_ring.PopFrames(aFrame, 1) < 1)
                    {
                        if(nFrame == 0 && m_bExpectAudio.load(std::memory_order_relaxed)) { m_nUnderruns++; }
                        return;     //rest of the slice stays silent (pre-zeroed)
                    }
                    float* pOut = pDeviceFrames + nFrame*kChannels;
                    for(const auto& route : *pRoutes)
                    {
                        pOut[route.nDevice] = aFrame[route.nStream];
                    }
                    if(bSpeaker)
                    {
                        pSpeaker[nFrame*2] += aFrame[0];
                        pSpeaker[nFrame*2+1] += aFrame[nRight];
                    }
                }
            }

            /** this receiver plays on the local speakers **/
            void SetSpeaker(bool bSpeaker) { m_bSpeaker.store(bSpeaker); }
            bool IsSpeaker() const { return m_bSpeaker.load(std::memory_order_relaxed); }

            void SetExpectAudio(bool bExpect) { m_bExpectAudio.store(bExpect); }
            void Shutdown() { m_bRun.store(false); }
            size_t Channels() const { return m_nWidth; }
            /** the device channels this tap feeds **/
            void SetRoutes(Routes vRoutes)
            {
                vRoutes.erase(std::remove_if(vRoutes.begin(), vRoutes.end(), [this](const Route& route)
                {
                    return route.nStream >= m_nWidth || route.nDevice >= kChannels;
                }), vRoutes.end());
                std::atomic_store(&m_pRoutes, std::shared_ptr<const Routes>(
                    std::make_shared<const Routes>(std::move(vRoutes))));
            }

        private:
            const size_t m_nWidth;          //stream channels
            SpscRing m_ring;
            std::shared_ptr<const Routes> m_pRoutes;
            std::vector<float> m_vScratch;
            std::atomic<bool> m_bRun{true};
            std::atomic<bool> m_bExpectAudio{false};
            std::atomic<bool> m_bSpeaker{false};
            std::atomic<size_t> m_nStreamChannels{2};   //of the stream last written
            std::atomic<uint64_t> m_nUnderruns{0};
    };

    /** Composes the live receiver slices into the 64ch render buffer and feeds
    *   the local monitor and the speaker output. The io proc walks an immutable snapshot swapped
    *   atomically on topology changes.
    **/
    class RxMixer
    {
        public:
            using Taps = std::vector<std::shared_ptr<RxTap>>;

            RxMixer() : m_pTaps(std::make_shared<const Taps>()) {}

            void SetTaps(Taps vTaps)
            {
                std::atomic_store(&m_pTaps, std::shared_ptr<const Taps>(
                    std::make_shared<const Taps>(std::move(vTaps))));
            }

            //render io proc: fill the device buffer from every tap
            void Render(float* pDeviceFrames, size_t nFrames)
            {
                memset(pDeviceFrames, 0, nFrames * kChannels * sizeof(float));
                auto pTaps = std::atomic_load(&m_pTaps);
                //speaker receivers do not land on the device: they are summed
                //onto a stereo bus of their own (preallocated - this is the io proc)
                auto* pSpeakerOut = m_pSpeaker.load(std::memory_order_relaxed);
                float* pSpeaker = pSpeakerOut && nFrames*2 <= m_vSpeaker.size() ? m_vSpeaker.data() : nullptr;
                if(pSpeaker) { memset(pSpeaker, 0, nFrames * 2 * sizeof(float)); }
                bool bSpeakerTap = false;
                for(const auto& pTap : *pTaps)
                {
                    pTap->Render(pDeviceFrames, nFrames, pSpeaker);
                    bSpeakerTap = bSpeakerTap || pTap->IsSpeaker();
                }
                if(pSpeaker && bSpeakerTap) { pSpeakerOut->Feed(pSpeaker, 2, nFrames); }
                if(auto* pMonitor = m_pMonitor.load(std::memory_order_relaxed))
                {
                    pMonitor->Feed(pDeviceFrames, kChannels, nFrames);
                }
            }

            void SetMonitor(MonitorOut* pMonitor) { m_pMonitor.store(pMonitor); }
            void SetSpeaker(MonitorOut* pSpeaker) { m_pSpeaker.store(pSpeaker); }

        private:
            std::shared_ptr<const Taps> m_pTaps;
            std::atomic<MonitorOut*> m_pMonitor{nullptr};
            std::atomic<MonitorOut*> m_pSpeaker{nullptr};
            std::vector<float> m_vSpeaker = std::vector<float>(16384 * 2);
    };
}
