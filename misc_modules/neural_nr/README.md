# neural_nr – Neural Noise Reduction

Audio noise reduction for SDR++ radios based on the **DPDFNet** speech enhancement
network by Ceva (DeepFilterNet2 + dual-path RNN). The module mirrors the parameters and
behaviour of the SDR# plugin *Audio Neural Noise Reduction* with the *Communications*
model, but uses the original open models published by Ceva.

Works on Android (arm64, armeabi-v7a, x86, x86_64) and on desktop Linux / Windows.

## 1. Get a model

Models are **not** part of this repository and are **not** bundled in the APK or packages.
Download one or both 8 kHz ONNX files from Ceva:

| File | Blocks | Params | Notes |
|---|---|---|---|
| `dpdfnet2_8khz.onnx` | 2 DPRNN | 2.51 M | about 3× cheaper, runs on older devices |
| `dpdfnet8_8khz.onnx` | 8 DPRNN | 3.56 M | same network as SDR# *Communications*, best quality, needs a faster CPU |

- Hugging Face: <https://huggingface.co/Ceva-IP/DPDFNet> (folder `onnx/`)
- GitHub: <https://github.com/ceva-ip/DPDFNet>

## 2. Put it into the model folder

| Platform | Default model folder |
|---|---|
| Android | `/storage/emulated/0/Download/sdrpp_models/` |
| Linux (.deb / source build) | `~/.config/sdrpp-jp/neural_nr_models/` |
| Linux (AppImage) | `~/.config/sdrpp-jp-appimage/neural_nr_models/` |
| Windows | `<SDR++ root>\neural_nr_models\` |

The folder can be changed in the module panel (*Folder*, then *Rescan models*). All
`*.onnx` files in it are listed, sorted by name; the name shown is the file name without
extension.

**Android:** create `Download/sdrpp_models` with any file manager (or let the browser save
the `.onnx` into `Download` and move it there). SDR++ needs the *All files access*
permission (Android settings → Apps → SDR++ → Permissions), the same one the Frequency
Manager import/export uses.

## 3. ONNX Runtime

Inference uses **ONNX Runtime** (C API, single thread). The module does not link against
it but loads it at runtime; if that fails, the module still loads and its panel shows the
exact error.

- **Android:** nothing to do. `libonnxruntime.so` 1.32.0 comes from the Maven package
  `com.microsoft.onnxruntime:onnxruntime-android` (see `android/app/build.gradle`) and is
  packaged in the APK. It requires Android 7.0 (API 24), hence the app's `minSdk` 24.
  The package's Java telemetry component (`ai.onnxruntime.TelemetryInitializer`) and its
  `ACCESS_NETWORK_STATE` permission are removed in the app manifest; the module only uses
  the native API.
- **Linux .deb and AppImage:** nothing to do. ONNX Runtime 1.32.0 (x86_64 / aarch64) is
  bundled as `lib/sdrpp-jp/libonnxruntime.so`, with its license files in
  `share/doc/sdrpp-jp/onnxruntime/`.
- **Linux, building from source:** the build downloads the official ONNX Runtime from
  NuGet (`Microsoft.ML.OnnxRuntime`, about 176 MB once, SHA-512 verified) and installs the
  Linux library with the module. Options: `-DNEURAL_NR_BUNDLE_ORT=OFF` to skip it,
  `-DNEURAL_NR_ORT_NUPKG=/path/to/microsoft.ml.onnxruntime.1.32.0.nupkg` for offline builds.
  Without a bundled copy the module uses a system installation; on Ubuntu 26.04:

  ```
  sudo apt install libonnxruntime1.23
  ```

  The module finds `libonnxruntime.so*` in the standard library folders by itself.
  Version 1.16 or newer is required.
- **Windows / macOS:** install ONNX Runtime system-wide, or put `onnxruntime.dll` /
  `libonnxruntime.dylib` into the SDR++ root folder. On Windows it can also sit next to the
  SDR++ executable.

Search order: SDR++ root folder, the folder of the module and the one above it (bundled
copy), then the system library paths. ONNX Runtime usage telemetry is switched off through
its API (`DisableTelemetryEvents`) on every platform.

## 4. Parameters

The same set as the SDR# plugin; stored per radio in `neural_nr_config.json`.

| Parameter | Range | Default | Description |
|---|---|---|---|
| **Enabled** | on/off | off | Turns NR on. NR runs only when a valid model is loaded; otherwise audio is bypassed. Toggling crossfades (30 ms), no clicks. |
| **Model** | `*.onnx` in the folder | first model | Network used for this radio. As in SDR#, the first model in alphabetical order is used until you pick one (with both Ceva files: `dpdfnet2_8khz`). |
| **Depth** | 0–100 dB, step 1 | 35 dB | Attenuation limit: maximum noise suppression. 0 dB = no suppression, 100 dB = full network output. |

Further options in the panel:

- **Use XNNPACK backend**: ONNX Runtime's XNNPACK execution provider (single thread),
  often faster on ARM. If it is not available (e.g. in some Linux distribution builds),
  the plain CPU backend is used.
- **Run NR on fast CPU cores** (Android only, default on): pins the radio's audio thread to
  the fastest CPU cluster while NR is on. The thread also gets audio priority and, on
  Android 13+, a performance hint (ADPF). Without it Android may keep the thread on an
  efficiency core.

The models work at 8 kHz, so the processed audio bandwidth is 4 kHz. They are intended for
voice (SSB, AM, NFM). Music and digital modes are not the target.

## 5. How it works

```
radio AF (stereo, sink rate, e.g. 48 kHz)
 ├─ dry: stereo delay line (same latency as the NR path) ──────────────┐
 └─ NR:  (L+R)/2 → resample to 8 kHz → STFT (Vorbis 160, hop 80)        │ crossfade
         → DPDFNet (streamed GRU/normalisation state)                   │ (30 ms)
         → Depth mix with the noisy frame aligned to the lookahead      │
         → inverse STFT → resample to sink rate → mono, L = R ──────────┘
