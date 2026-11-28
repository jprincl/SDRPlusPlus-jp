#pragma once
#include <dsp/processor.h>
#include <dsp/stream.h>
#include <dsp/types.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <vector>
#include "nnr_engine.h"

namespace neural_nr {

    // Neural noise reduction block, spliced into a radio's stereo AF chain
    // (after resampler, HPF and de-emphasis, i.e. at the sink audio rate).
    //
    // The block stays linked permanently. Two paths:
    //  - dry: the input stereo signal through a fixed delay line of D samples,
    //  - wet: (L+R)/2 -> NeuralEngine (synchronous, in this thread) -> mono, L = R.
    // The wet path has a bounded processing lag, covered by a fixed prefill P,
    // plus the model's index delay; D = P + index delay, so both paths are
    // sample-aligned and on/off is a plain crossfade (no clicks, no comb
    // filtering). While NR is off, inference is skipped entirely. On re-enable
    // the network state is reset and the crossfade starts after a warm-up
    // (lookahead plus a few frames).
    //
    // There is no automatic bypass: if a model is too heavy for the device, the
    // diagnostics show it and the user switches NR off.
    class NeuralNRBlock : public dsp::Processor<dsp::stereo_t, dsp::stereo_t> {
        using base_type = dsp::Processor<dsp::stereo_t, dsp::stereo_t>;
        using clock = std::chrono::steady_clock;

    public:
        enum class State { DRY, WARMUP, WET, FADING };

        NeuralEngine engine;

        // ---- Control, written by the UI thread ----
        // Checkbox AND model selected/valid (SDR# rule: enabled only with a model).
        std::atomic<bool> userEnabled { false };
        // Audio rate of the AF chain this block sits in (from SinkManager).
        std::atomic<int> sampleRate { 48000 };
        std::atomic<bool> statsResetRequest { false };

        // ---- Diagnostics, written by the DSP thread ----
        std::atomic<int> state { (int)State::DRY };
        std::atomic<float> mixLevel { 0.0f };     // 0 = dry, 1 = wet
        std::atomic<float> latencyMs { 0.0f };    // constant path latency (dry and wet)
        std::atomic<int> configuredRate { 0 };
        std::atomic<uint64_t> fifoUnderruns { 0 }; // must stay 0 (prefill covers the lag)
        std::atomic<uint64_t> blockCount { 0 };
        std::atomic<uint64_t> lateBlocks { 0 };   // AF block processing slower than its audio duration
        std::atomic<float> blockLoadPct { 0.0f }; // AF block processing time / audio duration (EMA)
        std::atomic<float> procAvgUs { 0.0f };    // AF block processing time, incl. inference
        std::atomic<float> procMaxUs { 0.0f };
        std::atomic<int> lastBlockSize { 0 };
        std::atomic<int64_t> lastRunNs { 0 };

        static const char* stateName(int s) {
            switch ((State)s) {
            case State::DRY: return "bypass";
            case State::WARMUP: return "warming up";
            case State::WET: return "active";
            case State::FADING: return "fading out";
            }
            return "?";
        }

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
        static constexpr float RAMP_MS = 30.0f;
        static constexpr int WARMUP_EXTRA_HOPS = 8;  // frames after the lookahead before fading in

        // (Re)configures the latency budget and the dry delay for a rate.
        void configure(int fs) {
            st = State::DRY;
            mix = 0.0f;
            cfgRate = fs;
            double r = (double)fs / NeuralEngine::MODEL_RATE;
            int hopFs = (int)std::ceil(NeuralEngine::HOP * r);
            int indexDelay = (int)std::lround(NeuralEngine::INDEX_DELAY_8K * r);
            prefill = NeuralEngine::maxLagSamples(fs);
            dry.init(prefill + indexDelay);
            warmNeeded = (uint64_t)(prefill + indexDelay + WARMUP_EXTRA_HOPS * hopFs);
            configuredRate = fs;
            latencyMs = 1000.0f * (float)dry.length() / (float)fs;
        }

        bool processing() const { return st == State::WARMUP || st == State::WET || st == State::FADING; }

