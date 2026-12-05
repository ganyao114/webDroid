package com.wasmandroid.video;

import android.app.Activity;
import android.content.Intent;
import android.content.res.Resources;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Point;
import android.graphics.Rect;
import android.graphics.SurfaceTexture;
import android.media.AudioDeviceInfo;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioTrack;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLSurface;
import android.opengl.GLES20;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.util.DisplayMetrics;
import android.view.Choreographer;
import android.view.Surface;
import android.view.SurfaceControl;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.TextureView;
import android.view.View;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.TextView;

import java.io.DataInputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.ArrayDeque;

public class MediaActivity extends Activity {
    private static final int WIDTH = 1280;
    private static final int HEIGHT = 720;
    private static final int VIDEO_X = 16;
    private static final int VIDEO_Y = 32;
    private static final int FLUSH_AFTER = 6;
    private static final int CONTROL_FLUSH_AFTER = 24;
    private static final int DECODE_AHEAD = 4;
    private final MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
    private ByteBuffer[] legacy;
    private ByteBuffer[] legacyOutput;
    private MediaCodec javaCodec;
    private long ndkCodec;
    private AudioTrack audio;
    private final short[] tone = new short[800];
    private final Choreographer.FrameCallback frame = this::tick;
    private Surface ownedSurface;
    private SurfaceControl videoControl;
    private DummyOutput dummy;
    private SurfaceView surfaceView;
    private TextureView textureView;
    private TextView status;
    private String mime;
    private byte[] config;
    private byte[][] samples;
    private boolean[] keyFrames;
    private int submitted;
    private int dequeued;
    private boolean sentEos;
    private boolean formatChanged;
    private boolean flushed;
    private boolean complete;
    private boolean running;
    private HandlerThread callbackThread;
    private PlaybackCallback callback;
    private int callbackInput = -1;
    private final ArrayDeque<Output> callbackOutputs = new ArrayDeque<>();
    private boolean restartPending;
    private boolean rebindRequested;

    public static class NativeAudioProbe extends Activity {
        private final byte[] pcm = new byte[192];
        private final Handler handler = new Handler(Looper.getMainLooper());
        private final byte[][] retained = new byte[128][];
        private AudioTrack track;
        private TextView status;
        private int allocationTurns;

        @Override protected void onCreate(Bundle state) {
            super.onCreate(state);
            System.loadLibrary("m21_codec");
            status = new TextView(this);
            status.setText("Testing worker PCM");
            setContentView(status);

            int minimum = AudioTrack.getMinBufferSize(48000, AudioFormat.CHANNEL_OUT_MONO,
                    AudioFormat.ENCODING_PCM_16BIT);
            check(minimum == 11520, "120 ms PCM buffer at 48 kHz");
            track = new AudioTrack(AudioManager.STREAM_MUSIC, 48000, AudioFormat.CHANNEL_OUT_MONO,
                    AudioFormat.ENCODING_PCM_16BIT, pcm.length, AudioTrack.MODE_STREAM);
            check(track.getBufferCapacityInFrames() == minimum / 2, "Raise an undersized streaming buffer");
            track.play();
            check(nativeStartAudioProbe(track, pcm), "Start attached audio worker");
            handler.post(this::checkAudio);
        }

        private void checkAudio() {
            for (int i = 0; i < 8192; ++i) retained[i % retained.length] = new byte[16 + (i % 8)];
            int result = nativeAudioProbeResult();
            check(result >= 0, "Worker JNI PCM result " + result);
            if (++allocationTurns < 8 || result == 0) {
                handler.postDelayed(this::checkAudio, 10);
                return;
            }
            check(result == 1 && pcm[0] == 37, "PCM array retains the committed worker write");
            track.stop();
            check(track.getPlaybackHeadPosition() == 0, "Stopping clears the playback head");
            track.release();
            status.setText("Worker PCM passed");
        }
    }

    public static class JavaHevc extends MediaActivity {
        @Override boolean hevc() { return true; }
        @Override boolean recordDescription() { return true; }
    }

    public static class AsyncAvc extends MediaActivity {
        @Override boolean async() { return true; }
    }

    public static class AsyncHevc extends JavaHevc {
        @Override boolean async() { return true; }
    }

