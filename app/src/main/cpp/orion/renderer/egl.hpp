#pragma once

#include <android/native_window.h>
#include <android/hardware_buffer.h>
#include <android/log.h>

#include <string>
#include <algorithm>
#include <array>
#include <atomic>
#include <thread>
#include <functional>
#include <queue>
#include <cmath>
#include <condition_variable>
#include <chrono>
#include <map>
#include <mutex>
#include <vector>
#include <cstring>

#include "auto_filter.hpp"
#include "shader.hpp"
#include "renderer_jni.hpp"
#include "window.hpp"
#include "view_transformation.hpp"
#include "xform.hpp"
#include "frame_gen.hpp"
#include "fg_pacing.hpp"
#include "recorder.hpp"

class EGLRenderer {
    private:
        struct RenderableWindow {
            int rootX;
            int rootY;
            std::shared_ptr<Window> window;
        };
        
        enum class State {
            NONE,
            PAUSE,
            RESUME,
            CREATE_SURFACE,
            DESTROY_SURFACE,
            CHANGE_SURFACE
        };
        
        enum class TextureFilter {
            Nearest = 0,
            Linear = 1
        };
        
        struct RenderLock {
           std::condition_variable cv;
           std::mutex mutex;
           
           std::unique_lock<std::mutex> lock() {
               return std::unique_lock<std::mutex>(mutex);
           }
           
           template<typename Predicate>
           void wait(std::unique_lock<std::mutex>& lock, Predicate pred) {
               cv.wait(lock, pred);
           }
           
           void notify() {
               cv.notify_all();
           }
        };
        
        EGLDisplay display = EGL_NO_DISPLAY;
        JNIEnv *env = nullptr;
        EGLConfig config = nullptr;
        EGLSurface surface = EGL_NO_SURFACE;
        EGLContext context = EGL_NO_CONTEXT;
        DrawableShader *drawableShader = nullptr;
        GsrShader *gsrShader = nullptr;                 // made when the context is OpenGL ES 3.1 or newer and the shader links
        RcasShader *rcasShader = nullptr;               // made when the context is OpenGL ES 3.0 or newer and the shader links
        AutoFilter::Choice filterChoice = { AutoFilter::Kind::Linear, 2.0f };      // how the windows are shown in this frame
        // the colour presets: the same three programs with the grade in them, made when a preset is first shown (the render thread owns all of this)
        DrawableShader *gradedDrawableShader = nullptr;
        GsrShader *gradedGsrShader = nullptr;
        RcasShader *gradedRcasShader = nullptr;
        DrawableShader *drawShader = nullptr;           // the one of the two drawable programs this frame uses
        bool gradeOn = false;
        bool gradeNow = false;                          // this frame is drawn with the grade
        float gradeValues[20] = {};                     // see GRADE_GLSL: gradeA, gradeB, gradeTint, gradeShadow, gradeLight (4 + 4 + 3 + 3 + 3, one spare)
        void makeGradedShaders();
        void setGradeUniforms(Shader *shader, int rows);
        float filterScale = 0.0f;                                                   // screen pixels per pixel of the X screen
        int frameFilter = 0;                                                        // the filter that drew a window in this frame
        void chooseFilter();
        ANativeWindow *window = nullptr;
        std::vector<std::unique_ptr<struct RenderableWindow>> renderableWindows;
        std::thread renderingThread;
        ViewTransformation viewTransformation;
        int surfaceWidth = 0;
        int surfaceHeight = 0;
        bool fullscreen = false;
        bool viewportNeedsUpdate = true;
        float tmpXForm1[6] = {1, 0, 0, 1, 0, 0};
        float tmpXForm2[6] = {1, 0, 0, 1, 0, 0};
        TextureFilter textureFilter;
        
        RenderLock renderLock;
        State state = State::NONE;
        std::queue<std::function<void()>> eventQueue;
        
        std::atomic_bool stopped{false};
        std::atomic_bool requestUpdate{false};
        
        void renderingThreadLoop();
        void renderDrawable(Drawable *drawable, int x, int y, bool isWindow);
        EGLBoolean drawFrame();
        void renderWindows();
        void destroyEGLSurface();
        void destroyEGLContext();
        void renderCursor();
        void renderDrawable(GLTexture *texture, int length, float xform[], bool isFromWindow, bool swapColors, int width, int height);
        void updateTextureDrawable(GLTexture *texture, int width, int height, void *data);
        std::unique_ptr<GLTexture> allocateTexture(int width, int height);
        std::unique_ptr<GLTexture> allocateTextureDirect(AHardwareBuffer* hardwareBuffer);
        void reallocateTexture(GLTexture *texture, int width, int height);
        void reallocateTextureDirect(GLTexture *texture, AHardwareBuffer* hardwareBuffer);
        void init();
        void createEGLSurface(ANativeWindow *window);
        void collectRenderableWindows(Window *window, int x, int y);
        void prepareDisplayTransform();                 // the magnifier / fitted view as tmpXForm2, and the scissor
        void applySurfaceViewport();
        void selectShaders();

