#include <imgui.h>
#include <module.h>
#include <gui/gui.h>
#include <gui/style.h>
#include <config.h>
#include <core.h>
#include <signal_path/signal_path.h>
#include <radio_interface.h>
#include <utils/flog.h>
#include <algorithm>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "nnr_block.h"
#include "model_store.h"
#include "ort_runtime.h"
#include "benchmark.h"

// Neural noise reduction (DPDFNet, Ceva, Apache-2.0) for the radio AF chain.
// Mirrors the SDR# "Audio Neural Noise Reduction" plugin: Enabled / Model /
// Depth [dB]. Hooks into the radio module exactly like noise_reduction_logmmse
// (RADIO_IFACE_CMD_*_AFCHAIN) and needs no core changes.
//
// Audio path: see nnr_block.h (AF thread, dry delay, crossfade) and
// nnr_engine.h (worker thread, resampling, STFT, DPDFNet, depth mix).

ConfigManager config;

SDRPP_MOD_INFO{
    /* Name:            */ "neural_nr",
    /* Description:     */ "Neural noise reduction (DPDFNet)",
    /* Author:          */ "jprincl",
    /* Version:         */ 0, 1, 0,
    /* Max instances    */ 1
};

namespace {
    // SDR# defaults (from the plugin's ProcessorPanel).
    constexpr int DEFAULT_DEPTH_DB = 35;
    // depth_max of SDR# Communications.umf; used for all ONNX models.
    constexpr int DEPTH_MAX_DB = 100;
    // How often the UI thread re-checks the AF chain links.
    constexpr double WATCHDOG_PERIOD_S = 1.0;

    std::string defaultModelDir() {
#ifdef __ANDROID__
        // Visible to every file manager, browser downloads land here too.
        return "/storage/emulated/0/Download/sdrpp_models";
#else
        return core::args["root"].s() + "/neural_nr_models";
#endif
    }
}

class NeuralNRModule : public ModuleManager::Instance {
public:
    NeuralNRModule(std::string name) : name(name) {
        config.acquire();
        std::string dir = config.conf.contains("modelDir") ? config.conf["modelDir"].get<std::string>() : defaultModelDir();
        if (config.conf.contains("useXnnpack") && config.conf["useXnnpack"].is_boolean()) { useXnnpack = config.conf["useXnnpack"].get<bool>(); }
        if (config.conf.contains("fastCores") && config.conf["fastCores"].is_boolean()) { fastCores = config.conf["fastCores"].get<bool>(); }
        config.release();
        setDirBuffer(dir);
        rescanModels();

        // Load ONNX Runtime up front so its status/error is visible at once.
        // Desktop: the SDR++ root folder is searched before the default paths.
        neural_nr::OrtRuntime::get().ensureLoaded({ core::args["root"].s() });

        gui::menu.registerEntry(name, menuHandler, this, this);
        updateBindings();
    }

    ~NeuralNRModule() {
        bench.stop();
        disable();
        gui::menu.removeEntry(name);
    }

    void postInit() {}

    void enable() {
        if (enabled) { return; }
        enabled = true;
        updateBindings();
    }

    void disable() {
        if (!enabled) { return; }
        enabled = false;
        updateBindings();
    }

    bool isEnabled() { return enabled; }

private:
    enum class ModelState { NONE, NOT_FOUND, INVALID, READY };

    // Per-radio state. The block is owned here and linked into that radio's
    // AF chain for as long as the module is enabled.
    struct RadioState {
        std::unique_ptr<neural_nr::NeuralNRBlock> block;
        bool enabled = false;      // checkbox
        std::string model;         // selected model name (file stem)
        int depth = DEFAULT_DEPTH_DB;
        ModelState modelState = ModelState::NONE;
        std::string modelMessage;
        std::string requestedPath;   // last model path handed to the engine
        bool requestedXnnpack = false;
        uint64_t relinks = 0;       // times the watchdog had to re-link the block
    };

    // ---- Radio attach / detach ----

