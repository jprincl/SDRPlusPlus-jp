#pragma once
#include <dsp/processor.h>
#include <dsp/stream.h>
#include <dsp/types.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <vector>

namespace neural_nr {

    // Neural noise reduction block, spliced into a radio's stereo AF chain
    // (after resampler, HPF and de-emphasis, i.e. at the sink audio rate).
    //
    // Phase 1: the "wet" path is an identity passthrough. The block already
    // implements the parts that must not change later:
    //  - it stays linked in the chain permanently; on/off is an internal
    //    crossfade (no chain re-link, so no clicks / thread restarts),
    //  - lock-free control from the UI thread (atomics),
    //  - per-block timing and real-time load diagnostics for the UI.
    class NeuralNRBlock : public dsp::Processor<dsp::stereo_t, dsp::stereo_t> {
        using base_type = dsp::Processor<dsp::stereo_t, dsp::stereo_t>;
        using clock = std::chrono::steady_clock;

    public:
        // ---- Control, written by the UI thread ----
        // Effective enable: checkbox AND model ready (same rule as SDR#).
        std::atomic<bool> active { false };
        // Attenuation limit in dB (SDR# "Depth"). Used by the mixer in phase 2.
        std::atomic<float> depthDb { 35.0f };
        // Audio rate of the AF chain this block sits in (from SinkManager).
        std::atomic<int> sampleRate { 48000 };
        // Set by the UI to zero all statistics; consumed by the DSP thread.
        std::atomic<bool> statsResetRequest { false };

        // ---- Diagnostics, written by the DSP thread ----
        std::atomic<uint64_t> blockCount { 0 };
        std::atomic<uint64_t> sampleCount { 0 };
        std::atomic<uint64_t> lateBlocks { 0 };   // processing took longer than the block's audio duration
        std::atomic<uint64_t> underruns { 0 };    // output FIFO starved (phase 2)
        std::atomic<uint64_t> overruns { 0 };     // input FIFO overflowed, samples dropped (phase 2)
        std::atomic<float> procAvgUs { 0.0f };    // EMA of processing time per AF block
        std::atomic<float> procMaxUs { 0.0f };    // max processing time per AF block since reset
        std::atomic<float> frameAvgUs { 0.0f };   // EMA of processing time per model frame (phase 2)
        std::atomic<float> frameMaxUs { 0.0f };
        std::atomic<float> loadPct { 0.0f };      // EMA of processing time / audio duration
        std::atomic<float> latencyMs { 0.0f };    // algorithmic latency of the wet path
        std::atomic<float> mixLevel { 0.0f };     // current crossfade position, 0 = dry, 1 = wet
        std::atomic<int> lastBlockSize { 0 };
        std::atomic<int64_t> lastRunNs { 0 };     // steady_clock time of the last processed block

        // True while the chain has this block linked and running. The radio
        // unlinks all AF blocks in RAW mode, the module re-links it afterwards.
        bool isRunning() {
            std::lock_guard<std::recursive_mutex> lck(ctrlMtx);
            return running;
        }

        static int64_t nowNs() {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now().time_since_epoch()).count();
        }

        int run() override {
            int count = base_type::_in->read();
            if (count < 0) { return -1; }

            auto t0 = clock::now();
            process(base_type::_in->readBuf, base_type::out.writeBuf, count);
            auto t1 = clock::now();

            base_type::_in->flush();
            updateStats(count, std::chrono::duration<double, std::micro>(t1 - t0).count());

            if (!base_type::out.swap(count)) { return -1; }
            return count;
        }

    private:
        // Crossfade length for enable/disable (and, in phase 2, model switch).
        static constexpr float RAMP_MS = 30.0f;

        void process(const dsp::stereo_t* in, dsp::stereo_t* out, int count) {
            if ((int)wet.size() < count) { wet.resize(count); }
            processWet(in, wet.data(), count);

            int sr = std::max(1, sampleRate.load(std::memory_order_relaxed));
            float target = active.load(std::memory_order_relaxed) ? 1.0f : 0.0f;
            float step = 1000.0f / (RAMP_MS * (float)sr);

            // Fast path: fully dry or fully wet, nothing to blend.
            if (mix == target) {
                const dsp::stereo_t* src = (mix == 0.0f) ? in : wet.data();
                std::copy(src, src + count, out);
            }
            else {
                for (int i = 0; i < count; i++) {
                    mix = (mix < target) ? std::min(target, mix + step) : std::max(target, mix - step);
                    float d = 1.0f - mix;
                    out[i].l = in[i].l * d + wet[i].l * mix;
                    out[i].r = in[i].r * d + wet[i].r * mix;
                }
            }
            mixLevel.store(mix, std::memory_order_relaxed);
        }

        // Phase 1: identity. Phase 2 replaces this with resample -> STFT ->
        // network -> iSTFT -> depth mix -> resample, and the dry path will be
        // delayed by the wet latency so the crossfade does not comb-filter.
        void processWet(const dsp::stereo_t* in, dsp::stereo_t* out, int count) {
            std::copy(in, in + count, out);
        }

        void updateStats(int count, double procUs) {
            if (statsResetRequest.exchange(false)) {
                blockCount = 0; sampleCount = 0; lateBlocks = 0; underruns = 0; overruns = 0;
                procAvgUs = 0; procMaxUs = 0; frameAvgUs = 0; frameMaxUs = 0; loadPct = 0;
            }
            int sr = std::max(1, sampleRate.load(std::memory_order_relaxed));
            double blockUs = 1e6 * (double)count / (double)sr;
            double load = (blockUs > 0) ? 100.0 * procUs / blockUs : 0.0;

            // EMA, seeded with the first value so the display settles at once.
            const float a = 0.05f;
            bool first = (blockCount.load(std::memory_order_relaxed) == 0);
            procAvgUs = first ? (float)procUs : procAvgUs + a * ((float)procUs - procAvgUs);
            loadPct = first ? (float)load : loadPct + a * ((float)load - loadPct);
            if ((float)procUs > procMaxUs) { procMaxUs = (float)procUs; }
            if (procUs > blockUs) { lateBlocks++; }

            blockCount++;
            sampleCount += count;
            lastBlockSize = count;
            lastRunNs = nowNs();
        }

        std::vector<dsp::stereo_t> wet;
        float mix = 0.0f; // DSP thread only
    };

}