        // --- the touch controls. The app draws them into a bitmap; they are shown over the picture in the same pass that shows the game. As a layer
        // of their own (a surface over the game) they cost the game a quarter of its speed on a Mali: every change of the layer made the compositor
        // take a frame of its own from the same GPU.
        std::mutex controlsLock;
        jobject controlsBitmap = nullptr;               // global reference: the whole picture of the controls, as the app draws it
        // The picture is not one texture over the whole display: only the places where a control is are shown, each as a small texture of its own
        // (a tile). A control that moves changes a few hundred pixels, not a screen, and the frame blends only those places.
        struct ControlTile {
            int x = 0, y = 0, w = 0, h = 0;             // in the bitmap's pixels
            GLuint texture = 0;
            int texWidth = 0, texHeight = 0;
            bool fresh = true;                          // the texture does not hold the picture yet: the whole tile goes up, not a part
            int pendX = 0, pendY = 0, pendW = 0, pendH = 0;   // the part (in the tile's pixels) that changed ...
            std::vector<uint8_t> pending;               // ... as the app drew it, tightly packed, on its way to the texture; empty when the texture is up to date
        };
        std::vector<ControlTile> controlTiles;
        std::vector<GLuint> controlsGarbage;            // textures of tiles that are gone, deleted on the render thread
        int controlsWidth = 0, controlsHeight = 0;
        std::atomic_bool controlsShown{false};
        std::atomic<int64_t> lastFrameNs{0};            // when the last frame was drawn: a game that is drawing takes the controls along by itself
        OverlayShader *controlsShader = nullptr;
        void renderControls();                           // the plain or colour-graded program for this frame

        // --- in-game recording (recorder.hpp): the finished picture, without the touch controls, is copied into the video encoder's surface
        GameRecorder recorder;
        void captureRecording();                        // render thread: just before the controls are drawn
        // a still of the game, asked for from any thread and taken by the render thread in the same place
        std::atomic_bool shotWanted{false};
        std::mutex shotLock;
        std::condition_variable shotCv;
        std::vector<uint8_t> shotPixels;
        int shotW = 0, shotH = 0;
        bool shotReady = false;
        void grabScreenshot(int x, int y, int w, int h);
        int contextMajor = 2;

        // --- frame generation (frame_gen.hpp): the scene of each real frame is drawn into a shared buffer, frames between two real ones are
        // generated, and everything is shown at an even pace
        FrameGen frameGen;
        bool drawingScene = false;                      // the windows are being drawn into the scene buffer: no filter, no colour grade
        bool drawFrameGenerated(EGLBoolean &result);    // true when it drew and swapped this frame itself
        void presentScene(GLuint texture, int sceneWidth, int sceneHeight);
        double frameGenRatio(double interval);
        void chooseContentWindow();
        double realInterval();
        std::mutex contentLock;
        std::map<int64_t, int> contentCounts;
        std::chrono::steady_clock::time_point contentCountsSince = std::chrono::steady_clock::now();
        std::atomic<int64_t> contentSource{0};          // the window (and path) that is the game: the one updating most
        std::mutex realLock;
        double realIntervals[8] = {};
        int realIntervalCount = 0;
        double lastRealTime = 0, lastRealGap = 0;
        std::atomic<uint32_t> contentSerial{0};         // counts the game's frames
        uint32_t frameGenSerial = 0;                    // the frame the last generation was made for
        std::atomic_bool sceneDirty{true};              // anything but a pointer move asked for this draw
        double fgRatio = 0;                             // frames shown per real one, 0 when not generating
        double fgPhase = 0;                             // where the next generated frame falls on the pair, carried from the last
        bool fgSceneValid = false;
        std::chrono::steady_clock::time_point fgRateSince = std::chrono::steady_clock::now();
        int fgShownSince = 0;
        std::mutex fgReasonLock;
        std::string fgReason;

        // a made-up game for testing frame generation on a phone without one: a square sweeping the screen, "presented" at a set rate (debug builds)
        std::atomic<int> testFps{0};
        std::atomic<int> testPattern{0};
        std::atomic_bool testRun{false};
        std::thread testThread;
        std::unique_ptr<GLTexture> testTexture, testTextureB;
        std::chrono::steady_clock::time_point testStart;
        void renderTestPattern();
        // pattern 4, a made-up game that can be made as heavy as wanted: a scrolling scene with parallax, moving figures, a fixed HUD and a hard cut now
        // and then, whose pixel shader runs `testGpuLoad` extra rounds of work, while `testCpuThreads` threads keep `testCpuPercent` % of their time busy
        std::atomic<int> testGpuLoad{0};
        std::atomic<int> testCpuThreads{0};
        std::atomic<int> testCpuPercent{50};
        std::atomic_bool testCpuRun{false};
        std::vector<std::thread> testCpuWorkers;
        GLuint testProgram = 0;
        GLint testLocTime = -1, testLocLoad = -1, testLocRes = -1, testLocCut = -1;
        void renderHeavyScene(float width, float height, double t);
    public:
        void setTestSource(int fps, int pattern);
        void setTestLoad(int gpuLoad, int cpuThreads, int cpuPercent);
    private:
        // the part of the screen that is shown, from its top left corner: all of it, or what the game's display mode covers
        int shownWidth();
        int shownHeight();
        // where that part starts on the screen (0 for all of it)
        int shownOriginX();
        int shownOriginY();
    