    void attachRadio(const std::string& radio) {
        std::lock_guard<std::recursive_mutex> lck(radiosMtx);
        if (radios.count(radio)) { return; }

        auto st = std::make_unique<RadioState>();
        st->block = std::make_unique<neural_nr::NeuralNRBlock>();
        st->block->init(nullptr);
        st->block->engine.setFastCores(fastCores);
        float sr = sigpath::sinkManager.getStreamSampleRate(radio);
        if (sr > 0) { st->block->sampleRate = (int)sr; }

        config.acquire();
        if (config.conf["radios"].contains(radio)) {
            json& rc = config.conf["radios"][radio];
            if (rc.contains("enabled") && rc["enabled"].is_boolean()) { st->enabled = rc["enabled"].get<bool>(); }
            if (rc.contains("model") && rc["model"].is_string()) { st->model = rc["model"].get<std::string>(); }
            if (rc.contains("depth") && rc["depth"].is_number()) { st->depth = rc["depth"].get<int>(); }
        }
        config.release();
        st->depth = std::clamp(st->depth, 0, DEPTH_MAX_DB);
        st->block->engine.depthDb = (float)st->depth;

        RadioState* raw = st.get();
        radios[radio] = std::move(st);
        applyModel(radio, *raw);

        // Link permanently; on/off is a crossfade inside the block, so the
        // chain is never re-linked when the user toggles NR (no clicks).
        core::modComManager.callInterface(radio, RADIO_IFACE_CMD_ADD_TO_AFCHAIN, raw->block.get(), NULL);
        core::modComManager.callInterface(radio, RADIO_IFACE_CMD_ENABLE_IN_AFCHAIN, raw->block.get(), NULL);
        flog::info("neural_nr: attached to '{0}'", radio);
    }

    void detachRadio(const std::string& radio) {
        std::lock_guard<std::recursive_mutex> lck(radiosMtx);
        auto it = radios.find(radio);
        if (it == radios.end()) { return; }
        core::modComManager.callInterface(radio, RADIO_IFACE_CMD_REMOVE_FROM_AFCHAIN, it->second->block.get(), NULL);
        radios.erase(it);
        flog::info("neural_nr: detached from '{0}'", radio);
    }

    void updateBindings() {
        if (enabled) {
            for (auto& r : core::modComManager.findInterfaces("radio")) { attachRadio(r); }

            instanceCreatedHandler.ctx = this;
            instanceCreatedHandler.handler = [](std::string inst, void* ctx) {
                auto _this = (NeuralNRModule*)ctx;
                if (core::moduleManager.getInstanceModuleName(inst) == "radio") { _this->attachRadio(inst); }
            };
            core::moduleManager.onInstanceCreated.bindHandler(&instanceCreatedHandler);

            // Unlink before the radio (and its chain) is destroyed.
            instanceDeleteHandler.ctx = this;
            instanceDeleteHandler.handler = [](std::string inst, void* ctx) {
                ((NeuralNRModule*)ctx)->detachRadio(inst);
            };
            core::moduleManager.onInstanceDelete.bindHandler(&instanceDeleteHandler);

            frameHandler.ctx = this;
            frameHandler.handler = [](MainWindow::FrameDrawArgs args, void* ctx) {
                ((NeuralNRModule*)ctx)->onFrame(args.deltaTime);
            };
            gui::mainWindow.onFrameDraw.bindHandler(&frameHandler);
        }
        else {
            gui::mainWindow.onFrameDraw.unbindHandler(&frameHandler);
            core::moduleManager.onInstanceDelete.unbindHandler(&instanceDeleteHandler);
            core::moduleManager.onInstanceCreated.unbindHandler(&instanceCreatedHandler);

            std::lock_guard<std::recursive_mutex> lck(radiosMtx);
            std::vector<std::string> names;
            for (auto& [k, v] : radios) { names.push_back(k); }
            for (auto& k : names) { detachRadio(k); }
        }
    }

    // ---- Periodic UI-thread housekeeping ----

