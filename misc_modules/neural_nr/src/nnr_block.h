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
    //  - wet: (L+R)/2 -> NeuralEngine (worker thread) -> mono, L = R.
    // D equals the wet path latency (prefill P + model index delay), so both
    // paths are sample-aligned and on/off is a plain crossfade (no clicks, no
    // comb filtering). While NR is off the engine is not fed: inference is
    // skipped entirely. On re-enable the network state is reset and the
    // crossfade starts only after a warm-up (lookahead plus a few frames).
    //
    // The AF thread never waits for the worker. If wet samples are late
    // (underrun), the aligned dry signal is used for them and the late samples
    // are dropped when they arrive, so the alignment is preserved. If the
    // worker stays behind for more than one block, chasing the backlog would
    // only produce a run of underruns; instead the block resyncs: crossfade to
    // dry, reset, fresh prefill, fade back in. Only repeated resyncs within a
    // short time count as overload.
    class NeuralNRBlock : public dsp::Processor<dsp::stereo_t, dsp::stereo_t> {
        using base_type = dsp::Processor<dsp::stereo_t, dsp::stereo_t>;
        using clock = std::chrono::steady_clock;

    public:
        enum class State { DRY, RESETTING, WARMUP, WET, FADING };
        enum OverloadReason { OVERLOAD_NONE = 0, OVERLOAD_LOAD = 1, OVERLOAD_UNDERRUNS = 2 };

        NeuralEngine engine;

        // ---- Control, written by the UI thread ----
        // Checkbox AND model selected/valid (SDR# rule: enabled only with a model).
        std::atomic<bool> userEnabled { false };
        // Audio rate of the AF chain this block sits in (from SinkManager).
        std::atomic<int> sampleRate { 48000 };
        std::atomic<bool> statsResetRequest { false };

        // Overload: sticky until cleared by the user (toggle / model change).
        std::atomic<bool> overloaded { false };
        std::atomic<int> overloadReason { OVERLOAD_NONE };

        void clearOverload() {
            overloaded = false;
            overloadReason = OVERLOAD_NONE;
            engine.clearOverload();
        }

        // ---- Diagnostics, written by the DSP thread ----
        std::atomic<int> state { (int)State::DRY };
        std::atomic<float> mixLevel { 0.0f };     // 0 = dry, 1 = wet
        std::atomic<float> latencyMs { 0.0f };    // constant path latency (dry and wet)
        std::atomic<int> configuredRate { 0 };
        std::atomic<uint64_t> underruns { 0 };    // underrun events while NR active
        std::atomic<uint64_t> resyncs { 0 };      // automatic resyncs after a stall
        std::atomic<uint64_t> inOverruns { 0 };   // engine input ring full (worker far behind)
        std::atomic<uint64_t> blockCount { 0 };
        std::atomic<uint64_t> lateBlocks { 0 };   // AF block processing slower than real time
        std::atomic<float> procAvgUs { 0.0f };    // AF thread time per block (no inference here)
        std::atomic<float> procMaxUs { 0.0f };
        std::atomic<int> lastBlockSize { 0 };
        std::atomic<int64_t> lastRunNs { 0 };

        static const char* stateName(int s) {
            switch ((State)s) {
            case State::DRY: return "bypass";
            case State::RESETTING: return "resetting";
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
        static constexpr int WARMUP_EXTRA_HOPS = 8;      // frames after the lookahead before fading in
        static constexpr int JITTER_HOPS = 3;            // worker scheduling / frame time margin
        static constexpr int RESYNC_AFTER_BLOCKS = 2;    // consecutive underrun blocks => resync
        static constexpr int RESYNC_LIMIT = 3;           // resyncs per window => overload
        static constexpr int64_t RESYNC_WINDOW_NS = 20000000000LL;

        // (Re)configures latency budget and dry delay for a rate / block size.
        void configure(int fs, int block) {
            if (feeding()) { engine.setFeeding(false); }
            st = State::DRY;
            mix = 0.0f;

            cfgRate = fs;
            cfgBlock = block;
            double r = (double)fs / NeuralEngine::MODEL_RATE;
            int hopFs = (int)std::ceil(NeuralEngine::HOP * r);
            int halfDown = (int)std::ceil(FracResampler::halfLengthIn((double)fs, NeuralEngine::MODEL_RATE));
            int halfUp = (int)std::ceil(FracResampler::halfLengthIn(NeuralEngine::MODEL_RATE, (double)fs) * r);
            int indexDelay = (int)std::lround(NeuralEngine::INDEX_DELAY_8K * r);

            // Prefill must cover: one AF block (async hand-off), resampler
            // lags, hop granularity and worker jitter.
            prefill = block + halfDown + halfUp + (1 + JITTER_HOPS) * hopFs + 16;
            dry.init(prefill + indexDelay);
            warmNeeded = (uint64_t)(prefill + indexDelay + WARMUP_EXTRA_HOPS * hopFs);

            configuredRate = fs;
            latencyMs = 1000.0f * (float)dry.length() / (float)fs;
        }

        bool feeding() const { return st == State::WARMUP || st == State::WET || st == State::FADING; }

        void stopWet() {
            engine.setFeeding(false);
            st = State::DRY;
            mix = 0.0f;
            resyncPending = false;
            underrunBlocks = 0;
        }

        // Called once per AF block while NR is active: `missing` = wet samples
        // that were not ready in time.
        void trackUnderrun(int missing) {
            if (missing <= 0) {
                underrunBlocks = 0;
                return;
            }
            if (underrunBlocks == 0) { underruns++; } // count events, not blocks
            if (++underrunBlocks < RESYNC_AFTER_BLOCKS || resyncPending) { return; }

            // Worker stalled: resync instead of chasing the backlog.
            resyncPending = true;
            st = State::FADING;
            resyncs++;
            int64_t now = nowNs();
            if (now - resyncWindowStart > RESYNC_WINDOW_NS) {
                resyncWindowStart = now;
                resyncsInWindow = 0;
            }
            if (++resyncsInWindow >= RESYNC_LIMIT && !overloaded) {
                overloadReason = OVERLOAD_UNDERRUNS;
                overloaded = true;
            }
        }

        void process(const dsp::stereo_t* in, dsp::stereo_t* out, int count) {
            int fs = sampleRate.load(std::memory_order_relaxed);
            if (fs <= 0) { fs = 48000; }
            if (fs != cfgRate || count > cfgBlock) {
                int block = ((std::max(count, cfgBlock) + 255) / 256) * 256;
                configure(fs, block);
            }
            if ((int)dryBuf.size() < count) {
                dryBuf.resize(count);
                wet.resize(count);
                mono.resize(count);
            }

            dry.process(in, dryBuf.data(), count);

            if (engine.overload.load() && !overloaded) {
                overloadReason = OVERLOAD_LOAD;
                overloaded = true;
            }
            bool want = userEnabled.load() && !overloaded.load() && engine.ready();

            switch (st) {
            case State::DRY:
                if (want) {
                    engine.requestReset(fs);
                    st = State::RESETTING;
                }
                break;
            case State::RESETTING:
                if (!want) {
                    st = State::DRY;
                }
                else if (engine.resetDone()) {
                    engine.out.drain();  // nothing stale can follow: the worker has no input
                    prefillLeft = prefill;
                    debt = 0;
                    warmCount = 0;
                    engine.setFeeding(true);
                    st = State::WARMUP;
                }
                break;
            case State::WARMUP:
                if (!want) { stopWet(); }
                else if (warmCount >= warmNeeded) { st = State::WET; }
                break;
            case State::WET:
                if (!want) { st = State::FADING; }
                break;
            case State::FADING:
                // A resync always completes (fade out, reset, fade in again).
                if (want && !resyncPending) { st = State::WET; }
                else if (mix <= 0.0f) { stopWet(); }
                break;
            }

            if (feeding()) {
                // Feed the engine with the mono downmix.
                for (int i = 0; i < count; i++) { mono[i] = 0.5f * (in[i].l + in[i].r); }
                if (engine.in.write(mono.data(), count) < (size_t)count) { inOverruns++; }
                engine.notify();

                // Pull wet samples, aligned with the dry delay line.
                int i = 0;
                while (i < count && prefillLeft > 0) {
                    wet[i++] = 0.0f;
                    prefillLeft--;
                }
                if (debt > 0) {
                    debt -= engine.out.read(nullptr, (size_t)debt);
                }
                if (debt == 0 && i < count) {
                    i += (int)engine.out.read(wet.data() + i, (size_t)(count - i));
                }
                int missing = count - i;
                if (missing > 0) {
                    debt += (int64_t)missing;
                    for (; i < count; i++) { wet[i] = 0.5f * (dryBuf[i].l + dryBuf[i].r); }
                }
                if (st == State::WET || st == State::FADING) { trackUnderrun(missing); }
                warmCount += (uint64_t)count;
            }

            // Crossfade dry <-> wet.
            float target = (st == State::WET) ? 1.0f : 0.0f;
            float step = 1000.0f / (RAMP_MS * (float)fs);
            if (!feeding()) { mix = 0.0f; }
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
                blockCount = 0; lateBlocks = 0; underruns = 0; resyncs = 0; inOverruns = 0; procAvgUs = 0; procMaxUs = 0;
                engine.statsResetRequest = true;
            }
            int sr = std::max(1, cfgRate);
            double blockUs = 1e6 * (double)count / (double)sr;
            const float a = 0.05f;
            bool first = (blockCount.load(std::memory_order_relaxed) == 0);
            procAvgUs = first ? (float)procUs : procAvgUs + a * ((float)procUs - procAvgUs);
            if ((float)procUs > procMaxUs) { procMaxUs = (float)procUs; }
            if (procUs > blockUs) { lateBlocks++; }
            blockCount++;
            lastBlockSize = count;
            lastRunNs = nowNs();
        }

        // DSP thread state
        State st = State::DRY;
        float mix = 0.0f;
        int cfgRate = 0;
        int cfgBlock = 0;
        int prefill = 0;
        int prefillLeft = 0;
        int64_t debt = 0;
        uint64_t warmCount = 0;
        uint64_t warmNeeded = 0;
        int underrunBlocks = 0;
        bool resyncPending = false;
        int64_t resyncWindowStart = 0;
        int resyncsInWindow = 0;
        StereoDelay dry;
        std::vector<dsp::stereo_t> dryBuf;
        std::vector<float> wet, mono;
    };

}
