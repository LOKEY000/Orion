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

    /** Runs pactl against this PulseAudio; its first line of output, or null when it failed. */
        private volatile String lastTapError = "";
    private String tapSinkModule, tapLoopbackModule;
    private java.lang.Process tapProcess;

    public String getLastTapError() {
        return lastTapError;
    }

    private static void readStream(InputStream is, StringBuilder sb, char sep) {
        try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.InputStreamReader(is))) {
            String line;
            while ((line = r.readLine()) != null) {
                if (sb.length() > 0) sb.append(sep);
                sb.append(line.trim());
            }
        } catch (IOException ignored) {
        }
    }

    private static String extractModuleId(String out) {
        if (out == null) return null;
        for (String line : out.split("\n")) {
            String t = line.trim();
            if (t.matches("\\d+")) return t;
        }
        return null;
    }

    /** Runs pactl against this PulseAudio; returns stdout on exit 0, or null on failure (keeping stderr separate). */
    private String pactl(String... args) {
        File dir = new File(context.getFilesDir(), "pulseaudio");
        java.util.List<String> command = new java.util.ArrayList<>();
        command.add(new File(dir, "pactl").getAbsolutePath());
        command.add("--server=unix:" + socketConfig.path);
        command.addAll(java.util.Arrays.asList(args));
        ProcessBuilder builder = new ProcessBuilder(command);
        builder.environment().put("LD_LIBRARY_PATH", new File(dir, "modules") + ":" + dir);
        builder.environment().put("HOME", dir.getAbsolutePath());
        builder.environment().put("TMPDIR", context.getCacheDir().getAbsolutePath());
        builder.redirectErrorStream(false);
        java.lang.Process process = null;
        try {
            process = builder.start();
            final java.lang.Process proc = process;
            final StringBuilder out = new StringBuilder();
            final StringBuilder err = new StringBuilder();
            Thread outThread = new Thread(() -> readStream(proc.getInputStream(), out, '\n'));
            Thread errThread = new Thread(() -> readStream(proc.getErrorStream(), err, ' '));
            outThread.start();
            errThread.start();
            boolean finished = proc.waitFor(3, java.util.concurrent.TimeUnit.SECONDS);
            if (!finished) proc.destroyForcibly();
            outThread.join(500);
            errThread.join(500);
            if (!finished || proc.exitValue() != 0) {
                lastTapError = "pactl " + String.join(" ", args) + " (exit=" + (finished ? proc.exitValue() : "timeout") + "): " + err + " " + out;
                Log.w("PulseAudioComponent", lastTapError);
                return null;
            }
            return out.toString().trim();
        } catch (IOException | InterruptedException e) {
            lastTapError = "pactl " + String.join(" ", args) + ": " + e.getMessage();
            Log.w("PulseAudioComponent", lastTapError);
            return null;
        } finally {
            if (process != null) process.destroy();
        }
    }

    private String findMonitorSource() {
        String sources = pactl("list", "short", "sources");
        if (sources != null) {
            for (String row : sources.split("\n")) {
                String[] cols = row.trim().split("\\s+");
                if (cols.length >= 2 && cols[1].endsWith(".monitor") && !cols[1].startsWith("OrionRec")) {
                    return cols[1];
                }
            }
        }
        return "OboeSink.monitor";
    }

    /** Kept for compatibility; GameRecorder uses openRecordingTap(). */
    public synchronized File startRecordingTap() {
        stopRecordingTap();
        File pipe = new File(new File(context.getFilesDir(), "pulseaudio"), "recording.pipe");
        pipe.delete();
        String sink = extractModuleId(pactl("load-module", "module-pipe-sink", "file=" + pipe.getAbsolutePath(), "sink_name=OrionRec", "format=s16le", "rate=48000", "channels=2"));
        if (sink == null) return null;
        tapSinkModule = sink;
        String loopback = extractModuleId(pactl("load-module", "module-loopback", "source=" + findMonitorSource(), "sink=OrionRec", "latency_msec=30"));
        if (loopback == null) {
            stopRecordingTap();
            return null;
        }
        tapLoopbackModule = loopback;
        return pipe;
    }

    /** Opens a raw 48 kHz 16-bit stereo PCM stream of game audio via pipe-sink+loopback, or pacat/parec fallback. */
    public synchronized InputStream openRecordingTap() {
        stopRecordingTap();
        lastTapError = "";
        File dir = new File(context.getFilesDir(), "pulseaudio");
        File modDir = new File(dir, "modules");
        String monitor = findMonitorSource();
        StringBuilder diag = new StringBuilder();
        diag.append("monitor=").append(monitor);

        // Attempt 1: module-pipe-sink + module-loopback
        File pipe = new File(dir, "recording.pipe");
        pipe.delete();
        String sink = extractModuleId(pactl("load-module", "module-pipe-sink", "file=" + pipe.getAbsolutePath(), "sink_name=OrionRec", "format=s16le", "rate=48000", "channels=2"));
        if (sink != null) {
            tapSinkModule = sink;
            String loopback = extractModuleId(pactl("load-module", "module-loopback", "source=" + monitor, "sink=OrionRec", "latency_msec=30"));
            if (loopback != null) {
                tapLoopbackModule = loopback;
                try {
                    return new java.io.FileInputStream(pipe);
                } catch (IOException e) {
                    diag.append("\npipe open err: ").append(e.getMessage());
                    stopRecordingTap();
                }
            } else {
                diag.append("\nloopback err: ").append(lastTapError);
                stopRecordingTap();
            }
        } else {
            diag.append("\npipe-sink err: ").append(lastTapError);
        }

        // Attempt 2: pacat / parec direct stream (needs no extra PulseAudio modules)
        File bin = new File(dir, "pacat");
        boolean isPacat = bin.exists();
        if (!isPacat) bin = new File(dir, "parec");
        if (bin.exists()) {
            try {
                java.util.List<String> cmd = new java.util.ArrayList<>();
                cmd.add(bin.getAbsolutePath());
                if (isPacat) cmd.add("--record");
                cmd.add("--server=unix:" + socketConfig.path);
                cmd.add("--device=" + monitor);
                cmd.add("--raw");
                cmd.add("--format=s16le");
                cmd.add("--rate=48000");
                cmd.add("--channels=2");
                cmd.add("--latency-msec=30");
                ProcessBuilder pb = new ProcessBuilder(cmd);
                pb.environment().put("LD_LIBRARY_PATH", modDir + ":" + dir);
                pb.environment().put("HOME", dir.getAbsolutePath());
                pb.environment().put("TMPDIR", context.getCacheDir().getAbsolutePath());
                pb.redirectErrorStream(false);
                tapProcess = pb.start();
                final java.lang.Process proc = tapProcess;
                final StringBuilder err = new StringBuilder();
                Thread errThread = new Thread(() -> readStream(proc.getErrorStream(), err, ' '), "PulseAudio-tapErr");
                errThread.setDaemon(true);
                errThread.start();
                Thread.sleep(150);
                if (proc.isAlive()) {
                    return proc.getInputStream();
                }
                errThread.join(300);
                diag.append("\n").append(bin.getName()).append(" exit=").append(proc.exitValue()).append(": ").append(err);
                tapProcess = null;
            } catch (Exception e) {
                diag.append("\n").append(bin.getName()).append(" ex: ").append(e.getMessage());
                if (tapProcess != null) tapProcess.destroy();
                tapProcess = null;
            }
        } else {
            diag.append("\npacat/parec: not found");
        }

        diag.append("\ndir=").append(java.util.Arrays.toString(dir.list()));
        diag.append("\nmods=").append(java.util.Arrays.toString(modDir.list()));
        lastTapError = diag.toString();
        Log.w("PulseAudioComponent", lastTapError);
        return null;
    }

    public synchronized void stopRecordingTap() {
        if (tapProcess != null) {
            tapProcess.destroy();
            tapProcess = null;
        }
        if (tapLoopbackModule != null) pactl("unload-module", tapLoopbackModule);
        if (tapSinkModule != null) pactl("unload-module", tapSinkModule);
        tapLoopbackModule = tapSinkModule = null;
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