    void onFrame(double dt) {
        sinceWatchdog += dt;
        if (sinceWatchdog < WATCHDOG_PERIOD_S) { return; }
        sinceWatchdog = 0;

        std::lock_guard<std::recursive_mutex> lck(radiosMtx);
        for (auto& [radio, st] : radios) {
            float sr = sigpath::sinkManager.getStreamSampleRate(radio);
            if (sr > 0) { st->block->sampleRate = (int)sr; }

            // RAW mode makes the radio unlink every AF block, and it only
            // re-links its own ones afterwards. Re-link ours once the radio is
            // in any other mode. ENABLE is a no-op while still linked.
            int mode = -1;
            core::modComManager.callInterface(radio, RADIO_IFACE_CMD_GET_MODE, NULL, &mode);
            if (mode >= 0 && mode != RADIO_IFACE_MODE_RAW && !st->block->isRunning()) {
                core::modComManager.callInterface(radio, RADIO_IFACE_CMD_ENABLE_IN_AFCHAIN, st->block.get(), NULL);
                if (st->block->isRunning()) { st->relinks++; }
            }
        }
    }

    // ---- Models ----

    void setDirBuffer(const std::string& dir) {
        std::strncpy(modelDir, dir.c_str(), sizeof(modelDir) - 1);
        modelDir[sizeof(modelDir) - 1] = '\0';
    }

    void rescanModels() {
        models = neural_nr::scanModels(modelDir, scanError);
        std::lock_guard<std::recursive_mutex> lck(radiosMtx);
        for (auto& [radio, st] : radios) { applyModel(radio, *st); }
    }

    const neural_nr::ModelEntry* findModel(const std::string& n) {
        for (auto& m : models) {
            if (m.name == n) { return &m; }
        }
        return nullptr;
    }

    // Resolves the radio's model selection against the scanned list and
    // validates the file. Like SDR#: if the saved model is missing, fall back
    // to the first model in the list.
    void applyModel(const std::string& radio, RadioState& st) {
        const neural_nr::ModelEntry* m = findModel(st.model);
        std::string note;
        if (!m && !models.empty()) {
            if (!st.model.empty()) { note = " (saved model '" + st.model + "' not found)"; }
            m = &models.front();
        }
        std::string path;
        if (!m) {
            st.modelState = st.model.empty() ? ModelState::NONE : ModelState::NOT_FOUND;
            st.modelMessage = st.model.empty() ? "No model available" : ("Model '" + st.model + "' not found");
        }
        else {
            auto chk = neural_nr::checkModelFile(m->path);
            if (chk.ok) {
                st.modelState = ModelState::READY;
                char sz[32];
                std::snprintf(sz, sizeof(sz), "%.1f MB", (double)m->size / (1024.0 * 1024.0));
                st.modelMessage = "'" + m->name + "' ONNX IR v" + std::to_string(chk.irVersion) + ", " + sz + note;
                path = m->path;
            }
            else {
                st.modelState = ModelState::INVALID;
                st.modelMessage = "'" + m->name + "': " + chk.message;
            }
        }

        // Hand the model to the engine only when it actually changes, so a
        // Rescan does not interrupt running NR. The engine loads it in the
        // background; the block crossfades to the dry path meanwhile.
        if (path != st.requestedPath || useXnnpack != st.requestedXnnpack) {
            st.requestedPath = path;
            st.requestedXnnpack = useXnnpack;
            st.block->clearOverload();
            st.block->engine.requestModel(path, useXnnpack);
        }
        updateActive(st);
        (void)radio;
    }

    std::string currentModelName(const RadioState& st) {
        if (findModel(st.model)) { return st.model; }
        return models.empty() ? std::string() : models.front().name;
    }

    void updateActive(RadioState& st) {
        st.block->userEnabled = st.enabled && st.modelState == ModelState::READY;
    }

    void saveRadio(const std::string& radio, const RadioState& st) {
        config.acquire();
        json& rc = config.conf["radios"][radio];
        rc["enabled"] = st.enabled;
        rc["model"] = st.model;
        rc["depth"] = st.depth;
        config.release(true);
    }

    // ---- UI ----

    static void menuHandler(void* ctx) { ((NeuralNRModule*)ctx)->draw(); }

