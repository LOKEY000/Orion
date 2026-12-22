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
    private String pactl(String... args) {
        File dir = new File(context.getFilesDir(), "pulseaudio");
        java.util.List<String> command = new java.util.ArrayList<>();
        command.add(new File(dir, "pactl").getAbsolutePath());
        command.add("--server=unix:" + socketConfig.path);
        command.addAll(java.util.Arrays.asList(args));
        ProcessBuilder builder = new ProcessBuilder(command);
        builder.environment().put("LD_LIBRARY_PATH", new File(dir, "modules") + ":" + dir);
        builder.environment().put("HOME", dir.getAbsolutePath());
        builder.redirectErrorStream(true);
        java.lang.Process process = null;
        try {
            process = builder.start();
            java.io.BufferedReader reader = new java.io.BufferedReader(new java.io.InputStreamReader(process.getInputStream()));
            String line = reader.readLine();
            if (!process.waitFor(3, java.util.concurrent.TimeUnit.SECONDS) || process.exitValue() != 0) {
                Log.w("PulseAudioComponent", "pactl " + String.join(" ", args) + " failed: " + line);
                return null;
            }
            return line == null ? "" : line.trim();
        } catch (IOException | InterruptedException e) {
            Log.w("PulseAudioComponent", "pactl " + String.join(" ", args) + ": " + e.getMessage());
            return null;
        } finally {
            if (process != null) process.destroy();
        }
    }

    private String tapSinkModule, tapLoopbackModule;

    /**
     * In-game recording: a copy of everything the game plays, as raw 48 kHz 16-bit stereo, written to the pipe that is returned. Made from the main
     * sink's monitor, so the game's own sound is not touched. Null when this PulseAudio has no module-pipe-sink or module-loopback.
     */
    public synchronized File startRecordingTap() {
        stopRecordingTap();
        File pipe = new File(new File(context.getFilesDir(), "pulseaudio"), "recording.pipe");
        pipe.delete();      // PulseAudio cannot make a pipe that exists
        String sink = pactl("load-module", "module-pipe-sink", "file=" + pipe.getAbsolutePath(), "sink_name=OrionRec", "format=s16le", "rate=48000", "channels=2");
        if (sink == null || !sink.matches("\\d+")) return null;
        tapSinkModule = sink;
        String loopback = pactl("load-module", "module-loopback", "source=OboeSink.monitor", "sink=OrionRec", "latency_msec=30");
        if (loopback == null || !loopback.matches("\\d+")) {
            stopRecordingTap();
            return null;
        }
        tapLoopbackModule = loopback;
        return pipe;
    }

    public synchronized void stopRecordingTap() {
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
