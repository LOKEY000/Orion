package com.orion.emu.widget;

import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.graphics.Bitmap;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.media.MediaMuxer;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.provider.MediaStore;
import android.util.Log;
import android.view.Surface;

import com.orion.emu.hud.PerformanceHud;
import com.orion.emu.xenvironment.components.PulseAudioComponent;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.CopyOnWriteArrayList;

/**
 * In-game recording with almost no cost to the game. Video: the renderer (native, recorder.hpp) copies each finished frame into the input
 * Surface of the phone's hardware video encoder (no MediaProjection, no permission popup, no touch buttons in the video). Sound: PulseAudio's
 * monitor is read by PulseAudioComponent.openRecordingTap and encoded to AAC here; without it the video is silent. The performance display can
 * be drawn into the video too (see RecordingSettings).
 *
 * start() and stop() wait for the render thread: call them off the UI thread. Stop the recording when the activity pauses.
 */
public class GameRecorder {
    private static final String TAG = "GameRecorder";
    private static final int SAMPLE_RATE = 48000;
    private static final int CHUNK_BYTES = 1024 * 4;            // 1024 frames of 16-bit stereo: one AAC frame
    private static final long AUDIO_LEAD_US = 40_000;          // the copy of the sound runs this far behind the picture
    private static final long BASE_LEAD_US = 50_000;           // so no time stamp is negative

    private final Context context;
    private final XServerView view;
    private final PulseAudioComponent pulse;                    // null: no sound
    private final PerformanceHud hud;                           // null: no performance display to draw into the video
    private final Handler main = new Handler(Looper.getMainLooper());

    private MediaCodec encoder, audioEncoder;
    private MediaMuxer muxer;
    private ParcelFileDescriptor pfd;
    private Uri uri;
    private File file;
    private Surface inputSurface;
    private InputStream audioIn;
    private Thread drainThread, audioThread;
    private volatile boolean recording, starting, audioRunning, overlayOn;
    private volatile boolean hasAudio;
    private volatile String audioError = "";
    private long baseUs;
    private int videoTrack = -1, audioTrack = -1;
    private boolean muxerStarted;
    private final List<Pending> pending = new ArrayList<>();

    // pausing: frames stop coming, and what follows is moved back by the time paused, so the file has no gap
    private volatile boolean paused;
    private volatile long startUs, pauseStartUs, pausedTotalUs;
    private final CopyOnWriteArrayList<long[]> pauses = new CopyOnWriteArrayList<>();

    private static class Pending {
        final int track;
        final byte[] data;
        final long ptsUs;
        final int flags;

        Pending(int track, byte[] data, long ptsUs, int flags) {
            this.track = track;
            this.data = data;
            this.ptsUs = ptsUs;
            this.flags = flags;
        }
    }

    public GameRecorder(Context context, XServerView view, PulseAudioComponent pulse, PerformanceHud hud) {
        this.context = context.getApplicationContext();
        this.view = view;
        this.pulse = pulse;
        this.hud = hud;
    }

    public boolean isRecording() {
        return recording || starting;
    }

    /** Whether the recording being made has sound. */
    public boolean hasAudio() {
        return hasAudio;
    }

    /** Why there is no sound; empty when there is, or when sound was switched off in the settings. */
    public String getAudioError() {
        return audioError;
    }

    public boolean isPaused() {
        return paused;
    }

    /** Time recorded so far, not counting the time paused. */
    public long getElapsedMs() {
        if (!recording)
            return 0;
        long now = System.nanoTime() / 1000;
        long total = now - startUs - pausedTotalUs - (paused ? now - pauseStartUs : 0);
        return Math.max(0, total / 1000);
    }

    /** Stops taking frames and sound, or goes on. */
    public synchronized void setPaused(boolean pause) {
        if (!recording || pause == paused)
            return;
        if (pause) {
            view.nativeSetRecordingPaused(true);            // no frame is taken after this call returns ...
            pauseStartUs = System.nanoTime() / 1000;        // ... so every frame taken is stamped before this
            paused = true;
        } else {
            long now = System.nanoTime() / 1000;
            pauses.add(new long[]{pauseStartUs, now});      // known before the first frame after it can arrive
            pausedTotalUs += now - pauseStartUs;
            paused = false;
            view.nativeSetRecordingPaused(false);
        }
    }