    public static class AsyncError extends AsyncAvc {
        @Override boolean expectDecoderError() { return true; }
    }

    public static class DisplayHandoff extends MediaActivity {
        @Override boolean rebindFromMainMessage() { return true; }
    }

    public static class SurfaceControlHandoff extends MediaActivity {
        @Override boolean surfaceControlHandoff() { return true; }
    }

    public static class Rebind extends MediaActivity {
        @Override boolean rebindDuringDraw() { return true; }
    }

    public static class RebindControls extends Activity {
        private static MediaActivity player;
        private static boolean showing;

        @Override protected void onCreate(Bundle state) {
            super.onCreate(state);
            FrameLayout root = new FrameLayout(this);
            TextView status = new TextView(this);
            status.setTextColor(Color.WHITE);
            status.setText("Decoding video");
            place(root, status, VIDEO_X, 280, 256, 40);
            player.status = status;
            Button stop = new Button(this);
            stop.setText("Stop video");
            stop.setOnClickListener(view -> player.stop());
            place(root, stop, VIDEO_X, 326, 180, 48);
            setContentView(root);
            showing = true;
        }

        @Override protected void onDestroy() {
            showing = false;
            player = null;
            super.onDestroy();
        }
    }

    public static class NdkAvc extends MediaActivity {
        @Override boolean ndk() { return true; }
        @Override boolean recordDescription() { return true; }
    }

    public static class NdkHevc extends MediaActivity {
        @Override boolean hevc() { return true; }
        @Override boolean ndk() { return true; }
    }

    boolean hevc() { return false; }
    boolean ndk() { return false; }
    boolean recordDescription() { return false; }
    boolean async() { return false; }
    boolean expectDecoderError() { return false; }
    boolean rebindFromMainMessage() { return false; }
    boolean rebindDuringDraw() { return false; }
    boolean surfaceControlHandoff() { return false; }

    private static final class Output {
        final int index;
        final MediaCodec.BufferInfo info;

        Output(int index, MediaCodec.BufferInfo info) {
            this.index = index;
            this.info = info;
        }
    }

    private final class PlaybackCallback extends MediaCodec.Callback {
        private final Looper looper;

        PlaybackCallback(Looper looper) { this.looper = looper; }

        private void verify(MediaCodec codec) {
            check(Looper.myLooper() == looper, "MediaCodec callback ran on the selected Looper");
            check(this == callback && codec == javaCodec && running && !complete && !restartPending,
                    "Callback belongs to the active codec execution");
        }

        @Override public void onInputBufferAvailable(MediaCodec codec, int index) {
            synchronized (MediaActivity.this) {
                verify(codec);
                check(callbackInput < 0 && codec.getInputBuffer(index) != null, "Input index is leased once");
                callbackInput = index;
            }
        }

        @Override public void onOutputFormatChanged(MediaCodec codec, MediaFormat format) {
            synchronized (MediaActivity.this) {
                verify(codec);
                check(!formatChanged, "One output format callback per stream");
                checkOutputFormat(format);
                formatChanged = true;
            }
        }

        @Override public void onOutputBufferAvailable(MediaCodec codec, int index, MediaCodec.BufferInfo buffer) {
            synchronized (MediaActivity.this) {
                verify(codec);
                check(formatChanged, "Output format callback precedes buffers");
                callbackOutputs.add(new Output(index, buffer));
            }
        }

        @Override public void onError(MediaCodec codec, MediaCodec.CodecException error) {
            synchronized (MediaActivity.this) {
                verify(codec);
                if (!expectDecoderError()) throw error;
                check(error.getMessage().equals("WebCodecs decoder failed"), "Decoder error payload");
                codec.reset();
                codec.release();
                javaCodec = null;
                complete = true;
                status.setText("Decoder error handled");
            }
        }
    }

    private static final class DummyOutput implements AutoCloseable {
        final EGLDisplay display = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
        final EGLContext context;
        final EGLSurface pbuffer;
        final int[] textureName = new int[1];
        final SurfaceTexture texture;
        final Surface surface;

