// In-game recording, sound: reads what the game plays from PulseAudio's monitor of the output, as raw 48 kHz 16-bit stereo.
// The pulseaudio pack has the client libraries (libpulse-simple and what it needs) but no module-pipe-sink / module-loopback, and no pacat,
// so the app talks to the running PulseAudio itself, through those libraries. They are loaded at run time, by path, so nothing is linked.
#include <jni.h>
#include <android/log.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mutex>
#include <string>

#define TAG "PulseTap"

namespace {
struct SampleSpec { int format; uint32_t rate; uint8_t channels; };                 // pa_sample_spec
struct BufferAttr { uint32_t maxlength, tlength, prebuf, minreq, fragsize; };        // pa_buffer_attr

typedef void *(*SimpleNew)(const char *server, const char *name, int dir, const char *dev, const char *stream,
                           const SampleSpec *spec, const void *map, const BufferAttr *attr, int *error);
typedef int (*SimpleRead)(void *simple, void *data, size_t bytes, int *error);
typedef void (*SimpleFree)(void *simple);
typedef const char *(*StrError)(int error);

std::mutex gLock;
bool gLoaded = false;
SimpleNew pSimpleNew = nullptr;
SimpleRead pSimpleRead = nullptr;
SimpleFree pSimpleFree = nullptr;
StrError pStrError = nullptr;
std::string gError;

// One open recording. The struct is never deleted (a few bytes per recording): a thread that is still inside pa_simple_read when the recording is
// closed then never touches freed memory. Whoever is last out frees the pa_simple.
struct Tap {
    std::mutex m;
    void *simple = nullptr;
    bool inRead = false;
    bool closing = false;
};

void setError(const std::string &text) {
    std::lock_guard<std::mutex> g(gLock);
    gError = text;
    __android_log_print(ANDROID_LOG_WARN, TAG, "%s", text.c_str());
}

std::string toString(JNIEnv *env, jstring s) {
    if (!s) return "";
    const char *c = env->GetStringUTFChars(s, nullptr);
    std::string out = c ? c : "";
    if (c) env->ReleaseStringUTFChars(s, c);
    return out;
}

bool loadLibraries(const std::string &dir) {
    std::lock_guard<std::mutex> g(gLock);
    if (gLoaded) return true;

    // libc++_shared.so: the app's own copy is used when it has one (the libraries find it by name); otherwise the pack's
    const char *names[] = {"libc++_shared.so", "libcharset.so", "libiconv.so", "libltdl.so", "libtermux-platform-ns.so", "libsndfile.so",
                           "libpulsecommon-17.0.so", "libpulse.so", "libpulse-simple.so"};
    const int count = sizeof(names) / sizeof(names[0]);
    bool done[count] = {};
    done[0] = dlopen("libc++_shared.so", RTLD_NOW | RTLD_NOLOAD) != nullptr;
    void *simpleHandle = nullptr;
    std::string lastError;
    for (int pass = 0; pass < 3; pass++) {                  // a library that needs another one that comes later in the list works on the next pass
        for (int i = 0; i < count; i++) {
            if (done[i]) continue;
            std::string path = dir + "/" + names[i];
            void *h = dlopen(path.c_str(), RTLD_NOW | RTLD_GLOBAL);
            if (h) {
                done[i] = true;
                if (i == count - 1) simpleHandle = h;
            } else {
                const char *e = dlerror();
                lastError = std::string(names[i]) + ": " + (e ? e : "?");
            }
        }
    }
    if (!simpleHandle) {
        gError = "could not load libpulse-simple: " + lastError;
        __android_log_print(ANDROID_LOG_WARN, TAG, "%s", gError.c_str());
        return false;
    }
    pSimpleNew = (SimpleNew) dlsym(simpleHandle, "pa_simple_new");
    pSimpleRead = (SimpleRead) dlsym(simpleHandle, "pa_simple_read");
    pSimpleFree = (SimpleFree) dlsym(simpleHandle, "pa_simple_free");
    void *pulse = dlopen((dir + "/libpulse.so").c_str(), RTLD_NOW | RTLD_NOLOAD);
    pStrError = pulse ? (StrError) dlsym(pulse, "pa_strerror") : nullptr;
    if (!pSimpleNew || !pSimpleRead || !pSimpleFree) {
        gError = "libpulse-simple has no pa_simple_new / pa_simple_read / pa_simple_free";
        return false;
    }
    gLoaded = true;
    return true;
}
}  // namespace

