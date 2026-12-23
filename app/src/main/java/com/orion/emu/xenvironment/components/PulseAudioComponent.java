package com.orion.emu.xenvironment.components;

import android.content.Context;
import android.os.Process;

import android.util.Log;
import com.orion.emu.core.AppUtils;
import com.orion.emu.core.EnvVars;
import com.orion.emu.core.FileUtils;
import com.orion.emu.core.ProcessHelper;
import com.orion.emu.core.Sha256Util;
import com.orion.emu.core.TarCompressorUtils;
import com.orion.emu.xconnector.UnixSocketConfig;
import com.orion.emu.xenvironment.EnvironmentComponent;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.net.URL;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;

public class PulseAudioComponent extends EnvironmentComponent {
    private final UnixSocketConfig socketConfig;
    private final Context context;
    private final EnvVars envVars;
    /** The pipe the phone's microphone is written to; null when the microphone is off. */
    private final File micPipe;
    private static int pid = -1;
    private static final Object lock = new Object();

    public PulseAudioComponent(UnixSocketConfig socketConfig, Context context, EnvVars envVars, File micPipe) {
        this.micPipe = micPipe;
        this.socketConfig = socketConfig;
        this.context = context;
        this.envVars = envVars;
    }

    /** Whether a program of the game is recording from the microphone right now: PulseAudio lists it as a source output. */
    public boolean isRecorded() {
        File dir = new File(context.getFilesDir(), "pulseaudio");
        ProcessBuilder builder = new ProcessBuilder(new File(dir, "pactl").getAbsolutePath(), "--server=unix:" + socketConfig.path, "list", "short", "source-outputs");
        builder.environment().put("LD_LIBRARY_PATH", new File(dir, "modules") + ":" + dir);
        builder.environment().put("HOME", dir.getAbsolutePath());
        java.lang.Process process = null;
        try {
            process = builder.start();
            // pactl prints a line for each recording program and nothing otherwise
            return process.getInputStream().read() != -1;
        } catch (IOException e) {
            Log.w("PulseAudioComponent", "cannot ask PulseAudio about recording: " + e.getMessage());
            return false;
        } finally {
            if (process != null) process.destroy();
        }
    }

   
    // ---- in-game recording: the game's sound. The pulseaudio pack has no module-pipe-sink / module-loopback and no pacat, so the app reads the
    // monitor of the output itself, through the pack's libpulse-simple (native, pulse_tap.cpp).

    private static boolean nativeTapAvailable;
    static {
        try {
            System.loadLibrary("orion");
            nativeTapAvailable = true;
        } catch (UnsatisfiedLinkError e) {
            Log.w("PulseAudioComponent", "native library not loaded: " + e);
        }
    }

    private static native long nativeOpenTap(String pulseDir, String server, String device);
    private static native int nativeReadTap(long handle, byte[] buffer, int length);
    private static native void nativeCloseTap(long handle);
    private static native String nativeLastError();

    private volatile String lastTapError = "";
    private TapSession tapSession;

    public String getLastTapError() {
        return lastTapError;
    }

    /** One recording of the game's sound: a thread reading the monitor, and the buffer it fills. */
    private static final class TapSession {
        final long handle;
        final RingInput ring = new RingInput();
        volatile boolean stopped;
        Thread thread;

        TapSession(long handle) {
            this.handle = handle;
        }
    }

    /** The newest 64 KB of sound; when the reader falls behind, the oldest is dropped (always in whole 4-byte frames). */
    private static final class RingInput extends InputStream {
        private final byte[] buf = new byte[1 << 16];
        private int head, size;
        private boolean closed;

        synchronized void push(byte[] data, int length) {
            if (closed) return;
            int over = size + length - buf.length;
            if (over > 0) {
                over = (over + 3) & ~3;
                head = (head + over) % buf.length;
                size -= over;
            }
            int tail = (head + size) % buf.length;
            int first = Math.min(length, buf.length - tail);
            System.arraycopy(data, 0, buf, tail, first);
            System.arraycopy(data, first, buf, 0, length - first);
            size += length;
            notifyAll();
        }