        DummyOutput() {
            int[] version = new int[2];
            check(EGL14.eglInitialize(display, version, 0, version, 1), "Initialize EGL display");
            EGLConfig[] configs = new EGLConfig[1];
            int[] count = new int[1];
            int[] attributes = {EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT,
                    EGL14.EGL_SURFACE_TYPE, EGL14.EGL_PBUFFER_BIT, EGL14.EGL_NONE};
            check(EGL14.eglChooseConfig(display, attributes, 0, configs, 0, 1, count, 0)
                    && count[0] == 1, "Choose EGL pbuffer config");
            context = EGL14.eglCreateContext(display, configs[0], EGL14.EGL_NO_CONTEXT,
                    new int[] {EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE}, 0);
            check(!EGL14.EGL_NO_CONTEXT.equals(context), "Create EGL context");
            check(EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, context),
                    "Bind surfaceless EGL context");
            pbuffer = EGL14.eglCreatePbufferSurface(display, configs[0],
                    new int[] {EGL14.EGL_WIDTH, 1, EGL14.EGL_HEIGHT, 1, EGL14.EGL_NONE}, 0);
            check(!EGL14.EGL_NO_SURFACE.equals(pbuffer)
                    && EGL14.eglMakeCurrent(display, pbuffer, pbuffer, context), "Bind EGL pbuffer");
            GLES20.glGenTextures(1, textureName, 0);
            check(textureName[0] != 0 && GLES20.glGetError() == GLES20.GL_NO_ERROR, "Allocate texture");
            texture = new SurfaceTexture(textureName[0]);
            surface = new Surface(texture);
        }