```

- The block is inserted into the radio's audio chain through the radio module interface
  (like `noise_reduction_logmmse`) and stays there; no core changes are needed.
- The network runs in the radio's audio thread, like every other SDR++ DSP block. Model
  loading runs in a background thread.
- **Depth** follows Ceva's reference: `alpha = 10^(−Depth/20)`,
  `out = alpha · noisy[t−4] + (1 − alpha) · enhanced[t]`, in the STFT domain at 8 kHz.
- **Bypass**: when NR is off, the dry signal goes through the delay line and inference is
  skipped. Switching on resets the network state; the fade-in starts after a short warm-up
  (lookahead plus 8 frames).
- **Model change** (or XNNPACK toggle): NR fades to the dry path, the new model loads in the
  background, then NR fades back in. Audio never stops.
- **Latency** is constant, about 65 ms at 48 kHz (50 ms of STFT and model lookahead plus the
  resampler lag).
- In RAW mode the radio bypasses all audio post-processing, including NR. The module
  re-links itself automatically once another mode is selected.

**Device too slow:** there is no automatic bypass. If the average time per model frame gets
above 90 % of the 10 ms hop, the panel shows a yellow warning. Audio may then stutter; switch
to `dpdfnet2`, try XNNPACK, or switch NR off.

## 6. Coexistence with noise_reduction_logmmse

The modules are independent and can be enabled together. Both append their block to the end
of the radio's audio chain. Two denoisers in series usually degrade speech, so normally
enable only one of them per radio.

## 7. Licenses

- **DPDFNet** (model architecture, weights, reference code): © Ceva, Apache License 2.0.
  See <https://github.com/ceva-ip/DPDFNet/blob/main/LICENSE>. When redistributing the model
  files, keep the Apache-2.0 license text and any NOTICE file shipped with them.
- **ONNX Runtime** (inference engine): © Microsoft, MIT License.
  See <https://github.com/microsoft/onnxruntime/blob/main/LICENSE>. The C API headers
  `src/onnxruntime_c_api.h`, `src/onnxruntime_ep_c_api.h` and `src/onnxruntime_error_code.h`
  are vendored unmodified from `onnxruntime-android-1.32.0.aar` (Maven Central) and keep their
  MIT copyright notice.
- This module: same license as SDR++ (GPL-3.0).
