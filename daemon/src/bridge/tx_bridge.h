#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>
#include "audio/sources.h"
#include "coreaudio/spsc_ring.h"
#include "driver_iface.h"
#include "routing.h"

namespace aes67vsc
{
    /** One sender's pick of the capture device: an arbitrary channel map
    *   (stream channel i <- device channel map[i], or unrouted = silence)
    *   out of "AES67 Out". An index past the device channels takes a file
    *   player's own output. The map can change while audio runs (IS-08). The
    *   capture drain pushes via the fanout, the sender's ptp-paced loop pulls
    *   through the audio::Source interface. Both sides tick on the
    *   ptp-disciplined device clock, but the drain delivers in chunks whose
    *   size and timing depend on the host (a hal property read through
    *   coreaudiod takes anything from under 1 ms to 10 ms) - the cushion
    *   absorbs that.
    **/
    class TxTap : public pan::audio::Source
    {
        public:
            explicit TxTap(std::vector<uint32_t> vMap) :
                m_nCount(SanitizeMap(vMap).size()),
                m_ring(8192, m_nCount),
                m_vSlice(256 * m_nCount)
            {
                StoreMap(vMap);
            }

            //--- producer side (capture drain thread) ---
            /** pAuxFrames: the players' outputs, kAuxChannels per frame (may be null) **/
            void Push(const float* pDeviceFrames, const float* pAuxFrames, size_t nFrames)
            {
                const size_t nCount = m_nCount;
                uint32_t aMap[kMaxStreamChannels];
                for(size_t nCh = 0; nCh < nCount; nCh++) { aMap[nCh] = m_aMap[nCh].load(std::memory_order_relaxed); }
                const size_t nCushion = m_nCushion.load(std::memory_order_relaxed);
                const size_t nBefore = m_ring.FillFrames();
                if(nCushion > 0)
                {
                    if(nBefore == 0)
                    {
                        //the reader ran dry (or audio just started): lead with
                        //silence, so the next late chunk finds frames left.
                        //each dry run adds one cushion - the ring grows to
                        //whatever the delivery jitter of this host needs
                        std::fill(m_vSlice.begin(), m_vSlice.end(), 0.0f);
                        for(size_t nDone = 0; nDone < nCushion;)
                        {
                            size_t nChunk = std::min(nCushion - nDone, m_vSlice.size()/nCount);
                            m_ring.PushFrames(m_vSlice.data(), nChunk);
                            nDone += nChunk;
                        }
                        m_nPrimed++;
                        m_nTrough = SIZE_MAX;
                        m_nWindow = 0;
                    }
                    else
                    {
                        m_nTrough = std::min(m_nTrough, nBefore);
                    }
                }
                for(size_t nDone = 0; nDone < nFrames;)
                {
                    size_t nChunk = std::min(nFrames - nDone, m_vSlice.size()/nCount);
                    for(size_t nFrame = 0; nFrame < nChunk; nFrame++)
                    {
                        const float* pSrc = pDeviceFrames + (nDone+nFrame)*kChannels;
                        const float* pAux = pAuxFrames ? pAuxFrames + (nDone+nFrame)*kAuxChannels : nullptr;
                        float* pDst = m_vSlice.data() + nFrame*nCount;
                        for(size_t nCh = 0; nCh < nCount; nCh++)
                        {
                            const uint32_t nSrc = aMap[nCh];
                            pDst[nCh] = nSrc < kChannels ? pSrc[nSrc]
                                      : (nSrc < kBusChannels && pAux) ? pAux[nSrc - kChannels] : 0.0f;
                        }
                    }
                    m_nPushed += m_ring.PushFrames(m_vSlice.data(), nChunk);
                    nDone += nChunk;
                }
                //hard bound on the latency. the ring dwell does not add link
                //latency, rtp timestamps are taken at read time
                size_t nMax = m_nMaxFill.load(std::memory_order_relaxed);
                if(m_ring.FillFrames() > nMax)
                {
                    m_nTrimmed += m_ring.DropFrames(m_ring.FillFrames() - nMax);
                    m_nTrough = SIZE_MAX;
                    m_nWindow = 0;
                }
                else if(nCushion > 0)
                {
                    //give latency back once it is provably not needed: when the
                    //ring never dropped below cushion + 1 ms for a whole window,
                    //discard the surplus in one go (one click instead of a
                    //permanently longer path after a single stall)
                    m_nWindow += nFrames;
                    if(m_nWindow >= kTroughWindowFrames)
                    {
                        if(m_nTrough != SIZE_MAX && m_nTrough > nCushion + kTroughSlackFrames)
                        {
                            m_nTrimmed += m_ring.DropFrames(m_nTrough - nCushion);
                        }
                        m_nTrough = SIZE_MAX;
                        m_nWindow = 0;
                    }
                }
            }

            //--- sender side (audio::Source) ---
            bool Read(float* pInterleaved, size_t nFrames) override
            {
                const size_t nCount = m_nCount;
                size_t nGot = m_ring.PopFrames(pInterleaved, nFrames);
                if(nGot < nFrames)
                {
                    memset(pInterleaved + nGot*nCount, 0, (nFrames-nGot)*nCount*sizeof(float));
                    m_nUnderruns++;
                }
                return true;    //the device is live essence even when silent
            }