        @Override public void close() {
            surface.release();
            texture.release();
            GLES20.glDeleteTextures(1, textureName, 0);
            check(EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE,
                    EGL14.EGL_NO_CONTEXT), "Unbind EGL context");
            check(EGL14.eglDestroySurface(display, pbuffer) && EGL14.eglDestroyContext(display, context)
                    && EGL14.eglReleaseThread() && EGL14.eglTerminate(display), "Release EGL resources");
        }
    }

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        if (!getDataDir().getPath().equals(getApplicationInfo().dataDir)) {
            throw new AssertionError("Expected application metadata to name the app data directory");
        }
        AudioManager manager = (AudioManager) getSystemService(AUDIO_SERVICE);
        AudioDeviceInfo[] outputs = manager.getDevices(AudioManager.GET_DEVICES_OUTPUTS);
        if (outputs.length != 1 || !outputs[0].isSink() || outputs[0].getSampleRates()[0] != 48000 ||
                manager.getDevices(AudioManager.GET_DEVICES_INPUTS).length != 0) {
            throw new AssertionError("Expected the embedded 48 kHz output route");
        }
        mime = hevc() ? MediaFormat.MIMETYPE_VIDEO_HEVC : MediaFormat.MIMETYPE_VIDEO_AVC;
        FrameLayout root = rebindDuringDraw() ? new FrameLayout(this) {
            @Override protected void dispatchDraw(Canvas canvas) {
                super.dispatchDraw(canvas);
                // Rebind after recording the TextureView in the background window.
                // The translucent window's recording starts immediately after this.
                if (RebindControls.showing && dummy != null && rebindRequested) moveOutputToView();
            }
        } : new FrameLayout(this);
        root.setBackgroundColor(0xff101010);
        if (ndk() || (hevc() && !async())) System.loadLibrary("m21_codec");
        if (ndk() || surfaceControlHandoff()) {
            SurfaceView view = surfaceView = new SurfaceView(this);
            view.getHolder().addCallback(new SurfaceHolder.Callback() {
                @Override public void surfaceCreated(SurfaceHolder holder) {
                    SurfaceControl control = view.getSurfaceControl();
                    check(control != null && control.isValid(), "Surface control is live in surfaceCreated");
                    if (surfaceControlHandoff()) {
                        videoControl = new SurfaceControl.Builder().setName("Detached decoder output")
                                .setBufferSize(1, 1).build();
                        ownedSurface = new Surface(videoControl);
                        check(videoControl.isValid() && ownedSurface.isValid(), "Detached producer is valid");
                        open(ownedSurface);
                    } else {
                        open(holder.getSurface());
                    }
                }
                @Override public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {}
                @Override public void surfaceDestroyed(SurfaceHolder holder) { stop(); }
            });
            place(root, view, VIDEO_X, VIDEO_Y, 256, 240);
        } else {
            textureView = new TextureView(this);
            textureView.setAlpha(0.8f);
            textureView.setSurfaceTextureListener(new TextureView.SurfaceTextureListener() {
                @Override public void onSurfaceTextureAvailable(SurfaceTexture texture, int width, int height) {
                    ownedSurface = new Surface(texture);
                    open(ownedSurface);
                }
                @Override public void onSurfaceTextureSizeChanged(SurfaceTexture texture, int width, int height) {}
                @Override public boolean onSurfaceTextureDestroyed(SurfaceTexture texture) {
                    stop();
                    return true;
                }
                @Override public void onSurfaceTextureUpdated(SurfaceTexture texture) {}
            });
            place(root, textureView, VIDEO_X, VIDEO_Y, 256, 240);
        }

        TextView overlay = new TextView(this);
        overlay.setBackgroundColor(0xff244fff);
        overlay.setTextColor(Color.WHITE);
        overlay.setText("VIDEO OVERLAY");
        place(root, overlay, 105, 133, 82, 48);
        status = new TextView(this);
        status.setTextColor(Color.WHITE);
        status.setText("Waiting for video");
        place(root, status, VIDEO_X, 280, 256, 40);
        Button stop = new Button(this);
        stop.setText("Stop video");
        stop.setOnClickListener(view -> {
            if (surfaceView == null) {
                stop();
                return;
            }
            SurfaceControl control = surfaceView.getSurfaceControl();
            surfaceView.setVisibility(View.GONE);
            check(control != null && !control.isValid() && surfaceView.getSurfaceControl() == null,
                    "Hiding the SurfaceView invalidates its control");
        });
        place(root, stop, VIDEO_X, 326, 180, 48);
        setContentView(root);
    }

    private static void place(FrameLayout root, View view, int x, int y, int width, int height) {
        FrameLayout.LayoutParams layout = new FrameLayout.LayoutParams(width, height);
        layout.leftMargin = x;
        layout.topMargin = y;
        root.addView(view, layout);
    }

    private static byte[] bytes(DataInputStream input) throws IOException {
        byte[] bytes = new byte[input.readInt()];
        input.readFully(bytes);
        return bytes;
    }

    private synchronized void open(Surface surface) {
        if (running) return;
        byte[] csd0;
        try (DataInputStream input = new DataInputStream(getAssets().open(hevc() ? "hevc.clip" : "avc.clip"))) {
            csd0 = bytes(input);
            config = bytes(input);
            byte[] description = bytes(input);
            if (recordDescription()) {
                csd0 = description;
                config = description;
            }
            int count = input.readInt();
            samples = new byte[count][];
            keyFrames = new boolean[count];
            for (int i = 0; i < count; ++i) {
                keyFrames[i] = input.readBoolean();
                samples[i] = bytes(input);
            }
            if (ndk()) {
                ndkCodec = nativeOpen(mime, surface, csd0, WIDTH, HEIGHT);
                check(ndkCodec != 0, "Configure and start NDK decoder");
            } else {
                MediaFormat format = MediaFormat.createVideoFormat(mime, WIDTH, HEIGHT);
                format.setInteger(MediaFormat.KEY_ROTATION, 90);
                if (hevc()) {
                    format.setByteBuffer("csd-0", ByteBuffer.wrap(csd0));
                    if (!recordDescription()) format.setByteBuffer("csd-1", ByteBuffer.wrap(config));
                } else {
                    // Supply the AVC parameter sets with the first access unit.
                    byte[] first = new byte[csd0.length + config.length + samples[0].length];
                    System.arraycopy(csd0, 0, first, 0, csd0.length);
                    System.arraycopy(config, 0, first, csd0.length, config.length);
                    System.arraycopy(samples[0], 0, first, csd0.length + config.length, samples[0].length);
                    samples[0] = first;
                    config = null;
                }
                String name = new MediaCodecList(MediaCodecList.REGULAR_CODECS).findDecoderForFormat(format);
                check(name != null && name.startsWith("c2.webdroid.webcodecs."), "Find hardware decoder");
                javaCodec = hevc() ? MediaCodec.createByCodecName(name) : MediaCodec.createDecoderByType(mime);
                MediaCodecInfo hardware = javaCodec.getCodecInfo();
                check(hardware.isHardwareAccelerated() && !hardware.isSoftwareOnly() && !hardware.isEncoder(),
                        "Hardware codec attributes");
                MediaCodecInfo.CodecCapabilities caps = hardware.getCapabilitiesForType(mime);
                check(caps.colorFormats[0] == MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface
                        && caps.isFormatSupported(format), "Surface capabilities");
                verifyVideoCapabilities(name, hardware, caps);
                if (!hevc() && !surfaceControlHandoff()) dummy = new DummyOutput();
                Surface output = dummy == null ? surface : dummy.surface;
                if (async()) prepareCallback(format, output);
                javaCodec.configure(format, output, null, 0);
                javaCodec.start();
                if (async()) {
                    expectIllegalState(() -> javaCodec.dequeueInputBuffer(0), "Synchronous input dequeue in async mode");
                    expectIllegalState(() -> javaCodec.dequeueOutputBuffer(info, 0), "Synchronous output dequeue in async mode");
                    expectIllegalState(javaCodec::getInputBuffers, "Legacy input buffers in async mode");
                    expectIllegalState(javaCodec::getOutputBuffers, "Legacy output buffers in async mode");
                } else if (hevc()) {
                    legacy = javaCodec.getInputBuffers();
                    legacyOutput = javaCodec.getOutputBuffers();
                }
            }
        } catch (IOException e) {
            throw new IllegalStateException(e);
        }
        audio = new AudioTrack(AudioManager.STREAM_MUSIC, 48000, AudioFormat.CHANNEL_OUT_MONO,
                AudioFormat.ENCODING_PCM_16BIT, 16384, AudioTrack.MODE_STREAM);
        check(audio.getState() == AudioTrack.STATE_INITIALIZED, "48 kHz AudioTrack");
        for (int i = 0; i < tone.length; ++i) tone[i] = (short) ((i % 100 < 50) ? 1000 : -1000);
        audio.play();
        submitted = dequeued = 0;
        flushed = sentEos = formatChanged = complete = false;
        rebindRequested = false;
        running = true;
        status.setText("Decoding video");
        Choreographer.getInstance().postFrameCallback(frame);
    }

    private void verifyVideoCapabilities(String name, MediaCodecInfo info, MediaCodecInfo.CodecCapabilities caps) {
        check(name.equals(info.getName()) && name.equals(info.getCanonicalName()) && !info.isAlias(),
                "Canonical decoder identity");
        check(caps.getMaxSupportedInstances() == 4, "Concurrent decoder instances");
        MediaCodecInfo.VideoCapabilities video = caps.getVideoCapabilities();
        check(video.areSizeAndRateSupported(1920, 1080, 60)
                && video.getSupportedWidths().getUpper() >= 1920 && video.getSupportedHeights().getUpper() >= 1080,
                "1080p60 decoder capability");

        int first = hevc() ? MediaCodecInfo.CodecProfileLevel.HEVCProfileMain
                : MediaCodecInfo.CodecProfileLevel.AVCProfileBaseline;
        int second = hevc() ? MediaCodecInfo.CodecProfileLevel.HEVCProfileMain10
                : MediaCodecInfo.CodecProfileLevel.AVCProfileHigh;
        int level = hevc() ? MediaCodecInfo.CodecProfileLevel.HEVCMainTierLevel51
                : MediaCodecInfo.CodecProfileLevel.AVCLevel52;
        boolean foundFirst = false;
        boolean foundSecond = false;
        for (MediaCodecInfo.CodecProfileLevel profile : caps.profileLevels) {
            if (profile.level == level) {
                foundFirst |= profile.profile == first;
                foundSecond |= profile.profile == second;
            }
        }
        check(foundFirst && foundSecond, "Decoder profiles and levels");

        boolean enumerated = false;
        for (int index = 0; index < MediaCodecList.getCodecCount(); ++index) {
            MediaCodecInfo candidate = MediaCodecList.getCodecInfoAt(index);
            if (name.equals(candidate.getName())) {
                enumerated = candidate.isHardwareAccelerated() && !candidate.isSoftwareOnly()
                        && candidate.getCapabilitiesForType(mime).getVideoCapabilities() != null;
                break;
            }
        }
        check(enumerated, "Legacy MediaCodecList hardware decoder enumeration");
    }

    private void prepareCallback(MediaFormat format, Surface surface) throws IOException {
        Handler handler = null;
        if (hevc()) {
            callbackThread = new HandlerThread("MediaCodec callback test");
            callbackThread.start();
            handler = new Handler(callbackThread.getLooper());
        }
        Looper looper = handler == null ? Looper.getMainLooper() : handler.getLooper();
        PlaybackCallback retired = new PlaybackCallback(looper);
        javaCodec.setCallback(retired, handler);
        javaCodec.setCallback(null);
        checkSynchronousStart(javaCodec, format, surface);
        for (Runnable end : new Runnable[] {javaCodec::stop, javaCodec::reset}) {
            javaCodec.setCallback(retired, handler);
            javaCodec.configure(format, surface, null, 0);
            javaCodec.start();
            end.run();
            checkSynchronousStart(javaCodec, format, surface);
        }
        MediaCodec released = MediaCodec.createDecoderByType(mime);
        try {
            released.setCallback(retired, handler);
            released.configure(format, surface, null, 0);
            released.start();
        } finally {
            released.release();
        }
        callback = new PlaybackCallback(looper);
        javaCodec.setCallback(callback, handler);
    }

    private static void checkSynchronousStart(MediaCodec codec, MediaFormat format, Surface surface) {
        codec.configure(format, surface, null, 0);
        codec.start();
        check(codec.dequeueInputBuffer(0) >= 0, "Callback cleared before synchronous configure");
        codec.stop();
    }

    private static void check(boolean result, String operation) {
        if (!result) throw new IllegalStateException(operation);
    }

    private static void expectIllegalState(Runnable action, String operation) {
        try {
            action.run();
        } catch (IllegalStateException expected) {
            return;
        }
        throw new AssertionError(operation);
    }

    private boolean queue(byte[] bytes, int flags, long pts) {
        if (ndk()) {
            int result = nativeQueue(ndkCodec, bytes, pts, flags);
            check(result == 0 || result == -1, "Queue NDK buffer " + result);
            return result == 0;
        }
        int index = async() ? callbackInput : javaCodec.dequeueInputBuffer(0);
        if (index == MediaCodec.INFO_TRY_AGAIN_LATER) return false;
        check(index >= 0, "Dequeue Java input buffer");
        if (bytes.length != 0) {
            ByteBuffer data = (legacy != null ? legacy[index] : javaCodec.getInputBuffer(index));
            data.position(3);
            data.put(bytes);
        }
        callbackInput = -1;
        javaCodec.queueInputBuffer(index, 3, bytes.length, pts, flags);
        return true;
    }

    private static void checkOutputFormat(MediaFormat actual) {
        check(actual.getInteger(MediaFormat.KEY_WIDTH) == WIDTH
                && actual.getInteger(MediaFormat.KEY_HEIGHT) == HEIGHT
                && actual.getInteger(MediaFormat.KEY_COLOR_FORMAT) ==
                MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface, "Java output format " + actual);
    }

    private long output(boolean render) {
        if (ndk()) {
            return nativeOutput(ndkCodec, render, WIDTH, HEIGHT);
        }
        int index;
        MediaCodec.BufferInfo buffer;
        if (async()) {
            Output output = callbackOutputs.poll();
            if (output == null) return MediaCodec.INFO_TRY_AGAIN_LATER;
            index = output.index;
            buffer = output.info;
        } else {
            index = javaCodec.dequeueOutputBuffer(info, 0);
            if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) checkOutputFormat(javaCodec.getOutputFormat());
            if (index < 0) return index;
            buffer = info;
        }
        boolean eos = (buffer.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0;
        check(buffer.offset == 0 && (eos ? buffer.size == 0 : buffer.size > 0), "Java output buffer info");
        check(javaCodec.getOutputBuffer(index) == null, "Surface output stays on GPU");
        if (legacyOutput != null) {
            check(index < legacyOutput.length, "Legacy Surface output index");
            ByteBuffer slot = legacyOutput[index];
            check(slot != null && slot.isDirect() && slot.isReadOnly() && nativeLegacySurfaceBuffer(slot),
                    "Legacy Surface output provides a read-only native placeholder");
        }
        javaCodec.releaseOutputBuffer(index, render && !eos);
        return eos ? -3 : buffer.presentationTimeUs;
    }

    private void drainFrame() {
        boolean render = dequeued != 0 && (!rebindFromMainMessage() || dummy == null);
        long pts = output(render);
        if (pts == -2) {
            formatChanged = true;
            pts = output(render);
        }
        if (pts == -1) return;
        if (pts == -3) {
            check(formatChanged && dequeued == samples.length, "EOS after all decoded frames");
            complete = true;
            status.setText("Playback complete");
            return;
        }
        check(formatChanged && pts == dequeued * 1000000L / 60, "Video timestamp " + pts);
        ++dequeued;
    }

    private void moveOutputToView() {
        long timestamp = dummy.texture.getTimestamp();
        check(rebindFromMainMessage() ? timestamp == 0 : timestamp > 0,
                "Only rendered frames advance the dummy Surface timestamp");
        javaCodec.setOutputSurface(ownedSurface);
        dummy.close();
        dummy = null;
    }

    private void moveOutputUsingSystemDisplay() {
        DisplayMetrics system = Resources.getSystem().getDisplayMetrics();
        DisplayMetrics app = getResources().getDisplayMetrics();
        // Normalize an offset in host-display coordinates before attaching the video.
        int y = app.heightPixels + 17;
        int height = system.heightPixels;
        while (y > height) y -= height;
        check(y == 17 && height == app.heightPixels && system.widthPixels == app.widthPixels
                        && system.densityDpi == app.densityDpi,
                "The main Looper sees the foreground system display");
        moveOutputToView();
    }

    private void advanceSurfaceControlHandoff() {
        SurfaceControl parent = surfaceView.getSurfaceControl();
        try (SurfaceControl.Transaction transaction = new SurfaceControl.Transaction()) {
            switch (dequeued) {
                case 3:
                    try (SurfaceControl.Transaction attachment = new SurfaceControl.Transaction()) {
                        attachment.reparent(videoControl, parent).setBufferSize(videoControl, 256, 240)
                                .setVisibility(videoControl, true).setLayer(videoControl, 1)
                                .setAlpha(videoControl, 0.5f).setPosition(videoControl, 8, 6)
                                .setCrop(videoControl, new Rect(0, 0, 236, 220))
                                .setGeometry(videoControl, null, new Rect(4, 4, 252, 236), Surface.ROTATION_0);
                        transaction.merge(attachment);
                        attachment.apply();
                    }
                    transaction.apply();
                    Point size = (Point) Surface.class.getMethod("getDefaultSize").invoke(ownedSurface);
                    check(size.x == 256 && size.y == 240, "Reparent resizes the original producer");
                    transaction.setVisibility(videoControl, false); // Closing discards the unapplied hide.
                    break;
                case 7:
                    transaction.reparent(videoControl, null).apply();
                    check(videoControl.isValid() && ownedSurface.isValid(), "Detach preserves the producer");
                    break;
                case 10:
                    transaction.reparent(videoControl, parent).setVisibility(videoControl, true).apply();
                    break;
                case 13:
                    transaction.setVisibility(videoControl, false).apply();
                    break;
                case 15:
                    transaction.setVisibility(videoControl, true).apply();
                    break;
                case 17:
                    videoControl.release();
                    check(!videoControl.isValid() && !ownedSurface.isValid(), "Release invalidates the producer");
                    break;
                case 19:
                    videoControl = new SurfaceControl.Builder().setName("Replacement decoder output")
                            .setBufferSize(256, 240).setParent(parent).setHidden(false).build();
                    Surface.class.getMethod("copyFrom", SurfaceControl.class).invoke(ownedSurface, videoControl);
                    check(ownedSurface.isValid(), "Copy a live SurfaceControl producer");
                    javaCodec.setOutputSurface(ownedSurface);
                    break;
                default:
                    break;
            }
        } catch (ReflectiveOperationException error) {
            throw new IllegalStateException(error);
        }
    }

    private synchronized void tick(long time) {
        if (!running) return;
        audio.write(tone, 0, tone.length, AudioTrack.WRITE_NON_BLOCKING);
        if (!complete) {
            if (restartPending) {
                restartPending = false;
                javaCodec.start();
            }
            // Give the decoder a head start and release at most one frame per vsync.
            if (submitted >= DECODE_AHEAD) {
                int before = dequeued;
                drainFrame();
                if (surfaceControlHandoff() && !flushed && dequeued != before) advanceSurfaceControlHandoff();
            }

            if (dummy != null && dequeued >= 3 && !rebindRequested) {
                rebindRequested = true;
                if (rebindDuringDraw()) {
                    RebindControls.player = this;
                    startActivity(new Intent(this, RebindControls.class));
                } else if (rebindFromMainMessage()) {
                    new Handler(Looper.getMainLooper()).post(this::moveOutputUsingSystemDisplay);
                } else {
                    moveOutputToView();
                }
            }

            int flushAfter = surfaceControlHandoff() ? CONTROL_FLUSH_AFTER : rebindDuringDraw() ? 42 : FLUSH_AFTER;
            if (rebindFromMainMessage()) flushAfter += 2;
            if (!flushed && dequeued == flushAfter && (!async() || callbackInput >= 0)) {
                if (ndk()) check(nativeFlush(ndkCodec) == 0, "Flush NDK decoder");
                else javaCodec.flush();
                if (async()) {
                    check(javaCodec.getInputBuffer(callbackInput) == null,
                            "Flush returns an outstanding input to the codec");
                    callbackInput = -1;
                    callbackOutputs.clear();
                    restartPending = true;
                    javaCodec.flush();
                }
                submitted = dequeued = 0;
                formatChanged = false;
                flushed = true;
                if (textureView != null) {
                    Surface replacement = new Surface(textureView.getSurfaceTexture());
                    javaCodec.setOutputSurface(replacement);
                    ownedSurface.release();
                    ownedSurface = replacement;
                }
            }
            if (config != null && queue(config, MediaCodec.BUFFER_FLAG_CODEC_CONFIG, 0)) config = null;
            int limit = flushed ? samples.length : flushAfter;
            if (config == null && submitted < limit) {
                if (queue(samples[submitted], keyFrames[submitted] ? MediaCodec.BUFFER_FLAG_KEY_FRAME : 0,
                          submitted * 1000000L / 60)) ++submitted;
            } else if (submitted == samples.length && !sentEos) {
                sentEos = queue(new byte[0], MediaCodec.BUFFER_FLAG_END_OF_STREAM, submitted * 1000000L / 60);
            }
        }
        Choreographer.getInstance().postFrameCallback(frame);
    }

    private synchronized void stop() {
        if (!running) return;
        running = false;
        Choreographer.getInstance().removeFrameCallback(frame);
        if (ndkCodec != 0) {
            check(nativeClose(ndkCodec) == 0, "Stop/delete NDK decoder");
            ndkCodec = 0;
        }
        if (javaCodec != null) {
            javaCodec.stop();
            javaCodec.release();
            javaCodec = null;
        }
        if (callbackThread != null) {
            callbackThread.quit();
            callbackThread = null;
        }
        callback = null;
        callbackInput = -1;
        callbackOutputs.clear();
        restartPending = false;
        if (dummy != null) {
            dummy.close();
            dummy = null;
        }
        audio.stop();
        audio.release();
        if (ownedSurface != null) {
            ownedSurface.release();
            ownedSurface = null;
        }
        if (videoControl != null) {
            videoControl.release();
            videoControl = null;
        }
        status.setText("Playback stopped");
    }

    @Override protected void onDestroy() {
        stop();
        super.onDestroy();
    }

    private static native boolean nativeLegacySurfaceBuffer(ByteBuffer buffer);
    private static native boolean nativeStartAudioProbe(AudioTrack track, byte[] pcm);
    private static native int nativeAudioProbeResult();
    private static native long nativeOpen(String mime, Surface surface, byte[] csd0, int width, int height);
    private static native int nativeQueue(long codec, byte[] frame, long pts, int flags);
    private static native long nativeOutput(long codec, boolean render, int width, int height);
    private static native int nativeFlush(long codec);
    private static native int nativeClose(long codec);
}
