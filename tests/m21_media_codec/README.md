# Foreground MediaCodec video and audio

The fixture APK exercises AOSP Java MediaCodec with TextureView and ARM64 and ARMv7 AMediaCodec with SurfaceView. Both run AVC and HEVC. The cases cover parameter sets in MediaFormat and queued codec-config buffers, Annex B access units with avcC and hvcC descriptions, output format changes, timestamps, discard and render, flush, EOS, and release. The async Java cases verify the default Looper and an explicit HandlerThread, buffer ownership, and a flush that requires start before callbacks resume. The host test injects events into the SurfaceFlinger ring, including a decoder failure to verify delivery of CodecException. The Node test runs the browser bridge with deterministic VideoDecoder callbacks and checks the resulting Android video layer.

The synchronous Java HEVC case checks that each legacy Surface output slot exposes Codec2's one-byte read-only placeholder through JNI. It then releases the frame for rendering to the Surface.

The rebind case switches a running decoder from an EGL-backed SurfaceTexture to a TextureView while drawing the window behind a translucent Activity. The Host, Node, and Chrome checks require the new binding to appear in SurfaceFlinger before a flush can trigger another redraw.

From the worktree root, run the tests after building Host and Wasm32 Release.

```sh
ctest --test-dir build-host -R 'test_m21_media_codec|test_hal_surfaceflinger' --output-on-failure
ctest --test-dir build-wasm -R test_m21_media_codec_node --output-on-failure
node tests/m21_media_codec/run_chrome_e2e.mjs --wasm-build build-wasm
```

The Chrome 158 test launches the APK as a Blob through the production foreground worker. It decodes real video in WebCodecs and tests video frame rate, WebGPU pixels, Java rotation and alpha, the Android overlay, and playback through the 48 kHz AudioWorklet. It confirms VideoToolbox through Chromium trace events on macOS and checks that app workers and their nested workers exit when each case closes. It saves screenshots under the Wasm build directory. Use `--case ''` for the Java AVC case alone.

The 720p video samples use synthetic color fields and an animated marker. To regenerate them with FFmpeg, run `python3 tests/m21_media_codec/generate_samples.py --scratch build-host/tmp` with a writable scratch directory under the worktree.

WebCodecs consumes length-prefixed samples with a decoder configuration record. When the guest provides Annex B parameter sets, the bridge feeds them in-band on key frames. [AVC WebCodecs registration](https://www.w3.org/TR/webcodecs-avc-codec-registration/), [HEVC WebCodecs registration](https://www.w3.org/TR/webcodecs-hevc-codec-registration/).