        @Override
        public synchronized int available() {
            return size;
        }

        @Override
        public synchronized int read(byte[] out, int off, int len) throws IOException {
            while (size == 0 && !closed) {
                try {
                    wait(100);
                } catch (InterruptedException e) {
                    throw new java.io.InterruptedIOException();
                }
            }
            if (size == 0) return -1;
            int n = Math.min(len, size);
            int first = Math.min(n, buf.length - head);
            System.arraycopy(buf, head, out, off, first);
            System.arraycopy(buf, 0, out, off + first, n - first);
            head = (head + n) % buf.length;
            size -= n;
            return n;
        }

        @Override
        public int read() throws IOException {
            byte[] one = new byte[1];
            return read(one, 0, 1) < 0 ? -1 : (one[0] & 0xff);
        }

        @Override
        public synchronized void close() {
            closed = true;
            notifyAll();
        }
    }

    /** pactl against this PulseAudio: its output on success, null on failure. */
    private String pactl(String... args) {
        File dir = new File(context.getFilesDir(), "pulseaudio");
        java.util.List<String> command = new ArrayList<>();
        command.add(new File(dir, "pactl").getAbsolutePath());
        command.add("--server=unix:" + socketConfig.path);
        command.addAll(java.util.Arrays.asList(args));
        ProcessBuilder builder = new ProcessBuilder(command);
        builder.environment().put("LD_LIBRARY_PATH", new File(dir, "modules") + ":" + dir);
        builder.environment().put("HOME", dir.getAbsolutePath());
        java.lang.Process process = null;
        try {
            process = builder.start();
            java.io.BufferedReader reader = new java.io.BufferedReader(new java.io.InputStreamReader(process.getInputStream()));
            StringBuilder out = new StringBuilder();
            String line;
            while ((line = reader.readLine()) != null) out.append(line).append('\n');
            if (!process.waitFor(3, java.util.concurrent.TimeUnit.SECONDS) || process.exitValue() != 0) return null;
            return out.toString();
        } catch (IOException | InterruptedException e) {
            Log.w("PulseAudioComponent", "pactl " + String.join(" ", args) + ": " + e.getMessage());
            return null;
        } finally {
            if (process != null) process.destroy();
        }
    }

    /** What the game plays comes out of the output's monitor (OboeSink.monitor), whatever it is called here. */
    private String findMonitorSource() {
        String sources = pactl("list", "short", "sources");
        if (sources != null) {
            for (String row : sources.split("\n")) {
                String[] columns = row.trim().split("\\s+");
                if (columns.length >= 2 && columns[1].endsWith(".monitor")) return columns[1];
            }
        }
        return "OboeSink.monitor";
    }

    /**
     * A stream of what the game plays, as raw 48 kHz 16-bit stereo (read it in whole 4-byte frames; available() says what is there). Null when
     * it cannot be opened; getLastTapError() says why.
     */
    public synchronized InputStream openRecordingTap() {
        stopRecordingTap();
        lastTapError = "";
        if (!nativeTapAvailable) {
            lastTapError = "the native sound tap is not loaded";
            return null;
        }
        String monitor = findMonitorSource();
        long handle = nativeOpenTap(new File(context.getFilesDir(), "pulseaudio").getAbsolutePath(), "unix:" + socketConfig.path, monitor);
        if (handle == 0) {
            lastTapError = "monitor=" + monitor + "\n" + nativeLastError();
            Log.w("PulseAudioComponent", lastTapError);
            return null;
        }
        final TapSession session = new TapSession(handle);
        session.thread = new Thread(() -> {
            byte[] chunk = new byte[4096];
            while (!session.stopped) {
                int n = nativeReadTap(session.handle, chunk, chunk.length);      // waits for the next 21 ms of sound
                if (n <= 0) {
                    if (!session.stopped) Log.w("PulseAudioComponent", "sound tap ended: " + nativeLastError());
                    break;
                }
                session.ring.push(chunk, n);
            }
        }, "PulseTap");
        session.thread.setDaemon(true);
        session.thread.start();
        tapSession = session;
        return session.ring;
    }