extern "C" JNIEXPORT jlong JNICALL
Java_com_orion_emu_xenvironment_components_PulseAudioComponent_nativeOpenTap(JNIEnv *env, jclass, jstring jdir, jstring jserver, jstring jdevice) {
    std::string dir = toString(env, jdir), server = toString(env, jserver), device = toString(env, jdevice);
    if (!loadLibraries(dir)) return 0;

    // the client: no auto-start of a PulseAudio of its own, no shared memory (the server runs with it off), a cookie file we can write
    std::string conf = dir + "/rec_client.conf";
    if (FILE *f = fopen(conf.c_str(), "w")) {
        fprintf(f, "autospawn = no\nenable-shm = no\ncookie-file = %s/rec_cookie\n", dir.c_str());
        fclose(f);
    }
    setenv("PULSE_CLIENTCONFIG", conf.c_str(), 1);

    SampleSpec spec = {3 /* PA_SAMPLE_S16LE */, 48000, 2};
    BufferAttr attr;
    attr.maxlength = attr.tlength = attr.prebuf = attr.minreq = (uint32_t) -1;     // the server's choice
    attr.fragsize = 4096;                                                           // 1024 frames: about 21 ms a read
    int error = 0;
    void *simple = pSimpleNew(server.c_str(), "Orion recorder", 2 /* PA_STREAM_RECORD */, device.c_str(), "game sound", &spec, nullptr, &attr, &error);
    if (!simple) {
        setError(std::string("pa_simple_new(") + device + ") failed: " + (pStrError ? pStrError(error) : "error " + std::to_string(error)));
        return 0;
    }
    Tap *tap = new Tap();
    tap->simple = simple;
    return (jlong) (intptr_t) tap;
}

extern "C" JNIEXPORT jint JNICALL
Java_com_orion_emu_xenvironment_components_PulseAudioComponent_nativeReadTap(JNIEnv *env, jclass, jlong handle, jbyteArray buffer, jint length) {
    Tap *tap = (Tap *) (intptr_t) handle;
    if (!tap) return -1;
    uint8_t chunk[8192];
    if (length > (jint) sizeof(chunk)) length = (jint) sizeof(chunk);
    void *simple;
    {
        std::lock_guard<std::mutex> g(tap->m);
        if (tap->closing || !tap->simple) return -1;
        tap->inRead = true;
        simple = tap->simple;
    }
    int error = 0;
    int result = pSimpleRead(simple, chunk, (size_t) length, &error);       // blocks until a fragment is there
    bool free_it = false;
    {
        std::lock_guard<std::mutex> g(tap->m);
        tap->inRead = false;
        if (tap->closing && tap->simple) {                                    // closed while we were reading: we are last out
            tap->simple = nullptr;
            free_it = true;
        }
    }
    if (free_it) {
        pSimpleFree(simple);
        return -1;
    }
    if (result < 0) {
        setError(std::string("pa_simple_read failed: ") + (pStrError ? pStrError(error) : "error " + std::to_string(error)));
        return -1;
    }
    env->SetByteArrayRegion(buffer, 0, length, (const jbyte *) chunk);
    return length;
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_xenvironment_components_PulseAudioComponent_nativeCloseTap(JNIEnv *, jclass, jlong handle) {
    Tap *tap = (Tap *) (intptr_t) handle;
    if (!tap) return;
    void *simple = nullptr;
    {
        std::lock_guard<std::mutex> g(tap->m);
        tap->closing = true;
        if (!tap->inRead) {                                                   // nobody is reading: free it here
            simple = tap->simple;
            tap->simple = nullptr;
        }                                                                     // else the reader frees it when its read returns
    }
    if (simple) pSimpleFree(simple);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_orion_emu_xenvironment_components_PulseAudioComponent_nativeLastError(JNIEnv *env, jclass) {
    std::lock_guard<std::mutex> g(gLock);
    return env->NewStringUTF(gError.c_str());
}