    /** @return false when the recording could not begin (no suitable encoder, or the renderer is not ready). */
    public synchronized boolean start(RecordingSettings settings) {
        if (isRecording())
            return true;
        int viewWidth = view.getWidth(), viewHeight = view.getHeight();
        if (viewWidth <= 0 || viewHeight <= 0)
            return false;
        starting = true;
        try {
            // the video has the screen's proportions; the renderer fits the picture into it, with black bars if it ever differs
            int width, height;
            if (viewWidth >= viewHeight) {
                height = Math.min(settings.getShortSide(), viewHeight);
                width = Math.round(viewWidth * (float) height / viewHeight);
            } else {
                width = Math.min(settings.getShortSide(), viewWidth);
                height = Math.round(viewHeight * (float) width / viewWidth);
            }
            int longSide = Math.max(width, height);
            if (longSide > 1920) {                  // hardware encoders are happy up to Full HD everywhere
                float shrink = 1920f / longSide;
                width = Math.round(width * shrink);
                height = Math.round(height * shrink);
            }
            width &= ~1;
            height &= ~1;

            MediaFormat format = videoFormat(settings.getHevc() ? MediaFormat.MIMETYPE_VIDEO_HEVC : MediaFormat.MIMETYPE_VIDEO_AVC, width, height, settings);
            String codecName = new MediaCodecList(MediaCodecList.REGULAR_CODECS).findEncoderForFormat(format);
            if (codecName == null && settings.getHevc()) {          // no H.265 encoder here: H.264 it is
                format = videoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height, settings);
                codecName = new MediaCodecList(MediaCodecList.REGULAR_CODECS).findEncoderForFormat(format);
            }
            if (codecName == null) {
                Log.w(TAG, "no video encoder for " + width + "x" + height);
                return false;
            }
            encoder = MediaCodec.createByCodecName(codecName);
            encoder.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
            inputSurface = encoder.createInputSurface();
            encoder.start();

            openOutput();
            videoTrack = audioTrack = -1;
            muxerStarted = false;
            pending.clear();
            pauses.clear();
            paused = false;
            pausedTotalUs = 0;
            view.nativeSetRecordingPaused(false);
            baseUs = System.nanoTime() / 1000 - BASE_LEAD_US;   // the renderer stamps frames with the same clock

            hasAudio = startAudio(settings.getSound());

            // hand the encoder's surface to the renderer (blocks until the render thread has it)
            if (!view.nativeStartRecording(inputSurface, settings.getFps())) {
                Log.w(TAG, "the renderer could not start recording");
                cleanup(true);
                return false;
            }
            startUs = System.nanoTime() / 1000;
            drainThread = new Thread(this::drain, "GameRecorder-drain");
            drainThread.start();
            recording = true;
            if (settings.getHud() && hud != null) {
                overlayOn = true;
                main.post(hudTick);
            }
            return true;
        } catch (Exception e) {
            Log.e(TAG, "start failed", e);
            cleanup(true);
            return false;
        } finally {
            starting = false;
        }
    }

    private static MediaFormat videoFormat(String mime, int width, int height, RecordingSettings settings) {
        MediaFormat format = MediaFormat.createVideoFormat(mime, width, height);
        format.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
        format.setInteger(MediaFormat.KEY_BIT_RATE, settings.getBitrate());
        format.setInteger(MediaFormat.KEY_FRAME_RATE, settings.getFps());
        format.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 2);
        format.setInteger(MediaFormat.KEY_BITRATE_MODE, MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_VBR);
        if (Build.VERSION.SDK_INT >= 23)
            format.setInteger(MediaFormat.KEY_PRIORITY, 0);         // real time: the encoder works as the frames come
        return format;
    }

    /** Ends the recording and saves it. @param done runs on a worker thread when the file is complete (may be null). */
    public synchronized void stop(final Runnable done) {
        if (!recording)
            return;
        if (paused)
            setPaused(false);
        recording = false;
        overlayOn = false;
        main.removeCallbacks(hudTick);
        new Thread(() -> {
            try {
                view.nativeSetRecordingOverlay(null, 0, 0, 0, 0);
            } catch (Throwable ignored) {
            }
            view.nativeStopRecording();             // the renderer lets go of the encoder's surface first
            audioRunning = false;
            try {
                if (audioThread != null)
                    audioThread.join(2000);         // it ends the sound with its end-of-stream mark
            } catch (InterruptedException ignored) {
            }
            try {
                encoder.signalEndOfInputStream();
            } catch (Exception e) {
                Log.w(TAG, "end of stream", e);
            }
            try {
                if (drainThread != null)
                    drainThread.join(5000);
            } catch (InterruptedException ignored) {
            }
            cleanup(false);
            if (done != null)
                done.run();
        }, "GameRecorder-stop").start();
    }

    // ---- the performance display, drawn into the video

    private final Runnable hudTick = new Runnable() {
        @Override
        public void run() {
            if (!overlayOn)
                return;
            try {
                PerformanceHud.Snapshot snapshot = paused ? null : hud.snapshot();
                if (snapshot == null) {
                    view.nativeSetRecordingOverlay(null, 0, 0, 0, 0);
                } else {
                    Bitmap bitmap = snapshot.getBitmap();
                    ByteBuffer pixels = ByteBuffer.allocateDirect(bitmap.getByteCount());
                    bitmap.copyPixelsToBuffer(pixels);
                    pixels.rewind();
                    view.nativeSetRecordingOverlay(pixels, bitmap.getWidth(), bitmap.getHeight(), snapshot.getLeft(), snapshot.getTop());
                    bitmap.recycle();
                }
            } catch (Throwable e) {
                Log.w(TAG, "performance display not drawn: " + e);
            }
            main.postDelayed(this, 500);
        }
    };

    // ---- sound

    private boolean startAudio(boolean wanted) {
        audioError = "";
        if (!wanted)
            return false;                           // switched off in the settings: nothing to explain
        if (pulse == null) {
            audioError = "PulseAudio is not active (this container or shortcut uses ALSA).";
            return false;
        }
        try {
            InputStream in = pulse.openRecordingTap();
            if (in == null) {
                audioError = pulse.getLastTapError();
                Log.w(TAG, "PulseAudio tap failed: " + audioError);
                return false;
            }
            MediaFormat format = MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_AAC, SAMPLE_RATE, 2);
            format.setInteger(MediaFormat.KEY_AAC_PROFILE, MediaCodecInfo.CodecProfileLevel.AACObjectLC);
            format.setInteger(MediaFormat.KEY_BIT_RATE, 128_000);
            format.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, CHUNK_BYTES * 2);
            audioEncoder = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_AUDIO_AAC);
            audioEncoder.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
            audioEncoder.start();
            audioIn = in;
            audioRunning = true;
            audioThread = new Thread(this::feedAudio, "GameRecorder-audio");
            audioThread.start();
            return true;
        } catch (Exception e) {
            audioError = "Audio encoder error: " + e;
            Log.w(TAG, "sound recording not started: " + e);
            stopAudio();
            return false;
        }
    }

    /** Reads what PulseAudio plays and gives it to the AAC encoder; silence stands in while nothing comes, so the track never stalls the file. */
    private void feedAudio() {
        final long startedUs = System.nanoTime() / 1000;
        final byte[] buf = new byte[CHUNK_BYTES];
        long fedFrames = 0;
        try {
            while (audioRunning) {
                int available = 0;
                try {
                    available = audioIn.available();
                } catch (IOException ignored) {
                }
                if (paused) {                       // what is played meanwhile is not wanted; nothing is fed, so time stands still
                    while (available > 0) {
                        int n = audioIn.read(buf, 0, Math.min(available, buf.length));
                        if (n <= 0) break;
                        available -= n;
                    }
                    Thread.sleep(10);
                    continue;
                }
                long dueFrames = (System.nanoTime() / 1000 - startedUs - pausedTotalUs) * SAMPLE_RATE / 1_000_000L;
                if (available >= CHUNK_BYTES) {
                    readFully(buf, CHUNK_BYTES);
                } else if (dueFrames - fedFrames >= 3 * 1024) {      // well behind the clock: what there is, then silence
                    int have = available - available % 4;
                    if (have > 0)
                        readFully(buf, have);
                    java.util.Arrays.fill(buf, have, CHUNK_BYTES, (byte) 0);
                } else {
                    Thread.sleep(5);
                    continue;
                }
                long ptsUs = startedUs + fedFrames * 1_000_000L / SAMPLE_RATE - AUDIO_LEAD_US;
                if (!queueAudio(buf, CHUNK_BYTES, ptsUs, 0))
                    continue;
                fedFrames += CHUNK_BYTES / 4;
            }
        } catch (Exception e) {
            Log.w(TAG, "sound feed ended: " + e);
        }
        long endPts = startedUs + fedFrames * 1_000_000L / SAMPLE_RATE - AUDIO_LEAD_US;
        try {
            queueAudio(buf, 0, endPts, MediaCodec.BUFFER_FLAG_END_OF_STREAM);
        } catch (Exception e) {
            Log.w(TAG, "sound end mark: " + e);
        }
    }

    private void readFully(byte[] buf, int count) throws IOException {
        int done = 0;
        while (done < count) {
            int n = audioIn.read(buf, done, count - done);
            if (n < 0)
                throw new IOException("sound stream closed");
            done += n;
        }
    }

    private boolean queueAudio(byte[] data, int size, long ptsUs, int flags) {
        for (int tries = 0; tries < 20; tries++) {
            int index = audioEncoder.dequeueInputBuffer(10_000);
            if (index < 0)
                continue;
            ByteBuffer in = audioEncoder.getInputBuffer(index);
            if (in == null)
                return false;
            in.clear();
            in.put(data, 0, size);
            audioEncoder.queueInputBuffer(index, 0, size, ptsUs, flags);
            return true;
        }
        return false;
    }

    private void stopAudio() {
        audioRunning = false;
        try {
            if (audioIn != null)
                audioIn.close();
        } catch (IOException ignored) {
        }
        audioIn = null;
        if (pulse != null)
            pulse.stopRecordingTap();
        try {
            if (audioEncoder != null)
                audioEncoder.stop();
        } catch (Exception ignored) {
        }
        try {
            if (audioEncoder != null)
                audioEncoder.release();
        } catch (Exception ignored) {
        }
        audioEncoder = null;
    }

    // ---- output

    /** How much of the paused time lies before a video frame stamped [ptsUs]: that much is taken off its time. */
    private long pausedBefore(long ptsUs) {
        long total = 0;
        for (long[] pause : pauses)
            if (pause[1] <= ptsUs)
                total += pause[1] - pause[0];
        return total;
    }

    private void drain() {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        boolean videoDone = false, audioDone = audioEncoder == null;
        try {
            while (!(videoDone && audioDone)) {
                if (!videoDone)
                    videoDone = drainOne(encoder, info, true);
                if (!audioDone)
                    audioDone = drainOne(audioEncoder, info, false);
            }
        } catch (Exception e) {
            Log.e(TAG, "encoder loop failed", e);
        }
    }

    /** Takes what the encoder has ready; true once its end of stream came. */
    private boolean drainOne(MediaCodec codec, MediaCodec.BufferInfo info, boolean video) {
        while (true) {
            int index = codec.dequeueOutputBuffer(info, 5_000);
            if (index == MediaCodec.INFO_TRY_AGAIN_LATER) {
                return false;
            } else if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                int track = muxer.addTrack(codec.getOutputFormat());
                if (video) videoTrack = track; else audioTrack = track;
                if (videoTrack >= 0 && (audioEncoder == null || audioTrack >= 0)) {
                    muxer.start();
                    muxerStarted = true;
                    for (Pending p : pending)
                        writeSample(p.track, ByteBuffer.wrap(p.data), 0, p.data.length, p.ptsUs, p.flags);
                    pending.clear();
                }
            } else if (index >= 0) {
                ByteBuffer data = codec.getOutputBuffer(index);
                boolean config = (info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0;
                if (!config && info.size > 0 && data != null) {
                    int track = video ? videoTrack : audioTrack;
                    // the file starts at 0, not at the phone's uptime; a video frame also loses the pauses before it (the sound's clock skips them itself)
                    long pts = info.presentationTimeUs - baseUs - (video ? pausedBefore(info.presentationTimeUs) : 0);
                    pts = Math.max(0, pts);
                    if (muxerStarted) {
                        writeSample(track, data, info.offset, info.size, pts, info.flags);
                    } else if (pending.size() < 600) {      // the other track's format has not come yet
                        byte[] copy = new byte[info.size];
                        data.position(info.offset);
                        data.limit(info.offset + info.size);
                        data.get(copy);
                        pending.add(new Pending(track, copy, pts, info.flags));
                    }
                }
                boolean end = (info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0;
                codec.releaseOutputBuffer(index, false);
                if (end)
                    return true;
            }
        }
    }

    private void writeSample(int track, ByteBuffer data, int offset, int size, long ptsUs, int flags) {
        MediaCodec.BufferInfo bi = new MediaCodec.BufferInfo();
        bi.set(0, size, ptsUs, flags & ~MediaCodec.BUFFER_FLAG_END_OF_STREAM);
        data.position(offset);
        data.limit(offset + size);
        try {
            muxer.writeSampleData(track, data, bi);
        } catch (Exception e) {
            Log.w(TAG, "writeSampleData: " + e);
        }
    }

    private void openOutput() throws IOException {
        String name = "Orion_" + new SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(new Date()) + ".mp4";
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            ContentResolver resolver = context.getContentResolver();
            ContentValues values = new ContentValues();
            values.put(MediaStore.Video.Media.DISPLAY_NAME, name);
            values.put(MediaStore.Video.Media.MIME_TYPE, "video/mp4");
            values.put(MediaStore.Video.Media.RELATIVE_PATH, Environment.DIRECTORY_MOVIES + "/Orion");
            values.put(MediaStore.Video.Media.IS_PENDING, 1);
            uri = resolver.insert(MediaStore.Video.Media.EXTERNAL_CONTENT_URI, values);
            if (uri == null)
                throw new IOException("could not create the video entry");
            pfd = resolver.openFileDescriptor(uri, "rw");
            if (pfd == null)
                throw new IOException("could not open the video entry");
            muxer = new MediaMuxer(pfd.getFileDescriptor(), MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4);
        } else {
            File dir = context.getExternalFilesDir(Environment.DIRECTORY_MOVIES);
            if (dir == null)
                throw new IOException("no storage");
            dir.mkdirs();
            file = new File(dir, name);
            muxer = new MediaMuxer(file.getAbsolutePath(), MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4);
        }
    }

    /** @param discard remove the unfinished file (a recording that never started) */
    private void cleanup(boolean discard) {
        overlayOn = false;
        main.removeCallbacks(hudTick);
        if (discard) {
            try {
                view.nativeStopRecording();         // also undoes a start that came late
            } catch (Throwable ignored) {
            }
        }
        stopAudio();
        try {
            if (encoder != null)
                encoder.stop();
        } catch (Exception ignored) {
        }
        try {
            if (encoder != null)
                encoder.release();
        } catch (Exception ignored) {
        }
        encoder = null;
        if (inputSurface != null)
            inputSurface.release();
        inputSurface = null;
        try {
            if (muxer != null && muxerStarted)
                muxer.stop();
            else
                discard = true;                     // nothing was written
        } catch (Exception e) {
            Log.w(TAG, "muxer stop", e);
            discard = true;
        }
        try {
            if (muxer != null)
                muxer.release();
        } catch (Exception ignored) {
        }
        muxer = null;
        try {
            if (pfd != null)
                pfd.close();
        } catch (IOException ignored) {
        }
        pfd = null;
        if (uri != null) {
            if (discard) {
                context.getContentResolver().delete(uri, null, null);
            } else {
                ContentValues values = new ContentValues();
                values.put(MediaStore.Video.Media.IS_PENDING, 0);
                context.getContentResolver().update(uri, values, null, null);
            }
            uri = null;
        }
        if (file != null) {
            if (discard)
                file.delete();
            file = null;
        }
        muxerStarted = false;
        hasAudio = false;
        paused = false;
        pending.clear();
    }
}