    public synchronized void stopRecordingTap() {
        TapSession session = tapSession;
        tapSession = null;
        if (session == null) return;
        session.stopped = true;
        try {
            session.thread.join(400);
        } catch (InterruptedException ignored) {
        }
        nativeCloseTap(session.handle);     // if the thread is still inside a read, that read frees the stream when it returns
        session.ring.close();
    }

    @Override
    public void start() {
        synchronized (lock) {
            stop();
            pid = execPulseAudio();
        }
    }

    @Override
    public void stop() {
        synchronized (lock) {
            if (pid != -1) {
                Process.killProcess(pid);
                pid = -1;
            }
        }
    }
    
    private void extractFromAssets(File workingDir) {
        Log.d("PulseAudioComponent", "Extracting PulseAudio assets");
        TarCompressorUtils.extract(TarCompressorUtils.Type.ZSTD, context, "pulseaudio.tzst", workingDir);
    }

    private int execPulseAudio() {
        Context context = environment.getContext();
        File workingDir = new File(context.getFilesDir(), "/pulseaudio");
        if (!workingDir.isDirectory()) {
            workingDir.mkdirs();
            FileUtils.chmod(workingDir, 0771);
        }

        File configFile = new File(workingDir, "default.pa");
        java.util.List<String> config = new java.util.ArrayList<>(java.util.Arrays.asList(
            "load-module module-native-protocol-unix auth-anonymous=1 auth-cookie-enabled=0 socket=\""+socketConfig.path+"\"",
            "load-module module-oboe-sink api=" + (this.envVars.get("PULSEAUDIO_API").isEmpty() ? "0" : this.envVars.get("PULSEAUDIO_API")),
            "set-default-sink OboeSink"
        ));
        if (micPipe != null) {
            config.add("load-module module-pipe-source file=\"" + micPipe.getAbsolutePath() + "\" source_name=OrionMic format=s16le rate=" + MicrophoneComponent.SAMPLE_RATE + " channels=1");
            config.add("set-default-source OrionMic");
        }
        FileUtils.writeString(configFile, String.join("\n", config));

        File modulesDir = new File(workingDir, "modules");
        
        EnvVars envVars = new EnvVars();
        envVars.put("LD_LIBRARY_PATH", modulesDir + ":" + workingDir.getAbsolutePath());
        envVars.put("HOME", workingDir);
        envVars.put("TMPDIR", environment.getImageFs().getTmpDir());
        String latency = this.envVars.get("PULSE_LATENCY_MSEC");
        if (!latency.isEmpty()) envVars.put("PULSE_LATENCY_MSEC", latency);                 // (empty: PulseAudio's own default)
        
        File sumFile = new File(workingDir, ".pulseaudio.sha256sum");
        byte[] sha256Sum = Sha256Util.calculate(context, "pulseaudio.tzst");
        
        if (!sumFile.exists()) {
            extractFromAssets(workingDir);
            Sha256Util.writeToFile(sumFile, sha256Sum);
        }
        else {
            byte[] oldSum = Sha256Util.readFromFile(sumFile);
            if (!Sha256Util.isEqual(oldSum, sha256Sum)) {
                extractFromAssets(workingDir);
                Sha256Util.writeToFile(sumFile, sha256Sum);
            }
        }

        String command = workingDir.getAbsolutePath() + "/pulseaudio";
        command += " --system=false";
        command += " --disable-shm=true";
        command += " --fail=false";
        command += " -n --file=default.pa";
        command += " --daemonize=false";
        command += " --use-pid-file=false";
        command += " --exit-idle-time=-1";

        return ProcessHelper.exec(command, envVars.toStringArray(), workingDir);
    }
}