    public:
        std::atomic<int> areaX{0};
        std::atomic<int> areaY{0};
        std::atomic<int> areaWidth{0};
        std::atomic<int> areaHeight{0};
        std::atomic_bool areaChanged{false};
        bool screenOffsetYRelativeToCursor = false;
        bool toggleFullscreen = false;
        bool magnifierEnabled = true;
        float magnifierZoom = 1.0f;
        bool cursorVisible = true;
        WindowManager *windowManager;
        CursorManager *cursorManager;
        JNICache *cache;
        JNIXServer *xServer;
        
        EGLRenderer() {}
        EGLRenderer(WindowManager *manager, CursorManager *cm, JNICache *c) : windowManager(manager), cursorManager(cm), cache(c) {}
        
        void updateScene();
        void start();
        void stop();
        void pause();
        void resume();
        void updateWindowPosition(Window *window);
        void queueEvent(std::function<void()> func);
        // the touch controls (any thread): the bitmap they are drawn into (null: none), the rows of it that changed, whether they are shown
        void setControlsBitmap(JNIEnv *jenv, jobject bitmap);
        void stageControls(JNIEnv *jenv, const int *tiles, int tileCount, int left, int top, int right, int bottom);
        void showControls(bool shown);
        // recording (any thread but the render thread; both wait for the render thread). start takes over the window (a reference), true when recording
        bool startRecording(ANativeWindow *encoderWindow, int fps);
        void stopRecording();
        void setRecordingPaused(bool paused) { recorder.setPaused(paused); }
        void setRecordingOverlay(const uint8_t *pixels, int w, int h, int x, int y) { recorder.setOverlay(pixels, w, h, x, y); }
        /** A still of the game as it is drawn, without the touch controls: RGBA rows from the top. Waits up to two seconds for a frame. */
        bool screenshot(std::vector<uint8_t> &pixels, int &w, int &h);
        void nudgeControls();                           // draws them now if they changed and no frame has come
        std::atomic_bool controlsWaiting{false};        // rows staged that no frame has shown yet
        void requestRenderer(bool sceneChanged = true);     // false for a pointer move: nothing in the picture changed
        void destroyTexture(GLTexture *texture);
        void destroySurface();
        void createSurface(ANativeWindow *window);
        void changeSurface(int width, int height);
        void setTextureFilter(int textureFilter);
        /** A colour preset as its nine numbers (see GRADE_GLSL), or none to show the picture as it is. Safe to call from any thread. */
        void setColorGrade(const float *values);
        // what drew the last frame's windows: the filter's AutoFilter::Kind in the low byte, the scale in hundredths above it
        std::atomic<int> drawnFilter { 0 };

        // frame generation: switched and set from the UI (any thread), counted on the render thread
        std::atomic_bool fgEnabled{false};
        std::atomic<int> fgMode{0};                     // 0 automatic (up to the multiplier, never past the display), 1 fixed multiplier, 2 target frame rate
        std::atomic<int> fgMultiplier{4};               // the fixed multiplier, or the most the automatic one may use (2..4)
        std::atomic<int> fgTarget{0};                   // frames a second the target mode aims at
        std::atomic_bool fgQuality{false};
        std::atomic_bool fgPaused{false};     // the in-game menu is up: no generated frames now, the GPU is left to the menu
        std::atomic_bool fgForce{false};      // the player's choice: the cost guard does not lower or switch off the ratio
        std::atomic_int fgCost{0};            // the cost tier the player chose: 0 automatic, 1 full, 2 balanced, 3 fast (fgpace tier = this - 1)
        int fgCostSeen = 0;
        std::atomic<int> fgState{0};                    // 0 off, 1 on but not generating now, 2 generating, 4 paused for now (too heavy for this GPU), 3 not available on this phone
        std::atomic<float> fgStatMultiplier{0}, fgStatGameFps{0}, fgStatShownFps{0}, fgStatMs{0}, fgStatTier{0};
        // the cost guard: the most frames per game frame the GPU finishes in time (0: no limit), found from the measured cost of a generated frame
        fgpace::CostGuard fgGuard;   // its cap is cleared from the UI thread when the setting changes
        fgpace::Cadence fgCadence;   // when the next frame of a pair is due (seconds on secondsNow())
        int fgHitches = 0;
        bool fgNoted = false;
        void setFgNote(const std::string &note);
        void markContentUpdate(int windowId, bool direct);
        std::string frameGenReason();
};