    void draw() {
        if (!enabled) { style::beginDisabled(); }
        const ImVec4 red(1.0f, 0.35f, 0.35f, 1.0f);
        const ImVec4 yellow(1.0f, 0.85f, 0.2f, 1.0f);
        const ImVec4 green(0.4f, 0.9f, 0.4f, 1.0f);

        // Inference runtime status (library load errors end up here).
        {
            auto& rt = neural_nr::OrtRuntime::get();
            ImGui::PushStyleColor(ImGuiCol_Text, rt.isLoaded() ? green : red);
            ImGui::TextWrapped("%s", rt.status().c_str());
            ImGui::PopStyleColor();
        }

        // Model folder (typed path: there is no file picker on Android).
        ImGui::LeftLabel("Folder");
        ImGui::FillWidth();
        if (ImGui::InputText(("##neural_nr_dir_" + name).c_str(), modelDir, sizeof(modelDir) - 1)) {
            config.acquire();
            config.conf["modelDir"] = std::string(modelDir);
            config.release(true);
        }
        if (ImGui::ActionButton(("Rescan models##neural_nr_rescan_" + name).c_str())) { rescanModels(); }
        if (!scanError.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, red);
            ImGui::TextWrapped("%s", scanError.c_str());
            ImGui::PopStyleColor();
#ifdef __ANDROID__
            ImGui::TextWrapped("Put dpdfnet*_8khz.onnx into this folder and allow \"All files access\" for SDR++ in Android settings.");
#endif
        }
        else {
            ImGui::Text("%d model(s) found", (int)models.size());
        }

        std::lock_guard<std::recursive_mutex> lck(radiosMtx);

        // Execution provider for NR and the benchmark. Changing it reloads the
        // models in the background (NR crossfades to the dry path meanwhile).
        if (ImGui::Checkbox(("Use XNNPACK backend##neural_nr_xnn_" + name).c_str(), &useXnnpack)) {
            config.acquire();
            config.conf["useXnnpack"] = useXnnpack;
            config.release(true);
            for (auto& [radio, st] : radios) { applyModel(radio, *st); }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("ONNX Runtime XNNPACK execution provider (single thread).\n"
                              "Often faster on ARM; compare both in the Benchmark.");
        }
#ifdef __ANDROID__
        if (ImGui::Checkbox(("Run NR on fast CPU cores##neural_nr_fast_" + name).c_str(), &fastCores)) {
            config.acquire();
            config.conf["fastCores"] = fastCores;
            config.release(true);
            for (auto& [radio, st] : radios) { st->block->engine.setFastCores(fastCores); }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Pins the NR thread to the fastest CPU cluster. Without it Android\n"
                              "may keep the thread on an efficiency core with too little headroom.\n"
                              "The thread always gets audio priority and, on Android 13+, a\n"
                              "performance hint (ADPF) with a 6 ms per-frame deadline.");
        }