        void process(const dsp::stereo_t* in, dsp::stereo_t* out, int count) {
            int fs = sampleRate.load(std::memory_order_relaxed);
            if (fs <= 0) { fs = 48000; }
            if (fs != cfgRate) { configure(fs); }
            if ((int)dryBuf.size() < count) {
                dryBuf.resize(count);
                wet.resize(count);
                mono.resize(count);
            }

            dry.process(in, dryBuf.data(), count);

            // A new model is only taken over while NR is bypassed.
            if (st == State::DRY) { engine.adoptPendingModel(); }
            bool want = userEnabled.load() && engine.modelReady();

            switch (st) {
            case State::DRY:
                if (want) {
                    engine.reset(fs);
                    prefillLeft = prefill;
                    warmCount = 0;
                    st = State::WARMUP;
                }
                break;
            case State::WARMUP:
                if (!want) { st = State::DRY; }
                else if (warmCount >= warmNeeded) { st = State::WET; }
                break;
            case State::WET:
                if (!want) { st = State::FADING; }
                break;
            case State::FADING:
                if (want) { st = State::WET; }
                else if (mix <= 0.0f) { st = State::DRY; }
                break;
            }

            if (processing()) {
                engine.applyPerf();
                for (int i = 0; i < count; i++) { mono[i] = 0.5f * (in[i].l + in[i].r); }
                if (!engine.process(mono.data(), count)) {
                    // Inference error (shown in the status line): plain bypass.
                    st = State::DRY;
                    mix = 0.0f;
                }
            }

            if (processing()) {
                // Wet output, aligned with the dry delay line: prefill first.
                int i = 0;
                while (i < count && prefillLeft > 0) {
                    wet[i++] = 0.0f;
                    prefillLeft--;
                }
                i += engine.popOutput(wet.data() + i, count - i);
                if (i < count) {
                    // Cannot happen with a correct prefill; keep audio sane anyway.
                    fifoUnderruns++;
                    for (; i < count; i++) { wet[i] = 0.5f * (dryBuf[i].l + dryBuf[i].r); }
                }
                warmCount += (uint64_t)count;
            }
            else {
                mix = 0.0f;
            }

            // Crossfade dry <-> wet.
            float target = (st == State::WET) ? 1.0f : 0.0f;
            float step = 1000.0f / (RAMP_MS * (float)fs);
            if (mix == target) {
                if (mix == 0.0f) {
                    std::copy(dryBuf.begin(), dryBuf.begin() + count, out);
                }
                else {
                    for (int i = 0; i < count; i++) { out[i].l = out[i].r = wet[i]; }
                }
            }
            else {
                for (int i = 0; i < count; i++) {
                    mix = (mix < target) ? std::min(target, mix + step) : std::max(target, mix - step);
                    float d = 1.0f - mix;
                    out[i].l = dryBuf[i].l * d + wet[i] * mix;
                    out[i].r = dryBuf[i].r * d + wet[i] * mix;
                }
            }
            mixLevel.store(mix, std::memory_order_relaxed);
            state.store((int)st, std::memory_order_relaxed);
        }

        void updateStats(int count, double procUs) {
            if (statsResetRequest.exchange(false)) {
                blockCount = 0; lateBlocks = 0; fifoUnderruns = 0; procAvgUs = 0; procMaxUs = 0; blockLoadPct = 0;
                engine.statsResetRequest = true;
            }
            int sr = std::max(1, cfgRate);
            double blockUs = 1e6 * (double)count / (double)sr;
            const float a = 0.05f;
            bool first = (blockCount.load(std::memory_order_relaxed) == 0);
            procAvgUs = first ? (float)procUs : procAvgUs + a * ((float)procUs - procAvgUs);
            float load = (blockUs > 0) ? (float)(100.0 * procUs / blockUs) : 0.0f;
            blockLoadPct = first ? load : blockLoadPct + a * (load - blockLoadPct);
            if ((float)procUs > procMaxUs) { procMaxUs = (float)procUs; }
            if (processing() && procUs > blockUs) { lateBlocks++; }
            blockCount++;
            lastBlockSize = count;
            lastRunNs = nowNs();
        }

        // DSP thread state
        State st = State::DRY;
        float mix = 0.0f;
        int cfgRate = 0;
        int prefill = 0;
        int prefillLeft = 0;
        uint64_t warmCount = 0;
        uint64_t warmNeeded = 0;
        StereoDelay dry;
        std::vector<dsp::stereo_t> dryBuf;
        std::vector<float> wet, mono;
    };

}
