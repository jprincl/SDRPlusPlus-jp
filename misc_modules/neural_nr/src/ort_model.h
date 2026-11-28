#pragma once
// One streaming DPDFNet ONNX session (Ceva export format):
//   inputs : spec  [1, 1, F, 2] float (one STFT frame, re/im), state_in [S] float
//   outputs: spec_e[1, 1, F, 2] float,                          state_out [S] float
// Inputs/outputs are identified by rank (4-D = spectrum, 1-D = state), so the
// exact tensor names do not matter. All tensors are pre-allocated and bound to
// our own buffers; run() does no heap allocation on our side.

#include "ort_runtime.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace neural_nr {

    class OrtModel {
    public:
        OrtModel() = default;
        OrtModel(const OrtModel&) = delete;
        OrtModel& operator=(const OrtModel&) = delete;
        ~OrtModel() { unload(); }

        // Loads and validates the model. On failure returns false with `err`.
        // With `xnnpack`, the XNNPACK execution provider (shipped in the
        // Android ORT package) is tried first; if it cannot be added the
        // session falls back to the default CPU provider (see `provider`).
        bool load(const std::string& path, std::string& err, bool xnnpack = false) {
            unload();
            auto& rt = OrtRuntime::get();
            if (!rt.isLoaded()) {
                err = rt.status();
                return false;
            }
            api = rt.api;

            std::vector<char> bytes;
            if (!readFile(path, bytes, err)) { return false; }

            OrtSessionOptions* opts = nullptr;
            if (!rt.check(api->CreateSessionOptions(&opts), err)) { return false; }
            // Single-threaded, deterministic, low-overhead execution: the
            // network runs inside the audio DSP thread.
            bool ok = rt.check(api->SetIntraOpNumThreads(opts, 1), err)
                      && rt.check(api->SetInterOpNumThreads(opts, 1), err)
                      && rt.check(api->SetSessionExecutionMode(opts, ORT_SEQUENTIAL), err)
                      && rt.check(api->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_ALL), err)
                      && rt.check(api->AddSessionConfigEntry(opts, "session.intra_op.allow_spinning", "0"), err);
            provider = "CPU";
            if (ok && xnnpack) {
                const char* keys[] = { "intra_op_num_threads" };
                const char* vals[] = { "1" };
                std::string xerr;
                if (rt.check(api->SessionOptionsAppendExecutionProvider(opts, "XNNPACK", keys, vals, 1), xerr)) {
                    provider = "XNNPACK";
                }
                else {
                    provider = "CPU (XNNPACK unavailable: " + xerr + ")";
                }
            }
            ok = ok && rt.check(api->CreateSessionFromArray(rt.env, bytes.data(), bytes.size(), opts, &session), err);
            api->ReleaseSessionOptions(opts);
            if (!ok) {
                err = "CreateSession failed: " + err;
                unload();
                return false;
            }

            if (!readMetadata(err) || !discoverIo(err) || !createTensors(err)) {
                unload();
                return false;
            }
            buildInitState();
            resetState();
            return true;
        }

        void unload() {
            if (!api) { return; }
            for (OrtValue* v : { specInVal, stateInVal, specOutVal, stateOutVal }) {
                if (v) { api->ReleaseValue(v); }
            }
            specInVal = stateInVal = specOutVal = stateOutVal = nullptr;
            if (memInfo) { api->ReleaseMemoryInfo(memInfo); memInfo = nullptr; }
            if (session) { api->ReleaseSession(session); session = nullptr; }
            metadata.clear();
            ioSummary.clear();
            freqBins = 0;
            stateSize = 0;
        }

        bool isLoaded() const { return session != nullptr; }

        // Resets the recurrent state exactly like Ceva's reference
        // (infer_dpdfnet_onnx.py, load_initial_state_from_metadata): all zeros,
        // then erb_norm_init at [0, erb_norm_state_size) followed by
        // spec_norm_init at [erb_norm_state_size, + spec_norm_state_size).
        void resetState() {
            std::fill(stateOut.begin(), stateOut.end(), 0.0f);
            std::copy(initState.begin(), initState.end(), stateIn.begin());
        }

        // True if the normalisation init values were found in the metadata.
        bool hasNormInit = false;
        std::string provider;  // execution provider actually used

        // Input frame: freqBins x 2 floats (re, im). Output: same layout.
        float* specInput() { return specIn.data(); }
        const float* specOutput() const { return specOut.data(); }

        // Runs one frame and carries the state forward.
        bool run(std::string& err) {
            const char* inNames[2] = { specInName.c_str(), stateInName.c_str() };
            const OrtValue* inVals[2] = { specInVal, stateInVal };
            const char* outNames[2] = { specOutName.c_str(), stateOutName.c_str() };
            OrtValue* outVals[2] = { specOutVal, stateOutVal };
            OrtStatus* st = api->Run(session, nullptr, inNames, inVals, 2, outNames, 2, outVals);
            if (!OrtRuntime::get().check(st, err)) { return false; }
            std::memcpy(stateIn.data(), stateOut.data(), stateIn.size() * sizeof(float));
            return true;
        }

        int64_t freqBins = 0;
        int64_t stateSize = 0;
        std::string ioSummary;                        // shown in the UI
        std::map<std::string, std::string> metadata;  // ONNX custom metadata

        std::string meta(const std::string& key, const std::string& def = "") const {
            auto it = metadata.find(key);
            return (it == metadata.end()) ? def : it->second;
        }

    private:
        // Comma-separated float list (Ceva's serialize_float_list format).
        static std::vector<float> parseFloatList(const std::string& s) {
            std::vector<float> v;
            const char* p = s.c_str();
            while (*p) {
                char* end = nullptr;
                float f = std::strtof(p, &end);
                if (end == p) { break; }
                v.push_back(f);
                p = end;
                while (*p == ',' || *p == ' ') { p++; }
            }
            return v;
        }

        void buildInitState() {
            initState.assign((size_t)stateSize, 0.0f);
            hasNormInit = false;
            long long erbSize = std::atoll(meta("erb_norm_state_size", "0").c_str());
            long long specSize = std::atoll(meta("spec_norm_state_size", "0").c_str());
            std::vector<float> erbInit = parseFloatList(meta("erb_norm_init"));
            std::vector<float> specInit = parseFloatList(meta("spec_norm_init"));
            if (erbSize <= 0 || specSize <= 0 || (long long)erbInit.size() != erbSize
                || (long long)specInit.size() != specSize || erbSize + specSize > stateSize) {
                return; // keep zeros; reported via hasNormInit
            }
            std::copy(erbInit.begin(), erbInit.end(), initState.begin());
            std::copy(specInit.begin(), specInit.end(), initState.begin() + erbSize);
            hasNormInit = true;
        }

        static bool readFile(const std::string& path, std::vector<char>& out, std::string& err) {
            FILE* f = std::fopen(path.c_str(), "rb");
            if (!f) {
                err = "cannot open model file";
                return false;
            }
            std::fseek(f, 0, SEEK_END);
            long len = std::ftell(f);
            std::fseek(f, 0, SEEK_SET);
            if (len <= 0) {
                std::fclose(f);
                err = "model file is empty";
                return false;
            }
            out.resize((size_t)len);
            size_t n = std::fread(out.data(), 1, out.size(), f);
            std::fclose(f);
            if (n != out.size()) {
                err = "short read on model file";
                return false;
            }
            return true;
        }

        bool readMetadata(std::string& err) {
            auto& rt = OrtRuntime::get();
            OrtAllocator* alloc = nullptr;
            if (!rt.check(api->GetAllocatorWithDefaultOptions(&alloc), err)) { return false; }
            OrtModelMetadata* md = nullptr;
            if (!rt.check(api->SessionGetModelMetadata(session, &md), err)) { return false; }
            char** keys = nullptr;
            int64_t nkeys = 0;
            if (rt.check(api->ModelMetadataGetCustomMetadataMapKeys(md, alloc, &keys, &nkeys), err) && keys) {
                for (int64_t i = 0; i < nkeys; i++) {
                    char* value = nullptr;
                    std::string e;
                    if (rt.check(api->ModelMetadataLookupCustomMetadataMap(md, alloc, keys[i], &value), e) && value) {
                        metadata[keys[i]] = value;
                        api->AllocatorFree(alloc, value);
                    }
                    api->AllocatorFree(alloc, keys[i]);
                }
                api->AllocatorFree(alloc, keys);
            }
            api->ReleaseModelMetadata(md);
            err.clear();
            return true;
        }

        struct IoInfo {
            std::string name;
            std::vector<int64_t> dims;
            ONNXTensorElementDataType type = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
        };

        bool readIo(bool input, std::vector<IoInfo>& list, std::string& err) {
            auto& rt = OrtRuntime::get();
            OrtAllocator* alloc = nullptr;
            if (!rt.check(api->GetAllocatorWithDefaultOptions(&alloc), err)) { return false; }
            size_t count = 0;
            if (!rt.check(input ? api->SessionGetInputCount(session, &count) : api->SessionGetOutputCount(session, &count), err)) { return false; }
            for (size_t i = 0; i < count; i++) {
                IoInfo io;
                char* name = nullptr;
                if (!rt.check(input ? api->SessionGetInputName(session, i, alloc, &name) : api->SessionGetOutputName(session, i, alloc, &name), err)) { return false; }
                io.name = name;
                api->AllocatorFree(alloc, name);

                OrtTypeInfo* ti = nullptr;
                if (!rt.check(input ? api->SessionGetInputTypeInfo(session, i, &ti) : api->SessionGetOutputTypeInfo(session, i, &ti), err)) { return false; }
                const OrtTensorTypeAndShapeInfo* tinfo = nullptr;
                bool ok = rt.check(api->CastTypeInfoToTensorInfo(ti, &tinfo), err);
                if (ok && tinfo) {
                    size_t nd = 0;
                    ok = rt.check(api->GetTensorElementType(tinfo, &io.type), err)
                         && rt.check(api->GetDimensionsCount(tinfo, &nd), err);
                    if (ok) {
                        io.dims.resize(nd);
                        ok = rt.check(api->GetDimensions(tinfo, io.dims.data(), nd), err);
                    }
                }
                api->ReleaseTypeInfo(ti);
                if (!ok) { return false; }
                list.push_back(io);
            }
            return true;
        }

        static std::string dimsStr(const std::vector<int64_t>& d) {
            std::string s = "[";
            for (size_t i = 0; i < d.size(); i++) { s += (i ? "," : "") + std::to_string(d[i]); }
            return s + "]";
        }

        bool discoverIo(std::string& err) {
            std::vector<IoInfo> ins, outs;
            if (!readIo(true, ins, err) || !readIo(false, outs, err)) { return false; }

            const IoInfo *si = nullptr, *ti = nullptr, *so = nullptr, *to = nullptr;
            for (auto& i : ins) {
                if (i.dims.size() == 4 && !si) { si = &i; }
                else if (i.dims.size() == 1 && !ti) { ti = &i; }
            }
            for (auto& o : outs) {
                if (o.dims.size() == 4 && !so) { so = &o; }
                else if (o.dims.size() == 1 && !to) { to = &o; }
            }

            ioSummary.clear();
            for (auto& i : ins) { ioSummary += "in " + i.name + dimsStr(i.dims) + " "; }
            for (auto& o : outs) { ioSummary += "out " + o.name + dimsStr(o.dims) + " "; }

            if (!si || !ti || !so || !to || ins.size() != 2 || outs.size() != 2) {
                err = "unexpected model I/O (expected spec[1,1,F,2] + state[S] in and out): " + ioSummary;
                return false;
            }
            for (const IoInfo* p : { si, ti, so, to }) {
                if (p->type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
                    err = "tensor '" + p->name + "' is not float32";
                    return false;
                }
            }
            freqBins = si->dims[2];
            if (freqBins <= 0 || si->dims[3] != 2) {
                err = "unsupported spectrum shape " + dimsStr(si->dims);
                return false;
            }
            stateSize = ti->dims[0];
            if (stateSize <= 0) {
                // Dynamic state length: Ceva stores it in the metadata.
                stateSize = std::atoll(meta("state_size", "0").c_str());
            }
            if (stateSize <= 0) {
                err = "unknown state size (dynamic dim and no state_size metadata)";
                return false;
            }
            specInName = si->name;
            stateInName = ti->name;
            specOutName = so->name;
            stateOutName = to->name;
            return true;
        }

        bool createTensors(std::string& err) {
            auto& rt = OrtRuntime::get();
            if (!rt.check(api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &memInfo), err)) { return false; }
            specIn.assign((size_t)freqBins * 2, 0.0f);
            specOut.assign((size_t)freqBins * 2, 0.0f);
            stateIn.assign((size_t)stateSize, 0.0f);
            stateOut.assign((size_t)stateSize, 0.0f);
            const int64_t specShape[4] = { 1, 1, freqBins, 2 };
            const int64_t stateShape[1] = { stateSize };
            auto mk = [&](std::vector<float>& buf, const int64_t* shape, size_t rank, OrtValue** out) {
                return rt.check(api->CreateTensorWithDataAsOrtValue(memInfo, buf.data(), buf.size() * sizeof(float), shape, rank,
                                                                    ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, out), err);
            };
            return mk(specIn, specShape, 4, &specInVal) && mk(stateIn, stateShape, 1, &stateInVal)
                   && mk(specOut, specShape, 4, &specOutVal) && mk(stateOut, stateShape, 1, &stateOutVal);
        }

        const OrtApi* api = nullptr;
        OrtSession* session = nullptr;
        OrtMemoryInfo* memInfo = nullptr;
        OrtValue* specInVal = nullptr;
        OrtValue* stateInVal = nullptr;
        OrtValue* specOutVal = nullptr;
        OrtValue* stateOutVal = nullptr;
        std::vector<float> specIn, specOut, stateIn, stateOut, initState;
        std::string specInName, stateInName, specOutName, stateOutName;
    };

}
