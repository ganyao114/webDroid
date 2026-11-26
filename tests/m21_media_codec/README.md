# Foreground MediaCodec video and audio

The fixture APK exercises AOSP Java MediaCodec with TextureView and ARM64 and ARMv7 AMediaCodec with SurfaceView. Both run AVC and HEVC. The cases cover parameter sets in MediaFormat and queued codec-config buffers, Annex B access units with avcC and hvcC descriptions, output format changes, timestamps, discard and render, flush, EOS, and release. The host test injects events into the SurfaceFlinger ring. The Node test runs the browser bridge with deterministic VideoDecoder callbacks and checks the resulting Android video layer.

From the worktree root, run the tests after building Host and Wasm32 Release.

```sh
ctest --test-dir build-host -R 'test_m21_media_codec|test_hal_surfaceflinger' --output-on-failure
ctest --test-dir build-wasm -R test_m21_media_codec_node --output-on-failure
node tests/m21_media_codec/run_chrome_e2e.mjs --wasm-build build-wasm
```

The Chrome 158 test launches the APK as a Blob through the production foreground worker. It decodes real video in WebCodecs and tests video frame rate, WebGPU pixels, Java rotation and alpha, the Android overlay, and playback through the 48 kHz AudioWorklet. It also collects Chromium decoder trace events and checks for VideoToolbox on macOS. It saves screenshots under the Wasm build directory. Use `--case ''` for the Java AVC case alone.

The 720p video samples use synthetic color fields and an animated marker. To regenerate them with FFmpeg, run `python3 tests/m21_media_codec/generate_samples.py --scratch build-host/tmp` with a writable scratch directory under the worktree.

WebCodecs consumes length-prefixed samples with a decoder configuration record. When the guest provides Annex B parameter sets, the bridge feeds them in-band on key frames. [AVC WebCodecs registration](https://www.w3.org/TR/webcodecs-avc-codec-registration/), [HEVC WebCodecs registration](https://www.w3.org/TR/webcodecs-hevc-codec-registration/).