            std::string Describe() const override
            {
                std::string s = "AES67 Out ch";
                for(auto nCh : Map())
                {
                    s += nCh < kChannels ? " " + std::to_string(nCh+1)
                       : nCh < kBusChannels ? " P" + std::to_string((nCh-kChannels)/kPlayerChannels + 1) +
                                              ((nCh-kChannels) % kPlayerChannels == 0 ? "L" : "R")
                       : " -";
                }
                return s;
            }
            size_t Channels() const override { return m_nCount; }

            std::vector<uint32_t> Map() const
            {
                std::vector<uint32_t> vMap(m_nCount);
                for(size_t nCh = 0; nCh < m_nCount; nCh++) { vMap[nCh] = m_aMap[nCh].load(std::memory_order_relaxed); }
                return vMap;
            }
            /** re-route while audio runs. The channel count is fixed for the
            *   life of the tap (the sender's rtp format depends on it). **/
            bool SetMap(const std::vector<uint32_t>& vMap)
            {
                if(vMap.size() != m_nCount) { return false; }
                StoreMap(vMap);
                return true;
            }
            void SetMaxFill(size_t nFrames) { m_nMaxFill = nFrames; }
            /** frames the ring should still hold when the next chunk arrives.
            *   0 = off: the producer delivers evenly (gateway, self paced). **/
            void SetCushion(size_t nFrames) { m_nCushion = nFrames; }
            uint64_t Primed() const { return m_nPrimed.load(); }
            uint64_t Pushed() const { return m_nPushed.load(); }
            uint64_t Underruns() const { return m_nUnderruns.load(); }
            uint64_t Trimmed() const { return m_nTrimmed.load(); }
            size_t FillFrames() const { return m_ring.FillFrames(); }

        private:
            static std::vector<uint32_t>& SanitizeMap(std::vector<uint32_t>& vMap)
            {
                if(vMap.empty()) { vMap = {0, 1}; }
                if(vMap.size() > kMaxStreamChannels) { vMap.resize(kMaxStreamChannels); }
                return vMap;
            }
            void StoreMap(const std::vector<uint32_t>& vMap)
            {
                for(size_t nCh = 0; nCh < m_nCount; nCh++)
                {
                    m_aMap[nCh].store(vMap[nCh] < kBusChannels ? vMap[nCh] : routing::kUnrouted,
                                      std::memory_order_relaxed);
                }
            }

            const size_t m_nCount;
            //stream ch i <- bus ch map[i] (device, then players), routing::kUnrouted = silence
            std::array<std::atomic<uint32_t>, kMaxStreamChannels> m_aMap{};
            SpscRing m_ring;
            std::vector<float> m_vSlice;    //io-proc scratch, no allocation in Push
            std::atomic<uint64_t> m_nUnderruns{0};
            std::atomic<uint64_t> m_nTrimmed{0};
            std::atomic<uint64_t> m_nPrimed{0};
            std::atomic<uint64_t> m_nPushed{0};     //frames taken from the producer
            std::atomic<size_t> m_nMaxFill{4*48 + 256};
            std::atomic<size_t> m_nCushion{0};
            //producer side only
            static constexpr size_t kTroughWindowFrames = 20 * 48000;
            static constexpr size_t kTroughSlackFrames = 48;
            size_t m_nTrough = SIZE_MAX;    //lowest fill seen right before a push
            size_t m_nWindow = 0;           //frames pushed in the current window
    };

    /** The live set of capture taps. The io proc walks an immutable snapshot
    *   that topology changes swap atomically - taps can come and go at runtime
    *   without locks on the audio path.
    **/
    class TxFanout
    {
        public:
            using Taps = std::vector<std::shared_ptr<TxTap>>;

            TxFanout() : m_pTaps(std::make_shared<const Taps>()) {}

            void SetTaps(Taps vTaps)
            {
                std::atomic_store(&m_pTaps, std::shared_ptr<const Taps>(
                    std::make_shared<const Taps>(std::move(vTaps))));
            }

            void SetCushion(size_t nFrames)
            {
                auto pTaps = std::atomic_load(&m_pTaps);
                for(const auto& pTap : *pTaps) { pTap->SetCushion(nFrames); }
            }

            //device channels any tap picks up (bit n = channel n)
            uint64_t ChannelMask() const
            {
                uint64_t nMask = 0;
                auto pTaps = std::atomic_load(&m_pTaps);
                for(const auto& pTap : *pTaps)
                {
                    for(auto nCh : pTap->Map())
                    {
                        if(nCh < kChannels) { nMask |= 1ull << nCh; }
                    }
                }
                return nMask;
            }

            //io proc: distribute the device frames to every tap
            void Push(const float* pDeviceFrames, const float* pAuxFrames, size_t nFrames)
            {
                auto pTaps = std::atomic_load(&m_pTaps);
                for(const auto& pTap : *pTaps) { pTap->Push(pDeviceFrames, pAuxFrames, nFrames); }
            }

        private:
            std::shared_ptr<const Taps> m_pTaps;
    };
}