#endif

        drawBenchmark(red, green);

        if (radios.empty()) { ImGui::TextUnformatted("No radio instance"); }
        for (auto& [radio, st] : radios) {
            ImGui::Separator();
            if (radios.size() > 1) { ImGui::TextUnformatted(radio.c_str()); }
            drawRadio(radio, *st, red, yellow, green);
        }

        if (!enabled) { style::endDisabled(); }
    }

    // Phase 2 benchmark panel: runs the models on synthetic input, outside the
    // audio chain, and reports the time per model frame.
    void drawBenchmark(ImVec4 red, ImVec4 green) {
        if (!ImGui::TreeNode(("Benchmark##neural_nr_bench_" + name).c_str())) { return; }
        std::string id = "##neural_nr_bench_" + name;
        bool busy = bench.isRunning();
        if (busy) { style::beginDisabled(); }

        // Model selection: index 0 = all models.
        std::string modelLabel = (benchModel == 0 || benchModel > (int)models.size()) ? "All models" : models[benchModel - 1].name;
        ImGui::LeftLabel("Model");
        ImGui::FillWidth();
        if (ImGui::BeginCombo((id + "_model").c_str(), modelLabel.c_str())) {
            if (ImGui::Selectable("All models", benchModel == 0)) { benchModel = 0; }
            for (int i = 0; i < (int)models.size(); i++) {
                if (ImGui::Selectable(models[i].name.c_str(), benchModel == i + 1)) { benchModel = i + 1; }
            }
            ImGui::EndCombo();
        }

        const char* inputs[] = { "White noise", "Silence" };
        ImGui::LeftLabel("Input");
        ImGui::FillWidth();
        ImGui::Combo((id + "_input").c_str(), &benchInput, inputs, 2);

        const char* lengths[] = { "500 frames (5 s)", "1000 frames (10 s)", "3000 frames (30 s)" };
        const int lengthFrames[] = { 500, 1000, 3000 };
        ImGui::LeftLabel("Length");
        ImGui::FillWidth();
        ImGui::Combo((id + "_len").c_str(), &benchLength, lengths, 3);

        ImGui::Checkbox(("Paced (real time, one frame per hop)" + id + "_paced").c_str(), &benchPaced);

        bool canRun = neural_nr::OrtRuntime::get().isLoaded() && !models.empty();
        if (!canRun) { style::beginDisabled(); }
        if (ImGui::ActionButton(("Run benchmark" + id + "_run").c_str())) {
            neural_nr::BenchConfig cfg;
            if (benchModel == 0 || benchModel > (int)models.size()) { cfg.models = models; }
            else { cfg.models.push_back(models[benchModel - 1]); }
            cfg.noiseInput = (benchInput == 0);
            cfg.paced = benchPaced;
            cfg.xnnpack = useXnnpack;
            cfg.fastCores = fastCores;
            cfg.frames = lengthFrames[std::clamp(benchLength, 0, 2)];
            bench.start(cfg);
        }
        if (!canRun) { style::endDisabled(); }
        if (busy) { style::endDisabled(); }

        if (busy && ImGui::ActionButton(("Stop" + id + "_stop").c_str())) { bench.stop(); }

        std::string report;
        for (auto& r : bench.results()) {
            ImGui::Separator();
            bool err = (r.state == "error");
            ImGui::PushStyleColor(ImGuiCol_Text, err ? red : (r.state == "done" ? green : ImGui::GetStyleColorVec4(ImGuiCol_Text)));
            ImGui::TextWrapped("%s: %s", r.name.c_str(), r.state.c_str());
            ImGui::PopStyleColor();
            if (err) {
                ImGui::PushStyleColor(ImGuiCol_Text, red);
                ImGui::TextWrapped("%s", r.error.c_str());
                ImGui::PopStyleColor();
            }
            char line[512];
            std::snprintf(line, sizeof(line),
                          "%s [%s, %s]: load %.0f ms, F=%lld, state=%lld, %d/%d frames, frame avg %.0f / p50 %.0f / p99 %.0f / max %.0f us, "
                          "RT avg %.1f %% / max %.1f %% of %.1f ms, late %d%s%s",
                          r.name.c_str(), r.state.c_str(), r.provider.c_str(), r.loadMs, (long long)r.freqBins, (long long)r.stateSize, r.framesDone,
                          r.framesTotal, r.avgUs, r.p50Us, r.p99Us, r.maxUs, r.rtAvgPct, r.rtMaxPct, r.periodMs, r.lateFrames,
                          err ? ", error: " : "", err ? r.error.c_str() : "");
            report += std::string(line) + "; sched: " + r.sched + ", last CPU " + std::to_string(r.lastCpu) + "\n";
            if (r.state == "queued" || r.state == "loading" || err) { continue; }

            ImGui::TextWrapped("Backend: %s", r.provider.c_str());
            ImGui::TextWrapped("Scheduling: %s; last CPU %d", r.sched.c_str(), r.lastCpu);
            ImGui::Text("Load: %.0f ms   F=%lld  state=%lld", r.loadMs, (long long)r.freqBins, (long long)r.stateSize);
            ImGui::Text("Frames: %d / %d", r.framesDone, r.framesTotal);
            ImGui::Text("Frame: avg %.0f us, p50 %.0f, p99 %.0f, max %.0f", r.avgUs, r.p50Us, r.p99Us, r.maxUs);
            ImGui::PushStyleColor(ImGuiCol_Text, r.rtMaxPct < 100.0 ? green : red);
            ImGui::Text("Real time: avg %.1f %%, max %.1f %% (hop %.1f ms)", r.rtAvgPct, r.rtMaxPct, r.periodMs);
            ImGui::PopStyleColor();
            ImGui::Text("Late frames (> hop): %d", r.lateFrames);
            if (ImGui::TreeNode((r.name + "##io" + id).c_str())) {
                ImGui::TextWrapped("%s", r.io.c_str());
                ImGui::TreePop();
            }
        }
        if (!report.empty() && ImGui::Button(("Copy results" + id + "_copy").c_str())) {
            std::string header = neural_nr::OrtRuntime::get().status() + "\ninput=" + (benchInput == 0 ? "noise" : "silence")
                                 + " paced=" + (benchPaced ? "yes" : "no") + " xnnpack=" + (useXnnpack ? "yes" : "no") + "\n";
            ImGui::SetClipboardText((header + report).c_str());
        }
        ImGui::TreePop();
    }

    void drawRadio(const std::string& radio, RadioState& st, ImVec4 red, ImVec4 yellow, ImVec4 green) {
        std::string id = "##neural_nr_" + name + "_" + radio;

        if (ImGui::Checkbox(("Enabled" + id + "_en").c_str(), &st.enabled)) {
            // Re-enabling is the user's way to retry after an overload stop.
            if (st.enabled) { st.block->clearOverload(); }
            updateActive(st);
            saveRadio(radio, st);
        }

        // Model
        std::string cur = currentModelName(st);
        ImGui::LeftLabel("Model");
        ImGui::FillWidth();
        if (ImGui::BeginCombo((id + "_model").c_str(), cur.empty() ? "(no models)" : cur.c_str())) {
            for (auto& m : models) {
                bool sel = (m.name == cur);
                if (ImGui::Selectable(m.name.c_str(), sel)) {
                    st.model = m.name;
                    applyModel(radio, st);
                    saveRadio(radio, st);
                }
                if (sel) { ImGui::SetItemDefaultFocus(); }
            }
            ImGui::EndCombo();
        }

        // Depth (integer dB, like the SDR# slider)
        ImGui::LeftLabel("Depth");
        ImGui::FillWidth();
        if (ImGui::SliderInt((id + "_depth").c_str(), &st.depth, 0, DEPTH_MAX_DB, "%d dB")) {
            st.depth = std::clamp(st.depth, 0, DEPTH_MAX_DB);
            st.block->engine.depthDb = (float)st.depth;
            saveRadio(radio, st);
        }

        // Informative only, nothing is blocked.
        ImGui::PushStyleColor(ImGuiCol_Text, yellow);
        ImGui::TextWrapped("Model bandwidth 4 kHz (8 kHz sample rate) - intended for voice.");
        ImGui::PopStyleColor();

        // Model file status, then engine (load / inference) status.
        ImVec4 col = (st.modelState == ModelState::READY) ? green : red;
        ImGui::PushStyleColor(ImGuiCol_Text, col);
        ImGui::TextWrapped("%s", st.modelMessage.c_str());
        ImGui::PopStyleColor();
        auto es = st.block->engine.status();
        ImGui::PushStyleColor(ImGuiCol_Text, es.ok ? green : (es.loading ? yellow : red));
        ImGui::TextWrapped("%s", es.text.c_str());
        ImGui::PopStyleColor();
        if (st.enabled && st.modelState != ModelState::READY) {
            ImGui::TextWrapped("NR is bypassed until a valid model is selected.");
        }

        // Overload protection: NR was switched to bypass by itself.
        if (st.block->overloaded.load()) {
            ImGui::PushStyleColor(ImGuiCol_Text, red);
            if (st.block->overloadReason.load() == neural_nr::NeuralNRBlock::OVERLOAD_UNDERRUNS) {
                ImGui::TextWrapped("NR could not keep up with real time (3 stalls within 20 s) - switched to bypass. "
                                   "Try a lighter model (dpdfnet2), XNNPACK or fast cores, then re-enable.");
            }
            else {
                ImGui::TextWrapped("Model too slow for this device (load above 95 %% of real time) - switched to bypass. "
                                   "Try a lighter model (dpdfnet2) or XNNPACK, then re-enable.");
            }
            ImGui::PopStyleColor();
        }

        if (ImGui::TreeNode(("Diagnostics" + id + "_diag").c_str())) {
            drawDiagnostics(st, red);
            if (ImGui::Button(("Reset stats" + id + "_reset").c_str())) { st.block->statsResetRequest = true; }
            ImGui::TreePop();
        }
    }

    void drawDiagnostics(RadioState& st, ImVec4 red) {
        auto& b = *st.block;
        bool running = b.isRunning();
        double ageMs = (double)(neural_nr::NeuralNRBlock::nowNs() - b.lastRunNs.load()) / 1e6;
        bool flowing = running && b.lastRunNs.load() != 0 && ageMs < 500.0;

        if (!running) {
            ImGui::PushStyleColor(ImGuiCol_Text, red);
            ImGui::TextUnformatted("Chain: not linked (radio in RAW mode?)");
            ImGui::PopStyleColor();
        }
        else {
            ImGui::Text("Chain: linked, audio %s", flowing ? "flowing" : "idle");
        }
        auto& e = b.engine;
        ImGui::Text("State: %s (mix %.2f)", neural_nr::NeuralNRBlock::stateName(b.state.load()), b.mixLevel.load());
        ImGui::Text("Rate: in %d Hz / model %d Hz", b.configuredRate.load(), neural_nr::NeuralEngine::MODEL_RATE);
        ImGui::Text("Latency: %.1f ms (dry and NR paths)", b.latencyMs.load());
        ImGui::Text("Frame: %.0f us avg / %.0f us max (hop %.0f us)", e.frameAvgUs.load(), e.frameMaxUs.load(), neural_nr::NeuralEngine::HOP_US);
        ImGui::PushStyleColor(ImGuiCol_Text, e.loadPct.load() < 90.0f ? ImGui::GetStyleColorVec4(ImGuiCol_Text) : red);
        ImGui::Text("Load: %.1f %% of real time", e.loadPct.load());
        ImGui::PopStyleColor();
        ImGui::Text("Frames: %llu  late (> hop): %llu", (unsigned long long)e.frames.load(), (unsigned long long)e.lateFrames.load());
        ImGui::Text("Underruns: %llu  Resyncs: %llu  Overruns: in %llu / out %llu", (unsigned long long)b.underruns.load(),
                    (unsigned long long)b.resyncs.load(), (unsigned long long)b.inOverruns.load(), (unsigned long long)e.outOverruns.load());
        int cpu = e.perf.cpu();
        if (cpu >= 0) {
            ImGui::Text("NR thread on CPU %d (max %d MHz, fastest core %d MHz)", cpu, e.perf.cpuMaxMHz(cpu), e.perf.fastestMHz());
        }
        ImGui::TextWrapped("Scheduling: %s", e.perf.describe().c_str());
        ImGui::Text("AF block: %d smp, %.0f us avg / %.0f us max, late %llu", b.lastBlockSize.load(), b.procAvgUs.load(),
                    b.procMaxUs.load(), (unsigned long long)b.lateBlocks.load());
        ImGui::Text("Blocks: %llu  Re-links: %llu", (unsigned long long)b.blockCount.load(), (unsigned long long)st.relinks);
    }

    std::string name;
    bool enabled = true;

    char modelDir[1024] = { 0 };
    std::vector<neural_nr::ModelEntry> models;
    std::string scanError;

    std::recursive_mutex radiosMtx;
    std::map<std::string, std::unique_ptr<RadioState>> radios;

    double sinceWatchdog = 0;
    bool useXnnpack = false;
    bool fastCores = true;   // Android only: pin NR threads to the fast cluster

    neural_nr::Benchmark bench;
    int benchModel = 0;      // 0 = all models, otherwise index + 1
    int benchInput = 0;      // 0 = white noise, 1 = silence
    int benchLength = 1;     // index into the length combo
    bool benchPaced = true;

    EventHandler<std::string> instanceCreatedHandler;
    EventHandler<std::string> instanceDeleteHandler;
    EventHandler<MainWindow::FrameDrawArgs> frameHandler;
};

MOD_EXPORT void _INIT_() {
    json def = json::object();
    def["modelDir"] = defaultModelDir();
    def["radios"] = json::object();
    config.setPath(core::args["root"].s() + "/neural_nr_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new NeuralNRModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(void* instance) {
    delete (NeuralNRModule*)instance;
}

MOD_EXPORT void _END_() {
    config.disableAutoSave();
    config.save();
}
