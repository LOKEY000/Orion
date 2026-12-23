package com.orion.emu.widget;

import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.media.MediaMuxer;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.os.ParcelFileDescriptor;
import android.provider.MediaStore;
import android.util.Log;
import android.view.Surface;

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

/**
 * In-game recording with almost no cost to the game. Video: the renderer (native, recorder.hpp) copies each finished frame into the input
 * Surface of the phone's hardware H.264 encoder (no MediaProjection, no permission popup, no overlay buttons in the video). Sound: PulseAudio
 * copies what the game plays into a stream (PulseAudioComponent.openRecordingTap), which is encoded to AAC here. Without PulseAudio, or when
 * its pack lacks the modules/tools needed, the video is silent.
 *
 * start() and stop() wait for the render thread and run pactl: call them off the UI thread. Stop the recording when the activity pauses.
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

    private MediaCodec encoder, audioEncoder;
    private MediaMuxer muxer;
    private ParcelFileDescriptor pfd;
    private Uri uri;
    private File file;
    private Surface inputSurface;
    private InputStream audioIn;
    private volatile String audioError = "";
    private Thread drainThread, audioThread;
    private volatile boolean recording, starting, audioRunning;
    private volatile boolean hasAudio;
    private long baseUs;
    private int videoTrack = -1, audioTrack = -1;
    private boolean muxerStarted;
    private final List<Pending> pending = new ArrayList<>();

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

    public GameRecorder(Context context, XServerView view, PulseAudioComponent pulse) {
        this.context = context.getApplicationContext();
        this.view = view;
        this.pulse = pulse;
    }

    public boolean isRecording() {
        return recording || starting;
    }

    /** Whether the recording being made has sound. */
    public boolean hasAudio() {
        return hasAudio;
    }

    public String getAudioError() {
        return audioError;
    }

    /** @return false when the recording could not begin (no suitable encoder, or the renderer is not ready). */
    public synchronized boolean start(int shortSide, int fps, int bitrate) {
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
                height = Math.min(shortSide, viewHeight);
                width = Math.round(viewWidth * (float) height / viewHeight);
            } else {
                width = Math.min(shortSide, viewWidth);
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

            MediaFormat format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height);
            format.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
            format.setInteger(MediaFormat.KEY_BIT_RATE, bitrate);
            format.setInteger(MediaFormat.KEY_FRAME_RATE, fps);
            format.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 2);
            format.setInteger(MediaFormat.KEY_BITRATE_MODE, MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_VBR);
            if (Build.VERSION.SDK_INT >= 23)
                format.setInteger(MediaFormat.KEY_PRIORITY, 0);     // real time: the encoder works as the frames come

            String codecName = new MediaCodecList(MediaCodecList.REGULAR_CODECS).findEncoderForFormat(format);
            if (codecName == null) {
                Log.w(TAG, "no H.264 encoder for " + width + "x" + height);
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
            baseUs = System.nanoTime() / 1000 - BASE_LEAD_US;   // the renderer stamps frames with the same clock

            hasAudio = startAudio();

            // hand the encoder's surface to the renderer (blocks until the render thread has it)
            if (!view.nativeStartRecording(inputSurface, fps)) {
                Log.w(TAG, "the renderer could not start recording");
                cleanup(true);
                return false;
            }
            drainThread = new Thread(this::drain, "GameRecorder-drain");
            drainThread.start();
            recording = true;
            return true;
        } catch (Exception e) {
            Log.e(TAG, "start failed", e);
            cleanup(true);
            return false;
        } finally {
            starting = false;
        }
    }

    /** Ends the recording and saves it. @param done runs on a worker thread when the file is complete (may be null). */
    public synchronized void stop(final Runnable done) {
        if (!recording)
            return;
        recording = false;
        new Thread(() -> {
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

    // ---- sound

    private boolean startAudio() {
        audioError = "";
        if (pulse == null) {
            audioError = "PulseAudio is not active (container/shortcut is using ALSA).";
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

    /** Reads what PulseAudio copies and gives it to the AAC encoder; silence stands in while nothing comes, so the track never stalls the file. */
    private void feedAudio() {
        final long startUs = System.nanoTime() / 1000;
        final byte[] buf = new byte[CHUNK_BYTES];
        long fedFrames = 0;
        try {
            while (audioRunning) {
                int available = 0;
                try {
                    available = audioIn.available();
                } catch (IOException ignored) {
                }
                long dueFrames = (System.nanoTime() / 1000 - startUs) * SAMPLE_RATE / 1_000_000L;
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
                long ptsUs = startUs + fedFrames * 1_000_000L / SAMPLE_RATE - AUDIO_LEAD_US;
                if (!queueAudio(buf, CHUNK_BYTES, ptsUs, 0))
                    continue;
                fedFrames += CHUNK_BYTES / 4;
            }
        } catch (Exception e) {
            Log.w(TAG, "sound feed ended: " + e);
        }
        long endPts = startUs + fedFrames * 1_000_000L / SAMPLE_RATE - AUDIO_LEAD_US;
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
                throw new IOException("pipe closed");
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
                    long pts = Math.max(0, info.presentationTimeUs - baseUs);   // the file starts at 0, not at the phone's uptime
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
        pending.clear();
    }
}
