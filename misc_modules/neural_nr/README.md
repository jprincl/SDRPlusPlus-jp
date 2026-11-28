# neural_nr – Neural Noise Reduction

Audio noise reduction for SDR++ radios based on the **DPDFNet** speech
enhancement network by Ceva (DeepFilterNet2 + dual-path RNN). The module
mirrors the parameters and behaviour of the SDR# plugin *Audio Neural Noise
Reduction* with the *Communications* model, but uses the original open
models published by Ceva.

> Status: **phase 1 – skeleton.** UI, config, model discovery and
> diagnostics work; audio is passed through unchanged. Inference follows in
> phase 2.

## Where to get a model

Models are **not** part of this repository and are **not** bundled in the APK.
Download one (or both) of the 8 kHz ONNX files from Ceva:

| File | Blocks | Params | Notes |
|---|---|---|---|
| `dpdfnet8_8khz.onnx` | 8 DPRNN | 3.56 M | same network as SDR# *Communications*, best quality |
| `dpdfnet2_8khz.onnx` | 2 DPRNN | 2.51 M | about 3× cheaper, for slower phones |

- Hugging Face: <https://huggingface.co/Ceva-IP/DPDFNet> (folder `onnx/`)
- GitHub: <https://github.com/ceva-ip/DPDFNet>

## Where to put it

| Platform | Default model folder |
|---|---|
| Android | `/storage/emulated/0/Download/sdrpp_models/` |
| Desktop | `<SDR++ root>/neural_nr_models/` |

The folder can be changed in the module panel (*Folder* field, then *Rescan models*).
All `*.onnx` files in it are listed, sorted by name; the name shown is the file name
without extension.

**Android:** create the folder `Download/sdrpp_models` with any file manager (or let
the browser save the downloaded `.onnx` into `Download` and move it there). SDR++ needs
the *All files access* permission (Android settings → Apps → SDR++ → Permissions), the
same one the Frequency Manager import/export uses. If the folder cannot be read, the
panel shows the exact error.

## Parameters

Same set as the SDR# plugin; stored per radio in `neural_nr_config.json`.

| Parameter | Range | Default | Description |
|---|---|---|---|
| **Enabled** | on/off | off | Turns NR on. NR runs only when a valid model is selected; otherwise audio is bypassed. Toggling crossfades (~30 ms), no clicks. |
| **Model** | `*.onnx` in the folder | first model | Network used for this radio. If the saved model is missing, the first one is used. |
| **Depth** | 0–100 dB, step 1 | 35 dB | Attenuation limit: maximum noise suppression. 0 dB = no suppression, 100 dB = full network output. The noisy signal is mixed back with `alpha = 10^(-Depth/20)`. |

Folder setting: *Folder* (model directory) and *Rescan models*.

The models work at 8 kHz, so the processed audio bandwidth is 4 kHz. They are
intended for voice (SSB, AM, NFM). Music and digital modes are not the target.

## Diagnostics

The *Diagnostics* tree in the panel shows: chain link state, active/bypass and
crossfade position, input and model sample rate, latency, processing time per
audio block and per model frame (average/maximum), load in % of real time, late
blocks, buffer underruns/overruns and the number of automatic chain re-links. *Reset
stats* zeroes the counters.

In RAW mode the radio unlinks all audio post-processing blocks. The module
re-links itself automatically once another mode is selected.

## Coexistence with noise_reduction_logmmse

The modules are independent and can be enabled together. Both append their block
to the end of the radio's audio chain. Running two denoisers in series usually
degrades speech, so normally enable only one of them per radio.

## Licenses

- **DPDFNet** (model architecture, weights, reference code): © Ceva, Apache License 2.0.
  See <https://github.com/ceva-ip/DPDFNet/blob/main/LICENSE>. When redistributing the
  model files, keep the Apache-2.0 license text and any NOTICE file shipped with them.
- **ONNX Runtime** (inference engine, phase 2): © Microsoft, MIT License.
  See <https://github.com/microsoft/onnxruntime/blob/main/LICENSE>.
- This module: same license as SDR++ (GPL-3.0).
