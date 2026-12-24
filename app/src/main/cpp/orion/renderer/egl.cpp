#include "egl.hpp"
#include "../cpu_map.h"

#include <cstdio>
#include <future>
#include <android/bitmap.h>

#define LOG_TAG "EGLRenderer"
#define printf(...) __android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__)

void EGLRenderer::start() {
    if (renderingThread.joinable()) {
        stop();
    }
    {
        auto lock = renderLock.lock();
        stopped = false;
        requestUpdate = false;
        state = State::NONE;
        window = nullptr;
        surface = EGL_NO_SURFACE;
        context = EGL_NO_CONTEXT;
        viewportNeedsUpdate = true;
        std::queue<std::function<void()>> empty;
        std::swap(eventQueue, empty);
    }
    renderingThread = std::thread(&EGLRenderer::renderingThreadLoop, this);
}

void EGLRenderer::queueEvent(std::function<void()> func) {
    auto lock = renderLock.lock();
    eventQueue.push(func);
    renderLock.notify();
}

void EGLRenderer::requestRenderer(bool sceneChanged) {
    if (sceneChanged)
        sceneDirty = true;
    auto lock = renderLock.lock();
    requestUpdate = true;
    renderLock.notify();
}

void EGLRenderer::createSurface(ANativeWindow *window) {
    auto lock = renderLock.lock();
    this->window = window;
    state = State::CREATE_SURFACE;
    renderLock.notify();
    renderLock.wait(lock, [&]{ return state == State::NONE; });
}

void EGLRenderer::destroySurface() {
    auto lock = renderLock.lock();
    this->window = nullptr;
    state = State::DESTROY_SURFACE;
    renderLock.notify();
    renderLock.wait(lock, [&]{ return state == State::NONE; });
}

void EGLRenderer::changeSurface(int width, int height) {
    auto lock = renderLock.lock();
    this->surfaceWidth = width;
    this->surfaceHeight = height;
    state = State::CHANGE_SURFACE;
    renderLock.notify();
    renderLock.wait(lock, [&]{ return state == State::NONE; });
}

void EGLRenderer::stop() {
    {
        auto lock = renderLock.lock();
        stopped = true;
        renderLock.notify();
    }
    if (renderingThread.joinable() && renderingThread.get_id() != std::this_thread::get_id()) {
        renderingThread.join();
    }
    renderableWindows.clear();
}

void EGLRenderer::pause() {
    auto lock = renderLock.lock();
    state = State::PAUSE;
    renderLock.notify();
    renderLock.wait(lock, [&]{ return state == State::NONE; });
}

void EGLRenderer::resume() {
    auto lock = renderLock.lock();
    state = State::RESUME;
    renderLock.notify();
    renderLock.wait(lock, [&]{ return state == State::NONE; });
}

void EGLRenderer::renderingThreadLoop() {
    bool createEGLSurface = false;
    bool surfaceChanged = false;
    bool hasSurface = false;
    bool paused = false;
    bool badSurface = false;
    bool badContext = false;
    int w = 0;
    int h = 0;
    
    this->env = cache->getEnv();
    
    while (true) {
        std::function<void()> func = nullptr;
        bool requestRender = false;
        bool sizeChanged = false;
        
        auto lock = renderLock.lock();
        renderLock.wait(lock, [&]{ 
            if (paused) {
                return stopped || state != State::NONE || !eventQueue.empty();
            } else {
                return stopped || state != State::NONE || !eventQueue.empty() || requestUpdate;
            } 
        });
        
        State currState = state;
        state = State::NONE;
        
        if (stopped) {
            printf("Stopping renderingThread");
            recorder.stop(display);
            if (display != EGL_NO_DISPLAY && (surface != EGL_NO_SURFACE || context != EGL_NO_CONTEXT)) {
                eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
                if (surface != EGL_NO_SURFACE) destroyEGLSurface();
                if (context != EGL_NO_CONTEXT) destroyEGLContext();
            }
            cache->detachEnv(env);
            return;
        }
        
        if (!eventQueue.empty()) {
            func = eventQueue.front();
            eventQueue.pop();
            lock.unlock();
            func();
            continue;
        }    
        
        if (currState == State::PAUSE) {
            printf("Received state PAUSE");
            paused = true;
            renderLock.notify();
        }
            
        if (currState == State::RESUME) {
            printf("Received state RESUME");
            paused = false;
            renderLock.notify();
        }
        
        if (badSurface || badContext) {
            printf("Invalidating current context and surface");
            eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
        
        if (badContext) {
            printf("Destroying invalid context");
            destroyEGLContext();
            badContext = false;
        }
        
        if (badSurface) {
            printf("Destroying invalid surface");
            destroyEGLSurface();
            badSurface = false;
        }
        
        if (currState == State::CREATE_SURFACE) {
            printf("Received state CREATE_SURFACE");
            hasSurface = true;
            renderLock.notify();
        }
            
        if (currState == State::CHANGE_SURFACE) {
            printf("Received state CHANGE_SURFACE");
            viewTransformation.update(surfaceWidth, surfaceHeight, shownWidth(), shownHeight());    
            viewportNeedsUpdate = true;
            surfaceChanged = true;
            sizeChanged = true;
            requestUpdate = true;
            renderLock.notify();
        }
            
        if (currState == State::DESTROY_SURFACE) {
            printf("Received state DESTROY_SURFACE");
            hasSurface = false;
            surfaceChanged = false;
            badSurface = true;
            renderLock.notify();
        }
            
        if (requestUpdate && hasSurface && surfaceChanged && !badSurface && !badContext && !paused) {
            if (context == EGL_NO_CONTEXT) 
                init();
                
            if (surface == EGL_NO_SURFACE) 
                createEGLSurface = true;
                
            requestRender = requestUpdate;
            requestUpdate = false;
        }
        
        lock.unlock();
        
        if (createEGLSurface) {
            this->createEGLSurface(this->window);
            createEGLSurface = false;
        }
        
        if (sizeChanged) {
            printf("Redrawing screen after surface changed");
            EGLBoolean ret = drawFrame();
            if (ret == EGL_FALSE) {
                printf("Failed to redraw screen");
                requestRender = false;
                
                int error = eglGetError();
                if (error == EGL_BAD_SURFACE) 
                    badSurface = true;
                else if (error == EGL_CONTEXT_LOST) 
                    badContext = true;
            }
        }
        
        if (requestRender) {
            EGLBoolean ret = drawFrame();
            if (ret == EGL_FALSE) {
                printf("Failed to draw frame");
                
                int error = eglGetError();
                if (error == EGL_BAD_SURFACE) 
                    badSurface = true;
                else if (error == EGL_CONTEXT_LOST)
                    badContext = true;
            }
        }
    }
}

int EGLRenderer::shownWidth() {
    Window *rootWin = windowManager ? windowManager->getRootWindow() : nullptr;
    int root = rootWin ? rootWin->width : 0;
    int area = areaWidth;
    return area > 0 && area < root ? area : root;
}

int EGLRenderer::shownHeight() {
    Window *rootWin = windowManager ? windowManager->getRootWindow() : nullptr;
    int root = rootWin ? rootWin->height : 0;
    int area = areaHeight;
    return area > 0 && area < root ? area : root;
}

int EGLRenderer::shownOriginX() {
    Window *rootWin = windowManager ? windowManager->getRootWindow() : nullptr;
    int room = rootWin ? rootWin->width - shownWidth() : 0;
    return room > 0 ? std::clamp<int>(areaX, 0, room) : 0;
}

int EGLRenderer::shownOriginY() {
    Window *rootWin = windowManager ? windowManager->getRootWindow() : nullptr;
    int room = rootWin ? rootWin->height - shownHeight() : 0;
    return room > 0 ? std::clamp<int>(areaY, 0, room) : 0;
}

EGLBoolean EGLRenderer::drawFrame() {
    if (areaChanged.exchange(false)) {
        viewTransformation.update(surfaceWidth, surfaceHeight, shownWidth(), shownHeight());
        viewportNeedsUpdate = true;
    }

    if (toggleFullscreen) {
        fullscreen = !fullscreen;
        toggleFullscreen = false;
        viewportNeedsUpdate = true;
    }
        
    if (viewportNeedsUpdate && magnifierEnabled) {
        applySurfaceViewport();
        viewportNeedsUpdate = false;
    }
    
    // frame generation draws and swaps by itself when it has frames to show; otherwise the picture is drawn as it always was
    EGLBoolean generated;
    if (drawFrameGenerated(generated))
        return generated;
    
    glClear(GL_COLOR_BUFFER_BIT);
    prepareDisplayTransform();
    
    chooseFilter();
    frameFilter = -1;
    
    selectShaders();
    
    drawShader->use();
    glUniform2f(drawShader->getUniformLoc("viewSize"), shownWidth(), shownHeight());
        
    renderWindows();

    if (frameFilter >= 0) {     // a frame without a window says nothing about the filter
        int drawn = frameFilter | (static_cast<int>(filterScale * 100.0f + 0.5f) << 8);
        if ((drawnFilter.exchange(drawn) & 0xff) != frameFilter) {
            static const char *names[] = { "plain", "upscale (GSR 1)", "sharpen (RCAS)" };
            __android_log_print(ANDROID_LOG_INFO, "AutoFilter", "windows now drawn: %s at %.2fx", names[frameFilter], filterScale);
        }
    }
    if (cursorVisible) 
        renderCursor();
    
    drawShader->disable();
    captureRecording();
    renderControls();
        
    if (!magnifierEnabled && !fullscreen) {
        glDisable(GL_SCISSOR_TEST);
    }
    
    EGLBoolean swapped = eglSwapBuffers(display, surface);
    recorder.flush(display, surface, context);
    return swapped;
}

void EGLRenderer::applySurfaceViewport() {
    if (magnifierEnabled && !fullscreen)
        glViewport(viewTransformation.viewOffsetX, viewTransformation.viewOffsetY, viewTransformation.viewWidth, viewTransformation.viewHeight);
    else
        glViewport(0, 0, surfaceWidth, surfaceHeight);
}

// Where the X screen goes on the display: the magnifier, the cursor-follow offset or the fitted view, as tmpXForm2 (and the scissor of a fitted view).
void EGLRenderer::prepareDisplayTransform() {
    if (magnifierEnabled) {
        float pointerX = 0;
        float pointerY = 0;
        float magnifierZoom = !screenOffsetYRelativeToCursor ? this->magnifierZoom : 1.0f;

        if (magnifierZoom != 1.0f) {
            pointerX = std::clamp((cursorManager->pointer.posX - shownOriginX()) * magnifierZoom - shownWidth() * 0.5f, 0.0f, shownWidth() * std::abs(1.0f - magnifierZoom));
        }

        if (screenOffsetYRelativeToCursor || magnifierZoom != 1.0f) {
            float scaleY = magnifierZoom != 1.0f ? std::abs(1.0f - magnifierZoom) : 0.5f;
            float offsetY = shownHeight() * (screenOffsetYRelativeToCursor ? 0.25f : 0.5f);
            pointerY = std::clamp((cursorManager->pointer.posY - shownOriginY()) * magnifierZoom - offsetY, 0.0f, shownHeight() * scaleY);
        }
        
        XForm::makeTransform(tmpXForm2, -pointerX, -pointerY, magnifierZoom, magnifierZoom, 0.0f);
    } else {
        if (!fullscreen) {
            int pointerY = 0;
            if (screenOffsetYRelativeToCursor) {
                uint16_t halfScreenHeight = (uint16_t)(shownHeight() / 2);
                pointerY = std::clamp<int>(cursorManager->pointer.posY - shownOriginY() - halfScreenHeight / 2, 0, halfScreenHeight);
            }
            
            XForm::makeTransform(tmpXForm2, viewTransformation.sceneOffsetX, viewTransformation.sceneOffsetY - pointerY, viewTransformation.sceneScaleX, viewTransformation.sceneScaleY, 0.0f);
            glEnable(GL_SCISSOR_TEST);
            glScissor(viewTransformation.viewOffsetX, viewTransformation.viewOffsetY, viewTransformation.viewWidth, viewTransformation.viewHeight);
            
        } else {
            XForm::identity(tmpXForm2);
        }
    }
}

void EGLRenderer::selectShaders() {
    if (gradeOn && gradedDrawableShader == nullptr)
        makeGradedShaders();
    gradeNow = gradeOn && gradedDrawableShader != nullptr && gradedDrawableShader->isValid();
    drawShader = gradeNow ? gradedDrawableShader : drawableShader;
}

// ---------------------------------------------------------------------------------------------------------------------------------
// Frame generation. The game's own frames ("real" frames) are drawn into a hardware buffer shared with Vulkan; when a pair of them is
// complete the engine makes the frames between them, all at once and on the GPU, and the thread then only sleeps until each one is due,
// shows it, and sleeps again. The display sees the game's frames and the generated ones at an even rate.
// ---------------------------------------------------------------------------------------------------------------------------------

static double secondsNow() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// A new frame of a window (any thread). Only the game's count as real frames: a taskbar clock or a second window presenting at the same time
// would make the game look faster than it is and the pacing uneven.
void EGLRenderer::markContentUpdate(int windowId, bool direct) {
    if (!fgEnabled.load())
        return;
    if (testFps.load() > 0 && windowId != 7777)
        return;   // a test run: only the made-up source counts, whatever else the X server shows
    int64_t source = int64_t(windowId) * 2 + (direct ? 1 : 0);
    {
        std::lock_guard<std::mutex> lock(contentLock);
        contentCounts[source]++;
    }
    int64_t chosen = contentSource.load();
    if (chosen != 0 && chosen != source)
        return;
    double now = secondsNow();
    {
        std::lock_guard<std::mutex> lock(realLock);
        lastRealGap = lastRealTime > 0 ? now - lastRealTime : 0;
        if (lastRealTime > 0)
            realIntervals[realIntervalCount++ % 8] = lastRealGap;
        lastRealTime = now;
    }
    contentSerial++;
}

// Once a second: the game is the window (and path) that updated the most in that second.
void EGLRenderer::chooseContentWindow() {
    auto now = std::chrono::steady_clock::now();
    if (now - contentCountsSince < std::chrono::seconds(1))
        return;
    contentCountsSince = now;

    int64_t best = 0;
    int bestCount = 0, all = 0;
    {
        std::lock_guard<std::mutex> lock(contentLock);
        for (auto &[source, count] : contentCounts) {
            all += count;
            if (count > bestCount) {
                best = source;
                bestCount = count;
            }
        }
        contentCounts.clear();
    }
    if (best == 0 || best == contentSource.load())
        return;
    contentSource = best;
    __android_log_print(ANDROID_LOG_INFO, "FrameGen", "game frames from window %d (%s, %d/s; other updates %d/s)", int(best / 2), best % 2 ? "direct" : "window content", bestCount, all - bestCount);
}

// The game's frame interval: the mean of the last eight without the longest and the shortest (0 until there are eight).
double EGLRenderer::realInterval() {
    std::lock_guard<std::mutex> lock(realLock);
    if (realIntervalCount < 8)
        return 0;
    double sum = 0, low = realIntervals[0], high = realIntervals[0];
    for (double v : realIntervals) {
        sum += v;
        low = std::min(low, v);
        high = std::max(high, v);
    }
    return (sum - low - high) / 6.0;
}

void EGLRenderer::setFgNote(const std::string &note) {
    std::lock_guard<std::mutex> lock(fgReasonLock);
    fgReason = note;
    fgNoted = !note.empty();
}

std::string EGLRenderer::frameGenReason() {
    std::lock_guard<std::mutex> lock(fgReasonLock);
    return fgReason;
}

// Frames shown per real frame, from the setting (fg_pacing.hpp): never past what the display can show, at most 4, none below 1.2.
double EGLRenderer::frameGenRatio(double interval) {
    return fgpace::ratioFor(interval, xServer->refreshRate, { fgMode.load(), fgMultiplier.load(), fgTarget.load() }, fgForce.load() ? 0.0 : fgGuard.cap.load(), fgRatio > 0, fgRatio > 0 ? fgGuard.reference(interval) : 0, fgForce.load());
}

// A scene texture on the display, with the cursor over it, through the same filter and colour the windows would have had.
void EGLRenderer::presentScene(GLuint texture, int sceneWidth, int sceneHeight) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    applySurfaceViewport();
    glClear(GL_COLOR_BUFFER_BIT);
    prepareDisplayTransform();
    chooseFilter();
    frameFilter = -1;
    selectShaders();
    drawShader->use();
    glUniform2f(drawShader->getUniformLoc("viewSize"), shownWidth(), shownHeight());
    // the scene was drawn by GL into a buffer, so its rows run bottom to top: drawn upside down it is the right way up
    GLTexture scene{};
    scene.id = (int) texture;
    XForm::set(tmpXForm1, 0, (float) sceneHeight, (float) sceneWidth, -(float) sceneHeight);
    XForm::multiply(tmpXForm1, tmpXForm1, tmpXForm2);
    glDisable(GL_BLEND);
    renderDrawable(&scene, 6, tmpXForm1, true, false, sceneWidth, sceneHeight);
    glEnable(GL_BLEND);
    if (frameFilter >= 0) {
        int drawn = frameFilter | (static_cast<int>(filterScale * 100.0f + 0.5f) << 8);
        drawnFilter.store(drawn);
    }
    if (cursorVisible)
        renderCursor();
    drawShader->disable();
    captureRecording();
    renderControls();
    if (!magnifierEnabled && !fullscreen)
        glDisable(GL_SCISSOR_TEST);
}

bool EGLRenderer::drawFrameGenerated(EGLBoolean &result) {
    using clock = std::chrono::steady_clock;
    if (!fgEnabled.load()) {
        if (fgState.load() != 0) {
            fgState = 0;
            fgStatMultiplier = fgStatGameFps = fgStatShownFps = fgStatMs = 0;
            fgRatio = 0;
            fgPhase = 0;
            fgSceneValid = false;
            frameGen.destroy();       // the shared buffers and the Vulkan device go back to the phone
        }
        return false;
    }
    if (contextMajor < 3 || !frameGen.usable()) {
        if (fgState.load() != 3) {
            std::lock_guard<std::mutex> lock(fgReasonLock);
            fgReason = contextMajor < 3 ? "This phone's graphics driver offers OpenGL ES 2 only" : frameGen.why();
            fgState = 3;
        }
        return false;
    }
    if (fgPaused.load()) {
        // a menu over the game: the real frames are shown as they are, and the GPU time generation took goes to drawing the menu
        if (fgRatio > 0 || fgSceneValid) {
            frameGen.cut();
            fgPhase = 0;
            fgSceneValid = false;
        }
        fgRatio = 0;
        fgState = 1;
        fgStatMultiplier = 0;
        fgStatMs = 0;
        return false;
    }
    if (fgState.load() == 0)
        fgState = 1;

    chooseContentWindow();
    const bool cursorOnly = !sceneDirty.exchange(false);
    const uint32_t serial = contentSerial.load();
    const double now = secondsNow();
    const int sceneWidth = shownWidth(), sceneHeight = shownHeight();

    if (serial == frameGenSerial) {
        // nothing new from the game. A cursor move while generated frames are being shown would only break their pace; a long gap means the game stopped, and the cursor must still move
        if (cursorOnly && fgRatio > 0 && fgSceneValid) {
            {
                std::lock_guard<std::mutex> lock(realLock);
                if (now - lastRealTime < 0.1) {
                    result = EGL_TRUE;
                    return true;
                }
            }
            presentScene(frameGen.realTexture(), sceneWidth, sceneHeight);
            result = eglSwapBuffers(display, surface);
            recorder.flush(display, surface, context);
            viewportNeedsUpdate = true;
            return true;
        }
        return false;
    }

    frameGenSerial = serial;
    double gap;
    {
        std::lock_guard<std::mutex> lock(realLock);
        gap = lastRealGap;
    }
    const double interval = realInterval();
    // too heavy for this GPU at this pace (the cap fell under 1.2): try again from the full setting after a while, the load may have changed
    if (fgGuard.retry(interval, now).kind == fgpace::CostGuard::Event::Cleared)
        setFgNote("");
    const bool heavy = !fgForce.load() && fgGuard.heavy(interval);
    const double ratio = frameGenRatio(interval);
    fgStatGameFps = interval > 0 ? float(1.0 / interval) : 0.0f;
    if (ratio == 0) {
        // not generating (the game is too slow or too fast for the display, or has just started): the frame is drawn as it is
        if (fgRatio > 0 || fgSceneValid) {
            frameGen.cut();
            fgPhase = 0;
            fgSceneValid = false;
        }
        fgRatio = 0;
        fgGuard.idle(interval);
        fgState = heavy ? 4 : 1;
        if (fgState == 4)
            setFgNote("Too heavy for this GPU at this frame rate: generated frames would arrive late");
        fgStatMultiplier = 0;
        fgStatMs = 0;
        return false;
    }
    fgGuard.maxTier = fgQuality.load() ? 0 : fgpace::CostGuard::kMaxTier;
    const int cost = fgQuality.load() ? 0 : fgCost.load();      // the Quality engine has no tiers
    fgGuard.fixedTier = cost > 0 ? cost - 1 : -1;
    if (cost > 0) {
        fgGuard.tier = cost - 1;
        fgGuard.seeded = true;
    } else if (fgCostSeen > 0) {
        fgGuard.seeded = false;         // back to automatic: the GPU's starting tier is taken again
    }
    fgCostSeen = cost;
    if (fgRatio == 0)
        fgGuard.begin(interval);        // the game's pace now, before generation costs it anything
    fgRatio = ratio;
    fgStatMultiplier = float(ratio);

    if (!frameGen.prepare(display, sceneWidth, sceneHeight, fgQuality.load(), fgGuard.tier.load(), cost > 0)) {
        std::lock_guard<std::mutex> lock(fgReasonLock);
        fgReason = frameGen.why();
        fgState = 3;
        fgRatio = 0;
        return false;
    }
    fgState = 2;
    fgGuard.seed(frameGen.tier());      // a GPU known to be slow came up at a cheaper tier: the guard starts from there

    // a hitch (a shader compile, a streaming stall): this frame came far later than the game's pace. In-betweens across it would be one smeared
    // jump, then a wait anyway, so the real frame is shown as it is; it still starts the next pair. Only a clear outlier counts: both well over the
    // pace (x1.75) and by more than 15 ms.
    const bool hitch = interval > 0 && gap > interval * 1.75 && gap > interval + 0.015;
    if (hitch)
        fgHitches++;

    // the scene of this real frame, drawn into the buffer Vulkan reads
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, frameGen.beginScene());
    glViewport(0, 0, sceneWidth, sceneHeight);
    glClear(GL_COLOR_BUFFER_BIT);
    XForm::identity(tmpXForm2);
    drawingScene = true;
    gradeNow = false;
    drawShader = drawableShader;
    drawShader->use();
    glUniform2f(drawShader->getUniformLoc("viewSize"), sceneWidth, sceneHeight);
    renderWindows();
    drawShader->disable();
    drawingScene = false;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    const bool pair = frameGen.commitScene();
    fgSceneValid = true;
    viewportNeedsUpdate = true;

    auto presentationTime = (PFNEGLPRESENTATIONTIMEANDROIDPROC) eglGetProcAddress("eglPresentationTimeANDROID");
    auto swap = [&](bool timed, clock::time_point when) {
        if (timed && presentationTime)
            presentationTime(display, surface, (EGLnsecsANDROID) std::chrono::duration_cast<std::chrono::nanoseconds>(when.time_since_epoch()).count());
        result = eglSwapBuffers(display, surface);
        recorder.flush(display, surface, context);
        fgShownSince++;
    };

    if (!pair || hitch) {
        presentScene(frameGen.realTexture(), sceneWidth, sceneHeight);
        swap(false, {});
        fgPhase = 0;
        fgCadence.reset();
        return true;
    }

    // Frames go out at an even rate, `ratio` of them per real frame. Each shows the point between the previous real frame (phase 0) and this one
    // (1) that its time stands for, carried on from one real frame to the next, so a fractional ratio is as even as a whole one. A frame falling
    // on this real frame (within 5 %) is the real frame itself.
    const double snap = 0.05;
    const double stepSeconds = interval / ratio;
    const auto margin = std::chrono::microseconds(2000);       // drawing and swapping the frame itself
    const fgpace::Plan plan = fgpace::planPhases(fgPhase, ratio, FrameGen::kOutputs, snap);
    const double r = plan.r;
    const int count = plan.count;
    const float *phases = plan.phases;
    const double end = plan.end;

    const double submittedAt = secondsNow();
    bool ok = count == 0 || frameGen.generate(phases, count);
    const float perFrame = frameGen.generateMs() > 0 ? frameGen.generateMs() : 6.0f;
    fgStatMs = frameGen.generateMs();
    fgStatTier = float(frameGen.tier());
    // when each frame of this pair will be ready: the GPU time of the frames up to it, as each took last time (the first one carries the flow)
    float readyMs[FrameGen::kOutputs] = {};
    float usedMs = 0;
    for (int k = 0; k < count; k++) {
        usedMs += frameGen.outputMs(k) > 0 ? frameGen.outputMs(k) : perFrame;
        readyMs[k] = usedMs;
    }
    const float costMs = count > 0 ? usedMs / count : perFrame;

    // the cost guard (fg_pacing.hpp): a generated frame has to be ready within one display slot (interval / ratio), and the GPU's cost, not the
    // setting, decides how many it can make
    if (ok && count > 0 && frameGen.generateMs() > 0 && interval > 0) {
        auto event = fgGuard.pair(ratio, interval, costMs, submittedAt);
        if (event.kind == fgpace::CostGuard::Event::Held) {
            __android_log_print(ANDROID_LOG_INFO, "FrameGen", "cost guard: %.1f ms a generated frame does not fit %.1fx of a %.1f ms game frame; held to %.2fx", event.costMs, event.ratio, event.intervalMs, event.cap);
            if (event.cap >= 1.2 && !fgForce.load())
                setFgNote("Held to " + std::to_string(int(event.cap * 10 + 0.5) / 10.0).substr(0, 3) + "x: this GPU cannot make more frames in time");
        } else if (event.kind == fgpace::CostGuard::Event::Cleared) {
            setFgNote("");
        } else if (event.kind == fgpace::CostGuard::Event::Cheaper || event.kind == fgpace::CostGuard::Event::Richer) {
            __android_log_print(ANDROID_LOG_INFO, "FrameGen", "cost guard: engine tier %d (%s)", event.tier, event.kind == fgpace::CostGuard::Event::Cheaper ? "cheaper, generation costs more than it may" : "richer, there is room again");
        }
    }

    // each frame is shown at its time (fgpace::Cadence)
    auto schedule = [&](int k) {
        const double at = k < 0 ? fgCadence.due(k, submittedAt, 0, secondsNow(), stepSeconds) : fgCadence.due(k, submittedAt, readyMs[k], secondsNow(), stepSeconds);
        std::this_thread::sleep_until(clock::time_point(std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(at))) - margin);
        return at;
    };
    auto when = [&](double at) {
        return clock::time_point(std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(at)));
    };

    bool overtaken = false;
    for (int k = 0; k < count && ok; k++) {
        // a whole real frame behind (two newer ones arrived): the rest of this pair is dropped and the next one starts, rather than falling
        // further behind the game. One newer frame is normal: the last frames of a pair are shown a little after the next real frame arrives.
        if (k > 0 && contentSerial.load() - frameGenSerial >= 2) {
            frameGen.dropOutputs(k);
            overtaken = true;
            break;
        }
        const double at = schedule(k);
        GLuint texture = frameGen.takeOutput(k);
        presentScene(texture ? texture : frameGen.realTexture(), sceneWidth, sceneHeight);
        swap(true, when(at));
        fgCadence.shown(stepSeconds);
    }
    if (overtaken) {
        fgPhase = r;
        return true;
    }
    if (!ok || end <= 1.0 + snap) {
        // this real frame's turn
        const double at = schedule(-1);
        presentScene(frameGen.realTexture(), sceneWidth, sceneHeight);
        swap(true, when(at));
        fgCadence.shown(stepSeconds);
        fgPhase = ok ? end + r - 1.0 : r;
    } else {
        // its time fell between two generated frames: it is not shown, the cadence goes on with the next pair
        fgPhase = end - 1.0;
    }

    if (clock::now() - fgRateSince >= std::chrono::seconds(1)) {
        fgStatShownFps = float(fgShownSince / std::chrono::duration<double>(clock::now() - fgRateSince).count());
        // the other half of the guard (fg_pacing.hpp)
        const bool hitched = fgHitches > 0;
        fgHitches = 0;
        auto event = fgGuard.second(ratio, fgStatGameFps.load(), fgStatShownFps.load(), hitched, secondsNow());
        if (event.kind == fgpace::CostGuard::Event::None)
            event = fgGuard.loss(ratio, interval, secondsNow());
        if (event.kind == fgpace::CostGuard::Event::Cheaper) {
            __android_log_print(ANDROID_LOG_INFO, "FrameGen", "cost guard: engine tier %d (cheaper, the game or the display is not getting what it should)", event.tier);
        } else if (event.kind == fgpace::CostGuard::Event::Cleared) {
            setFgNote("");
        } else if (event.kind == fgpace::CostGuard::Event::Held && event.loss) {
            __android_log_print(ANDROID_LOG_INFO, "FrameGen", "cost guard: the game runs %.0f%% slower than before generation; held to %.2fx", event.slower * 100.0, event.cap);
            if (event.cap >= 1.5 && !fgForce.load())
                setFgNote("Held to " + std::to_string(int(event.cap * 10 + 0.5) / 10.0).substr(0, 3) + "x: more would slow the game down");
        } else if (event.kind == fgpace::CostGuard::Event::Held) {
            __android_log_print(ANDROID_LOG_INFO, "FrameGen", "cost guard: the display gets %.1f of the %.1f frames a second asked for; held to %.2fx", event.shownFps, event.askedFps, event.cap);
            if (event.cap >= 1.2 && !fgForce.load())
                setFgNote("Held to " + std::to_string(int(event.cap * 10 + 0.5) / 10.0).substr(0, 3) + "x: this GPU cannot show more frames in time");
        }
        __android_log_print(ANDROID_LOG_INFO, "FrameGen", "game %.1f fps -> shown %.1f fps (%.2fx), %.2f ms of GPU a generated frame, engine %s/%s", fgStatGameFps.load(), fgStatShownFps.load(), fgStatMultiplier.load(), fgStatMs.load(), frameGen.engineName(), frameGen.backendName());
        fgShownSince = 0;
        fgRateSince = clock::now();
    }
    return true;
}

// How the windows are shown, from how large they are on the screen (auto_filter.hpp). Nothing here is a setting.
void EGLRenderer::chooseFilter() {
    int rootWidth = shownWidth();
    int rootHeight = shownHeight();
    if (rootWidth <= 0 || rootHeight <= 0 || surfaceWidth <= 0 || surfaceHeight <= 0)
        return;
    
    float scaleX = static_cast<float>(fullscreen ? surfaceWidth : viewTransformation.viewWidth) / rootWidth;
    float scaleY = static_cast<float>(fullscreen ? surfaceHeight : viewTransformation.viewHeight) / rootHeight;
    float scale = std::max(scaleX, scaleY) * (magnifierEnabled ? magnifierZoom : 1.0f);
    filterScale = scale;
    
    AutoFilter::Kind before = filterChoice.kind;
    // a test source run with the pattern number plus 10 shows the screen plain, to tell what the filter costs
    filterChoice = AutoFilter::choose(testFps.load() > 0 && testPattern.load() >= 10 ? 1.0f : scale, before);
    
    if (filterChoice.kind != before) {
        static const char *names[] = { "plain", "upscale (GSR 1)", "sharpen (RCAS)" };
        __android_log_print(ANDROID_LOG_INFO, "AutoFilter", "%s: shown %.2fx", names[static_cast<int>(filterChoice.kind)], scale);
    }
}
    
// The test game: a 160 px checkered square moving across the screen at 700 px/s and bouncing, over a dark ground, a second one going down the screen.
// It moves with time, as a game does, so the frames in between have a true place to be.
void EGLRenderer::renderTestPattern() {
    if (!testTexture) {
        testTexture = allocateTexture(64, 64);
        static uint32_t pixels[64 * 64];
        for (int y = 0; y < 64; y++)
            for (int x = 0; x < 64; x++) {
                bool cell = ((x / 8) + (y / 8)) & 1;
                bool edge = x < 3 || y < 3 || x > 60 || y > 60;
                pixels[y * 64 + x] = edge ? 0xFFFFAD66 : cell ? 0xFFE8E8F0 : 0xFF2850C8;
            }
        updateTextureDrawable(testTexture.get(), 64, 64, pixels);
    }
    const float w = (float) shownWidth(), h = (float) shownHeight();
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - testStart).count();
    auto bounce = [](double position, double range) {
        double m = std::fmod(position, range * 2);
        return (float) (m < range ? m : range * 2 - m);
    };
    if (!testTextureB) {
        // the same board with its colours swapped, so one square can be told from the other where they cross
        testTextureB = allocateTexture(64, 64);
        static uint32_t pixels[64 * 64];
        for (int y = 0; y < 64; y++)
            for (int x = 0; x < 64; x++) {
                bool cell = ((x / 8) + (y / 8)) & 1;
                bool edge = x < 3 || y < 3 || x > 60 || y > 60;
                pixels[y * 64 + x] = edge ? 0xFF66FFAD : cell ? 0xFF28C850 : 0xFFF0E8E8;
            }
        updateTextureDrawable(testTextureB.get(), 64, 64, pixels);
    }
    const float size = 160.0f;
    drawShader->use();
    auto draw = [&](GLTexture *texture, float x, float y, float side) {
        XForm::set(tmpXForm1, x, y, side, side);
        XForm::multiply(tmpXForm1, tmpXForm1, tmpXForm2);
        renderDrawable(texture, 6, tmpXForm1, true, false, 64, 64);
    };
    switch (testPattern.load() % 10) {
        case 4:
            renderHeavyScene(w, h, t);
            break;
        case 1: {   // two squares that cross: the one in front hides part of the other, then uncovers it
            const float a = bounce(t * 500.0, w - size), b = (w - size) - bounce(t * 500.0, w - size);
            draw(testTextureB.get(), b, h * 0.4f + 50.0f, size);
            draw(testTexture.get(), a, h * 0.4f, size);
            break;
        }
        case 2: {   // the whole view panning fast, as a camera turn does
            const float shift = (float) std::fmod(t * 1100.0, size * 2);
            for (int row = 0; row * size < h + size; row++)
                for (int col = -2; col * size < w + size; col++)
                    draw(((row + col) & 1) ? testTextureB.get() : testTexture.get(), col * size + shift, row * size, size);
            break;
        }
        default: {   // two squares bouncing at different speeds
            draw(testTexture.get(), bounce(t * 700.0, w - size), h * 0.25f, size);
            draw(testTexture.get(), w * 0.5f, bounce(t * 420.0, h - size), size);
        }
    }
}

void EGLRenderer::renderHeavyScene(float width, float height, double t) {
    static const char *vertex = R"(#version 300 es
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
})";
    static const char *fragment = R"(#version 300 es
precision highp float;
uniform float t;
uniform float cut;
uniform int load;
uniform vec2 res;
out vec4 o;
float hash(vec2 p) { p = fract(p * vec2(123.34, 456.21)); p += dot(p, p + 45.32); return fract(p.x * p.y); }
float vnoise(vec2 p) {
    vec2 i = floor(p), f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    return mix(mix(hash(i), hash(i + vec2(1.0, 0.0)), f.x), mix(hash(i + vec2(0.0, 1.0)), hash(i + vec2(1.0)), f.x), f.y);
}
float fbm(vec2 p, int n) {
    float a = 0.5, s = 0.0;
    for (int i = 0; i < n; i++) { s += a * vnoise(p); p = p * 2.03 + 17.0; a *= 0.5; }
    return s;
}
void main() {
    vec2 q = gl_FragCoord.xy / res;
    float aspect = res.x / res.y;
    float cam = t * 0.35 * (1.0 + 0.4 * sin(t * 0.7)) + cut * 37.0;      // the camera pans, speeding up and slowing down; a cut jumps it elsewhere
    vec3 col = mix(vec3(0.55, 0.72, 0.95), vec3(0.95, 0.85, 0.7), q.y * 0.6);            // sky
    col += 0.18 * vec3(fbm(vec2(q.x * aspect * 1.5 + cam * 0.05, q.y * 3.0 + t * 0.02), 2));  // clouds, far and slow
    float far = 0.50 + 0.22 * fbm(vec2(q.x * aspect * 2.0 + cam * 0.15, 3.0), 2);            // far hills
    if (q.y < far) col = mix(vec3(0.30, 0.42, 0.55), vec3(0.20, 0.30, 0.40), (far - q.y) * 3.0) + 0.05 * vnoise(q * 80.0 + cam);
    float mid = 0.34 + 0.18 * fbm(vec2(q.x * aspect * 3.0 + cam * 0.45, 9.0), 2);            // nearer hills with detail
    if (q.y < mid) col = mix(vec3(0.20, 0.45, 0.25), vec3(0.10, 0.28, 0.14), (mid - q.y) * 4.0) * (0.8 + 0.4 * fbm(vec2(q.x * aspect * 40.0 + cam * 6.0, q.y * 40.0), 3));
    float ground = 0.16 + 0.04 * sin(q.x * aspect * 6.0 + cam * 2.0);                     // the ground, textured, at the camera's speed
    if (q.y < ground) col = vec3(0.45, 0.36, 0.25) * (0.6 + 0.8 * fbm(vec2(q.x * aspect * 60.0 + cam * 9.0, q.y * 60.0), 3));
    float pole = fract((q.x * aspect + cam * 1.3) * 0.7);                                  // poles in front, faster than everything behind
    if (pole < 0.025 && q.y < 0.62 && q.y > ground * 0.5) col = vec3(0.12, 0.10, 0.09) * (0.8 + 0.4 * hash(vec2(floor((q.x * aspect + cam * 1.3) * 0.7), q.y * 30.0)));
    for (int i = 0; i < 4; i++) {                                                           // figures crossing at their own speeds, one against the camera
        float fi = float(i);
        vec2 c = vec2(fract(t * (0.07 + 0.05 * fi) * (i == 2 ? -1.0 : 1.0) + fi * 0.27) * aspect * 1.2 - 0.1, 0.20 + 0.06 * fi + 0.02 * sin(t * 6.0 + fi));
        float d = length((vec2(q.x * aspect, q.y) - c) * vec2(1.0, 1.0));
        if (d < 0.045 + 0.01 * fi) col = mix(vec3(0.9, 0.2 + 0.2 * fi, 0.2), vec3(1.0), smoothstep(0.03, 0.045, d));
    }
    if (q.y > 0.94 && q.x < 0.25 && q.x > 0.02) col = mix(col, vec3(0.1, 0.8, 0.2), 0.85 * step(q.x, 0.02 + 0.23 * fract(t * 0.05)) + 0.15);   // a fixed HUD bar
    if (q.y < 0.1 && q.x > 0.75) col = mix(col, vec3(0.0), 0.5);
    float acc = 0.0;                                                                       // the weight: work the picture does not show
    for (int i = 0; i < load; i++) acc += vnoise(gl_FragCoord.xy * (0.01 + 0.003 * float(i & 7)) + t + float(i)) - 0.5;
    o = vec4(col + acc * 1e-4, 1.0);
})";
    if (!testProgram) {
        auto build = [](GLenum type, const char *source) {
            GLuint shader = glCreateShader(type);
            glShaderSource(shader, 1, &source, nullptr);
            glCompileShader(shader);
            GLint ok = 0;
            glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
            if (!ok) {
                char log[512];
                glGetShaderInfoLog(shader, sizeof log, nullptr, log);
                __android_log_print(ANDROID_LOG_ERROR, "TestSource", "shader: %s", log);
            }
            return shader;
        };
        GLuint program = glCreateProgram();
        glAttachShader(program, build(GL_VERTEX_SHADER, vertex));
        glAttachShader(program, build(GL_FRAGMENT_SHADER, fragment));
        glLinkProgram(program);
        testProgram = program;
        testLocTime = glGetUniformLocation(program, "t");
        testLocLoad = glGetUniformLocation(program, "load");
        testLocRes = glGetUniformLocation(program, "res");
        testLocCut = glGetUniformLocation(program, "cut");
    }
    const bool blend = glIsEnabled(GL_BLEND);
    glDisable(GL_BLEND);
    glUseProgram(testProgram);
    glUniform1f(testLocTime, (float) t);
    glUniform1f(testLocCut, (float) std::floor(t / 7.0));
    glUniform1i(testLocLoad, testGpuLoad.load());
    glUniform2f(testLocRes, width, height);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glUseProgram(0);
    if (blend) glEnable(GL_BLEND);
    drawShader->use();
    // how many scene frames were drawn a second and how long the thread took to submit them (the GPU's part shows in the frame generation line)
    using clock = std::chrono::steady_clock;
    static clock::time_point since = clock::now();
    static int frames = 0;
    frames++;
    if (clock::now() - since >= std::chrono::seconds(2)) {
        __android_log_print(ANDROID_LOG_INFO, "TestSource", "scene frames drawn: %.1f a second (gpu load %d, cpu %d threads x %d%%)",
                            frames / std::chrono::duration<double>(clock::now() - since).count(), testGpuLoad.load(), testCpuThreads.load(), testCpuPercent.load());
        frames = 0;
        since = clock::now();
    }
}

void EGLRenderer::setTestLoad(int gpuLoad, int cpuThreads, int cpuPercent) {
    testGpuLoad = std::max(0, gpuLoad);
    testCpuPercent = std::min(100, std::max(1, cpuPercent));
    testCpuRun = false;
    for (std::thread &worker : testCpuWorkers)
        if (worker.joinable())
            worker.join();
    testCpuWorkers.clear();
    testCpuThreads = std::max(0, std::min(cpuThreads, 16));
    testCpuRun = true;
    for (int i = 0; i < testCpuThreads.load(); i++)
        testCpuWorkers.emplace_back([this] {
            using clock = std::chrono::steady_clock;
            volatile double sink = 1.0;
            while (testCpuRun.load()) {
                // 10 ms periods: busy for the share asked, asleep for the rest, as a game's own threads are
                const auto busyUntil = clock::now() + std::chrono::microseconds(100 * testCpuPercent.load());
                while (clock::now() < busyUntil)
                    for (int k = 0; k < 200; k++) sink = sink * 1.0000001 + 0.5;
                std::this_thread::sleep_for(std::chrono::microseconds(100 * (100 - testCpuPercent.load())));
            }
        });
}

void EGLRenderer::setTestSource(int fps, int pattern) {
    testRun = false;
    if (testThread.joinable())
        testThread.join();
    testFps = fps;
    testPattern = pattern;
    if (fps <= 0)
        return;
    testStart = std::chrono::steady_clock::now();
    testRun = true;
    testThread = std::thread([this, fps] {
        using clock = std::chrono::steady_clock;
        const auto step = std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(1.0 / fps));
        auto next = clock::now();
        int count = 0;
        while (testRun.load()) {
            next += step;
            // pattern 3: bouncing squares and a stall of a tenth of a second every 20th frame, as a game that hitches
            if (testPattern.load() % 10 == 3 && ++count % 20 == 0)
                next += std::chrono::milliseconds(100);
            std::this_thread::sleep_until(next);
            markContentUpdate(7777, false);
            requestRenderer();
        }
    });
}

void EGLRenderer::renderWindows() {
    if (testFps.load() > 0) {
        renderTestPattern();
        return;
    }
    for (const auto& renderableWindow : renderableWindows) {
        if (renderableWindow == nullptr)
            continue;
        
        auto window = renderableWindow->window;
        if (!window) 
            continue;
            
        if (window->destroyed)
            continue;

        Drawable *external = window->externalContent.load(std::memory_order_acquire);
        if (!window->hasContent && external == nullptr)
            continue;

        if (window->isHidden())
            continue;

        if (external != nullptr)
            renderDrawable(external, renderableWindow->rootX, renderableWindow->rootY, true);
        else
            renderDrawable(window->drawable.get(), renderableWindow->rootX, renderableWindow->rootY, true);
    }
}

void EGLRenderer::renderCursor() {
    Window *rootWin = windowManager ? windowManager->getRootWindow() : nullptr;
    if (!rootWin)
        return;

    jobject pointWindowObj = env->CallObjectMethod(xServer->inputDeviceManager, cache->getPointWindow);
    std::shared_ptr<Window> pointWindow = nullptr;
    if (pointWindowObj) {
        jint id = env->GetIntField(pointWindowObj, cache->windowID);
        env->DeleteLocalRef(pointWindowObj);
        pointWindow = windowManager->getWindow(id);
    }
    auto cursor = (pointWindow != nullptr && !pointWindow->destroyed) ? pointWindow->cursor : nullptr;
    
    int x = std::clamp(cursorManager->pointer.posX, 0, std::max(0, rootWin->width - 1));
    int y = std::clamp(cursorManager->pointer.posY, 0, std::max(0, rootWin->height - 1));

    if (cursor != nullptr) {
        if (cursor->visible && cursor->image)
            renderDrawable(cursor->image.get(), x - cursor->hotspotX, y - cursor->hotspotY, false);
    }    
    else if (cursorManager->getRootCursor() && cursorManager->getRootCursor()->image) {
        renderDrawable(cursorManager->getRootCursor()->image.get(), x, y, false);
    }        
}

void EGLRenderer::renderDrawable(Drawable *drawable, int x, int y, bool isWindow) {
    if (drawable == nullptr)
        return;
    
    if (drawable->ahb != nullptr)
        cpuFlush(drawable->ahb);        // what the CPU drew since the last frame is published here, not after every operation
    
    if (drawable->glTexture == nullptr) {
        if (drawable->ahb != nullptr) 
            drawable->glTexture = allocateTextureDirect(drawable->ahb);
        else if (drawable->data != nullptr)
            drawable->glTexture = allocateTexture(drawable->width, drawable->height);
    }    
    else if (drawable->glTexture->sizeChanged) {
        if (drawable->ahb != nullptr) 
            reallocateTextureDirect(drawable->glTexture.get(), drawable->ahb);
        else    
            reallocateTexture(drawable->glTexture.get(), drawable->width, drawable->height);
            
        drawable->glTexture->sizeChanged = false;
    }
        
    if (drawable->glTexture->isDirty) {
        updateTextureDrawable(drawable->glTexture.get(), drawable->width, drawable->height, drawable->data);
        drawable->glTexture->isDirty = false;
    }    
    
    if (drawable->glTexture) {
        XForm::set(tmpXForm1, x - shownOriginX(), y - shownOriginY(), drawable->width, drawable->height);
        XForm::multiply(tmpXForm1, tmpXForm1, tmpXForm2);
        renderDrawable(drawable->glTexture.get(), 6, tmpXForm1, isWindow, drawable->isDirectContent ? drawable->swapRB : drawable->format == AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM, drawable->width, drawable->height);
    }
}

void EGLRenderer::updateScene() {
    renderableWindows.clear();
    if (!windowManager)
        return;
    auto lock = windowManager->windowLock.lock();
    Window *root = windowManager->getRootWindow();
    if (root)
        collectRenderableWindows(root, root->x, root->y);
}

void EGLRenderer::collectRenderableWindows(Window *window, int x, int y) {
    if (!window || window->destroyed || !window->mapped || !window->inputOutput)
        return;

    if (window != windowManager->getRootWindow()) {
        bool viewable = window->enabled;
        bool renderable = window->width > 1 && window->height > 1;

        if (viewable && renderable) {
            auto owned = windowManager->getWindow(window->id);
            if (owned) {
                auto renderableWindow = std::make_unique<struct RenderableWindow>();
                renderableWindow->rootX = x;
                renderableWindow->rootY = y;
                renderableWindow->window = std::move(owned);
                renderableWindows.push_back(std::move(renderableWindow));
            }
        }
    }

    for (const auto& child : window->children) {
        collectRenderableWindows(child, child->x + x, child->y + y);
    }
}

void EGLRenderer::updateWindowPosition(Window* window) {
    for (auto& renderableWindow : renderableWindows) {
        if (renderableWindow->window.get() == window) {
            renderableWindow->rootX = window->getRootX();
            renderableWindow->rootY = window->getRootY();
            break;
        }
    }
}

void EGLRenderer::init() {
    EGLBoolean result;
    
    display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display == EGL_NO_DISPLAY) {
        printf("Failed to get default display");
        return;
    }    
        
    EGLint major, minor;
    result = eglInitialize(display, &major, &minor);
    if (result != EGL_TRUE) {
        printf("Failed to initialize egl");
        return;
    }
    
    printf("Initialized egl major %d minor %d", major, minor);
    
    int num_configs;
    
    const EGLint attrib_list[] = {
        EGL_RED_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 0,
        EGL_STENCIL_SIZE, 0,
        EGL_NONE
    };
    
    // OpenGL ES 3 first (the automatic filter needs it, 3.1 for the upscaler's textureGather); the shaders of the drawables are version 1.00 ones that an ES 3 context takes as they are. When there is no ES 3 config or
    // context, the ES 2 context of before.
    const EGLint attrib_list_es3[] = {
        EGL_RED_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 0,
        EGL_STENCIL_SIZE, 0,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_NONE
    };
    
    eglBindAPI(EGL_OPENGL_ES_API);
    
    if (eglChooseConfig(display, attrib_list_es3, &config, 1, &num_configs) == EGL_TRUE && num_configs > 0) {
        const EGLint ctx_attrib_list_es3[] = {
            EGL_CONTEXT_CLIENT_VERSION, 3,
            EGL_NONE
        };
        
        context = eglCreateContext(display, config, EGL_NO_CONTEXT, ctx_attrib_list_es3);
    }
    
    if (context == EGL_NO_CONTEXT) {
        result = eglChooseConfig(display, attrib_list, &config, 1, &num_configs);
        if (result != EGL_TRUE || num_configs < 0) {
            printf("Failed to find suitable egl config");
            return;
        }
        
        const EGLint ctx_attrib_list[] = {
            EGL_CONTEXT_CLIENT_VERSION, 2,
            EGL_NONE
        };
        
        context = eglCreateContext(display, config, EGL_NO_CONTEXT, ctx_attrib_list);
        if (context == EGL_NO_CONTEXT) {
            printf("Failed to create egl context");
            return;
        }
    }
    
    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context);
    
    drawableShader = new DrawableShader();
    gradedDrawableShader = nullptr;     // the programs of an earlier context are gone with it
    gradedGsrShader = nullptr;
    gradedRcasShader = nullptr;
    
    // the filters of the automatic choice: sharpening from OpenGL ES 3.0, the upscaler from 3.1, each only when its shader links
    const char *version = (const char *) glGetString(GL_VERSION);
    int glMajor = 0, glMinor = 0;
    if (!version || sscanf(version, "OpenGL ES %d.%d", &glMajor, &glMinor) != 2)
        glMajor = glMinor = 0;
    
    gsrShader = nullptr;
    rcasShader = nullptr;
    
    if (glMajor > 3 || (glMajor == 3 && glMinor >= 1)) {
        gsrShader = new GsrShader();
        if (!gsrShader->isValid()) {
            delete gsrShader;
            gsrShader = nullptr;
        }
    }
    
    if (glMajor >= 3) {
        rcasShader = new RcasShader();
        if (!rcasShader->isValid()) {
            delete rcasShader;
            rcasShader = nullptr;
        }
    }
    
    contextMajor = glMajor;
    __android_log_print(ANDROID_LOG_INFO, "AutoFilter", "OpenGL ES %d.%d: upscale %s, sharpen %s", glMajor, glMinor, gsrShader ? "ready" : "not available", rcasShader ? "ready" : "not available");
}

void EGLRenderer::createEGLSurface(ANativeWindow *window) {
    EGLBoolean result;
    
    surface = eglCreateWindowSurface(display, config, window, nullptr);
    if (surface == EGL_NO_SURFACE) {
        printf("Failed to create window surface");
        return;
    }
    
    result = eglMakeCurrent(display, surface, surface, context);
    if (result != EGL_TRUE) {
        printf("Failed to make context current");
        return;
    }

    glFrontFace(GL_CCW);
    glDisable(GL_CULL_FACE);

    glDisable(GL_DEPTH_TEST);
    glDepthMask(false);

    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
}

void EGLRenderer::renderDrawable(GLTexture *texture, int length, float xform[], bool isFromWindow, bool swapColors, int width, int height) {
    // the windows through the automatic filter (one pass: the same draw that puts them on the screen); the cursor, and a container set to the nearest filter, stay as they are
    if (isFromWindow && frameFilter < 0)
        frameFilter = 0;
    Shader *filter = nullptr;
    if (isFromWindow && !drawingScene && textureFilter != TextureFilter::Nearest && width > 0 && height > 0) {
        if (filterChoice.kind == AutoFilter::Kind::Upscale)
            filter = gradeNow && gradedGsrShader && gradedGsrShader->isValid() ? static_cast<Shader *>(gradedGsrShader) : gsrShader;
        else if (filterChoice.kind == AutoFilter::Kind::Sharpen)
            filter = gradeNow && gradedRcasShader && gradedRcasShader->isValid() ? static_cast<Shader *>(gradedRcasShader) : rcasShader;
    }
    
    if (filter != nullptr) {
        frameFilter = static_cast<int>(filterChoice.kind);
        drawShader->disable();
        filter->use();
        if (filter == gradedGsrShader || filter == gradedRcasShader)
            setGradeUniforms(filter, height);
        glUniform2f(filter->getUniformLoc("viewSize"), shownWidth(), shownHeight());
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture->id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glUniform1i(filter->getUniformLoc("texture"), 0);
        glUniform1fv(filter->getUniformLoc("xform"), length, xform);
        glUniform1i(filter->getUniformLoc("swap_colors"), swapColors ? 1 : 0);
        if (filter == gsrShader || filter == gradedGsrShader) {
            glUniform4f(filter->getUniformLoc("ViewportInfo"), 1.0f / width, 1.0f / height, (float) width, (float) height);
            glUniform1f(filter->getUniformLoc("edgeSharpness"), filterChoice.edgeSharpness);
        }
        else {
            glUniform2f(filter->getUniformLoc("texelSize"), 1.0f / width, 1.0f / height);
        }
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glBindTexture(GL_TEXTURE_2D, 0);
        filter->disable();
        drawShader->use();
        if (gradeNow)
            setGradeUniforms(drawShader, height);
        return;
    }
    
    if (isFromWindow && gradeNow && !drawingScene)
        setGradeUniforms(drawShader, height);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture->id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, textureFilter == TextureFilter::Nearest ? GL_NEAREST : GL_LINEAR);      // (the upscaler may have set it to linear)
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, textureFilter == TextureFilter::Nearest ? GL_NEAREST : GL_LINEAR);
    glUniform1i(drawShader->getUniformLoc("texture"), 0);
    glUniform1fv(drawShader->getUniformLoc("xform"), length, xform);
    glUniform1i(drawShader->getUniformLoc("is_cursor"), isFromWindow ? 0 : 1);
    glUniform1i(drawShader->getUniformLoc("swap_colors"), swapColors ? 1 : 0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindTexture(GL_TEXTURE_2D, 0);
}

std::unique_ptr<GLTexture> EGLRenderer::allocateTextureDirect(AHardwareBuffer* hardwareBuffer) {
    if (!hardwareBuffer || !display)
        return nullptr;
    
    std::unique_ptr<GLTexture> texture = std::make_unique<GLTexture>();
    
    const EGLint attribList[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};

    EGLClientBuffer clientBuffer = eglGetNativeClientBufferANDROID(hardwareBuffer);
    if (!clientBuffer) 
        return nullptr;

    texture->eglImage = eglCreateImageKHR(display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, clientBuffer, attribList);
    if (!texture->eglImage)
        return nullptr;
    
    glGenTextures(1, (GLuint *)&texture->id);
    glActiveTexture(GL_TEXTURE0);

    glBindTexture(GL_TEXTURE_2D, texture->id);
    if (glGetError() != GL_NO_ERROR) {
        eglDestroyImageKHR(display, texture->eglImage);
        return nullptr;
    }
    
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, textureFilter == TextureFilter::Nearest ? GL_NEAREST : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, textureFilter == TextureFilter::Nearest ? GL_NEAREST : GL_LINEAR);

    glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, texture->eglImage);
    if (glGetError() != GL_NO_ERROR) {
        eglDestroyImageKHR(display, texture->eglImage);
        return nullptr;
    }

    glBindTexture(GL_TEXTURE_2D, 0);
    
    return texture;
}

std::unique_ptr<GLTexture> EGLRenderer::allocateTexture(int width, int height) {
    std::unique_ptr<GLTexture> texture = std::make_unique<GLTexture>();
    
    glGenTextures(1, (GLuint *)&texture->id);
    
    glActiveTexture(GL_TEXTURE0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glBindTexture(GL_TEXTURE_2D, texture->id);

    glTexImage2D(GL_TEXTURE_2D, 0, GL_BGRA_EXT, width, height, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, nullptr);

    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, textureFilter == TextureFilter::Nearest ? GL_NEAREST : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, textureFilter == TextureFilter::Nearest ? GL_NEAREST : GL_LINEAR);

    glBindTexture(GL_TEXTURE_2D, 0);
    
    return texture;
}

void EGLRenderer::reallocateTexture(GLTexture *texture, int width, int height) {
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture->id);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_BGRA_EXT, width, height, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, nullptr);
    glBindTexture(GL_TEXTURE_2D, 0);
}

void EGLRenderer::reallocateTextureDirect(GLTexture *texture, AHardwareBuffer* hardwareBuffer) {
    if (!hardwareBuffer || !display) {
        destroyTexture(texture);
        return;
    }
    
    const EGLint attribList[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};

    EGLClientBuffer clientBuffer = eglGetNativeClientBufferANDROID(hardwareBuffer);
    if (!clientBuffer) {
        destroyTexture(texture);
        return;
    }
    
    eglDestroyImageKHR(display, texture->eglImage);
    
    texture->eglImage = eglCreateImageKHR(display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, clientBuffer, attribList);
    if (!texture->eglImage) {
        destroyTexture(texture);
        return;
    }
    
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture->id);

    glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, texture->eglImage);
    if (glGetError() != GL_NO_ERROR) {
        destroyTexture(texture);
        return;
    }

    glBindTexture(GL_TEXTURE_2D, 0);
}

void EGLRenderer::destroyTexture(GLTexture* texture) {
    if (!texture) 
        return;
    
    glDeleteTextures(1, (GLuint *)&texture->id);
    eglDestroyImageKHR(display, texture->eglImage);
}

void EGLRenderer::updateTextureDrawable(GLTexture *texture, int width, int height, void *data) {
    glBindTexture(GL_TEXTURE_2D, texture->id);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_BGRA_EXT, GL_UNSIGNED_BYTE, data);
    glBindTexture(GL_TEXTURE_2D, 0);
}

void EGLRenderer::destroyEGLSurface() {
    if (display != EGL_NO_DISPLAY && surface != EGL_NO_SURFACE)
        eglDestroySurface(display, surface);
    surface = EGL_NO_SURFACE;
}

void EGLRenderer::destroyEGLContext() {
    recorder.stop(display);
    frameGen.destroy();
    {
        std::lock_guard<std::mutex> lock(controlsLock);
        for (ControlTile &tile : controlTiles) {      // the objects go with the context; the picture is read again from the bitmap
            tile.texture = 0;
            tile.texWidth = tile.texHeight = 0;
            tile.fresh = true;
            tile.pending.clear();
        }
        controlsGarbage.clear();
    }
    controlsShader = nullptr;
    if (display != EGL_NO_DISPLAY && context != EGL_NO_CONTEXT)
        eglDestroyContext(display, context);
    context = EGL_NO_CONTEXT;
}

void EGLRenderer::setTextureFilter(int textureFilter) {
    this->textureFilter = static_cast<TextureFilter>(textureFilter);
}
void EGLRenderer::setGradeUniforms(Shader *shader, int rows) {
    const float *v = gradeValues;
    glUniform4f(shader->getUniformLoc("gradeA"), v[0], v[1], v[2], v[3]);
    glUniform4f(shader->getUniformLoc("gradeB"), v[4], v[5], v[6], v[7]);
    glUniform3f(shader->getUniformLoc("gradeTint"), v[8], v[9], v[10]);
    glUniform3f(shader->getUniformLoc("gradeShadow"), v[11], v[12], v[13]);
    glUniform3f(shader->getUniformLoc("gradeLight"), v[14], v[15], v[16]);
    glUniform1f(shader->getUniformLoc("gradeRows"), static_cast<float>(rows));
}

// On the render thread, with the context current. A program that does not link is left out, and the picture is then shown as it is.
void EGLRenderer::makeGradedShaders() {
    gradedDrawableShader = new DrawableShader(true);
    if (!gradedDrawableShader->isValid())
        __android_log_print(ANDROID_LOG_WARN, "ColorGrade", "the colour program did not link");
    if (gsrShader != nullptr)
        gradedGsrShader = new GsrShader(true);
    if (rcasShader != nullptr)
        gradedRcasShader = new RcasShader(true);
    __android_log_print(ANDROID_LOG_INFO, "ColorGrade", "colour programs: plain %s, upscale %s, sharpen %s",
        gradedDrawableShader->isValid() ? "ok" : "failed", gradedGsrShader ? (gradedGsrShader->isValid() ? "ok" : "failed") : "-", gradedRcasShader ? (gradedRcasShader->isValid() ? "ok" : "failed") : "-");
}

void EGLRenderer::setColorGrade(const float *values) {
    if (values == nullptr) {
        queueEvent([this] { gradeOn = false; });
    } else {
        std::array<float, 20> copy;
        std::copy(values, values + 20, copy.begin());
        queueEvent([this, copy] {
            std::copy(copy.begin(), copy.end(), gradeValues);
            gradeOn = true;
        });
    }
    requestRenderer();
}


void EGLRenderer::setControlsBitmap(JNIEnv *jenv, jobject bitmap) {
    {
        std::lock_guard<std::mutex> lock(controlsLock);
        if (controlsBitmap != nullptr)
            jenv->DeleteGlobalRef(controlsBitmap);
        controlsBitmap = bitmap != nullptr ? jenv->NewGlobalRef(bitmap) : nullptr;
        for (const ControlTile &tile : controlTiles)
            if (tile.texture != 0)
                controlsGarbage.push_back(tile.texture);
        controlTiles.clear();
        controlsWidth = controlsHeight = 0;
    }
    controlsWaiting = false;
    requestRenderer(false);
}

// On the app's thread, right after it drew into the bitmap. [tiles] are the places where controls are (x, y, width, height each, in the
// bitmap's pixels); the part [left, top, right, bottom) changed. The changed part of each tile it touches is copied out here, so that the
// render thread never reads a half-drawn picture. The copying is done outside the lock the game's frame takes: a frame never waits for it.
void EGLRenderer::stageControls(JNIEnv *jenv, const int *tiles, int tileCount, int left, int top, int right, int bottom) {
    struct Job { int index, x, y, w, h; std::vector<uint8_t> data; };
    std::vector<Job> jobs;
    jobject bitmap;
    int width, height;
    {
        std::lock_guard<std::mutex> lock(controlsLock);
        if (controlsBitmap == nullptr)
            return;
        bitmap = controlsBitmap;                    // only this thread lets it go
        AndroidBitmapInfo info;
        if (AndroidBitmap_getInfo(jenv, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS || info.format != ANDROID_BITMAP_FORMAT_RGBA_8888)
            return;
        width = (int) info.width;
        height = (int) info.height;
        bool all = width != controlsWidth || height != controlsHeight;
        controlsWidth = width;
        controlsHeight = height;

        // the same places as before keep their textures; any other set starts over
        bool same = !all && (size_t) tileCount == controlTiles.size();
        for (int i = 0; same && i < tileCount; i++) {
            const ControlTile &tile = controlTiles[i];
            same = tile.x == tiles[i * 4] && tile.y == tiles[i * 4 + 1] && tile.w == tiles[i * 4 + 2] && tile.h == tiles[i * 4 + 3];
        }
        if (!same) {
            for (const ControlTile &tile : controlTiles)
                if (tile.texture != 0)
                    controlsGarbage.push_back(tile.texture);
            controlTiles.assign((size_t) tileCount, ControlTile());
            for (int i = 0; i < tileCount; i++) {
                controlTiles[i].x = tiles[i * 4];
                controlTiles[i].y = tiles[i * 4 + 1];
                controlTiles[i].w = tiles[i * 4 + 2];
                controlTiles[i].h = tiles[i * 4 + 3];
            }
            all = true;
        } else if (all) {
            for (ControlTile &tile : controlTiles)
                tile.fresh = true;
        }
        for (int i = 0; i < (int) controlTiles.size(); i++) {
            const ControlTile &tile = controlTiles[i];
            if (tile.w <= 0 || tile.h <= 0 || tile.x < 0 || tile.y < 0 || tile.x + tile.w > width || tile.y + tile.h > height)
                continue;
            // the part of the tile that changed, with what is still waiting from an earlier change
            int x0 = std::max(left, tile.x), y0 = std::max(top, tile.y), x1 = std::min(right, tile.x + tile.w), y1 = std::min(bottom, tile.y + tile.h);
            if (tile.fresh || all) {
                x0 = tile.x; y0 = tile.y; x1 = tile.x + tile.w; y1 = tile.y + tile.h;
            } else if (x1 <= x0 || y1 <= y0) {
                continue;                           // this change is elsewhere
            }
            if (!tile.pending.empty() && !tile.fresh && !all) {
                x0 = std::min(x0, tile.x + tile.pendX); y0 = std::min(y0, tile.y + tile.pendY);
                x1 = std::max(x1, tile.x + tile.pendX + tile.pendW); y1 = std::max(y1, tile.y + tile.pendY + tile.pendH);
            }
            jobs.push_back({ i, x0, y0, x1 - x0, y1 - y0, {} });
        }
    }
    if (jobs.empty())
        return;

    void *pixels = nullptr;
    AndroidBitmapInfo info;
    if (AndroidBitmap_getInfo(jenv, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS || AndroidBitmap_lockPixels(jenv, bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS)
        return;
    for (Job &job : jobs) {
        const size_t rowBytes = (size_t) job.w * 4;
        job.data.resize((size_t) job.h * rowBytes);
        for (int y = 0; y < job.h; y++)
            memcpy(job.data.data() + (size_t) y * rowBytes, static_cast<const uint8_t *>(pixels) + (size_t) (job.y + y) * info.stride + (size_t) job.x * 4, rowBytes);
    }
    AndroidBitmap_unlockPixels(jenv, bitmap);

    bool soon;
    {
        std::lock_guard<std::mutex> lock(controlsLock);
        if (controlsBitmap != bitmap || controlsWidth != width || controlsHeight != height)
            return;                                 // changed meanwhile: the next draw comes with the new picture
        for (Job &job : jobs) {
            if (job.index >= (int) controlTiles.size())
                continue;
            ControlTile &tile = controlTiles[job.index];
            if (tile.x > job.x || tile.y > job.y || tile.x + tile.w < job.x + job.w || tile.y + tile.h < job.y + job.h)
                continue;                           // not the tile it was cut for
            tile.pendX = job.x - tile.x;
            tile.pendY = job.y - tile.y;
            tile.pendW = job.w;
            tile.pendH = job.h;
            tile.pending.swap(job.data);
        }
        controlsWaiting = true;
        const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        soon = now - lastFrameNs.load() < 30000000;      // a frame is on its way anyway: the game is drawing
    }
    if (!soon)
        requestRenderer(false);
}

void EGLRenderer::showControls(bool shown) {
    controlsShown = shown;
    requestRenderer(false);
}

void EGLRenderer::nudgeControls() {
    if (controlsWaiting.load())
        requestRenderer(false);
}

// On the render thread, with the context current, after the picture and the cursor. Each tile is drawn into its own place on the display,
// whatever view the picture has; nothing else of the frame is touched, and with no control shown nothing is drawn at all.
void EGLRenderer::renderControls() {
    lastFrameNs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (!controlsShown.load())
        return;

    struct Place { GLuint texture; int x, y, w, h; };
    Place places[64];
    int count = 0;
    int width = 0, height = 0;
    {
        std::lock_guard<std::mutex> lock(controlsLock);
        if (!controlsGarbage.empty()) {
            glDeleteTextures((GLsizei) controlsGarbage.size(), controlsGarbage.data());
            controlsGarbage.clear();
        }
        if (controlsBitmap == nullptr || controlsWidth <= 0 || controlsHeight <= 0 || controlTiles.empty())
            return;
        width = controlsWidth;
        height = controlsHeight;
        for (ControlTile &tile : controlTiles) {
            if (tile.w <= 0 || tile.h <= 0 || count == 64)
                continue;
            if (tile.texture == 0) {
                glGenTextures(1, &tile.texture);
                glBindTexture(GL_TEXTURE_2D, tile.texture);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                tile.texWidth = tile.texHeight = 0;
            }
            const bool whole = tile.pendX == 0 && tile.pendY == 0 && tile.pendW == tile.w && tile.pendH == tile.h;
            if (tile.texWidth != tile.w || tile.texHeight != tile.h || tile.fresh) {
                // a texture that does not hold the picture yet (new, or a new context) is filled whole; what is waiting is that, or it is read from the bitmap
                if (tile.pending.empty() || !whole) {
                    AndroidBitmapInfo info;
                    void *pixels = nullptr;
                    tile.pending.clear();
                    if (AndroidBitmap_getInfo(env, controlsBitmap, &info) == ANDROID_BITMAP_RESULT_SUCCESS && AndroidBitmap_lockPixels(env, controlsBitmap, &pixels) == ANDROID_BITMAP_RESULT_SUCCESS) {
                        if (tile.x >= 0 && tile.y >= 0 && tile.x + tile.w <= (int) info.width && tile.y + tile.h <= (int) info.height) {
                            const size_t rowBytes = (size_t) tile.w * 4;
                            tile.pending.resize((size_t) tile.h * rowBytes);
                            for (int y = 0; y < tile.h; y++)
                                memcpy(tile.pending.data() + (size_t) y * rowBytes, static_cast<const uint8_t *>(pixels) + (size_t) (tile.y + y) * info.stride + (size_t) tile.x * 4, rowBytes);
                            tile.pendX = tile.pendY = 0;
                            tile.pendW = tile.w;
                            tile.pendH = tile.h;
                        }
                        AndroidBitmap_unlockPixels(env, controlsBitmap);
                    }
                }
                if (!tile.pending.empty()) {
                    glBindTexture(GL_TEXTURE_2D, tile.texture);
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tile.w, tile.h, 0, GL_RGBA, GL_UNSIGNED_BYTE, tile.pending.data());
                    tile.texWidth = tile.w;
                    tile.texHeight = tile.h;
                    tile.fresh = false;
                    tile.pending.clear();
                }
            } else if (!tile.pending.empty()) {
                // only the part that changed goes up
                glBindTexture(GL_TEXTURE_2D, tile.texture);
                glTexSubImage2D(GL_TEXTURE_2D, 0, tile.pendX, tile.pendY, tile.pendW, tile.pendH, GL_RGBA, GL_UNSIGNED_BYTE, tile.pending.data());
                tile.pending.clear();
            }
            if (tile.texWidth == tile.w && tile.texHeight == tile.h)
                places[count++] = { tile.texture, tile.x, tile.y, tile.w, tile.h };
        }
        controlsWaiting = false;
    }
    if (count == 0)
        return;
    if (controlsShader == nullptr) {
        controlsShader = new OverlayShader();
        if (controlsShader->isValid()) {
            controlsShader->use();                  // the texture unit stays with the program: set once
            glUniform1i(controlsShader->getUniformLoc("texture"), 0);
            controlsShader->disable();
        }
    }
    if (!controlsShader->isValid())
        return;

    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    glDisable(GL_SCISSOR_TEST);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);       // the bitmap's colours are premultiplied
    controlsShader->use();
    glActiveTexture(GL_TEXTURE0);
    const double scaleX = (double) surfaceWidth / width, scaleY = (double) surfaceHeight / height;
    for (int i = 0; i < count; i++) {
        // the tile's own place on the display: the quad that fills the viewport carries the whole tile
        const int left = (int) std::floor(places[i].x * scaleX), right = (int) std::ceil((places[i].x + places[i].w) * scaleX);
        const int top = (int) std::floor(places[i].y * scaleY), bottom = (int) std::ceil((places[i].y + places[i].h) * scaleY);
        glViewport(left, surfaceHeight - bottom, right - left, bottom - top);
        glBindTexture(GL_TEXTURE_2D, places[i].texture);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    glBindTexture(GL_TEXTURE_2D, 0);
    controlsShader->disable();
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    if (scissor)
        glEnable(GL_SCISSOR_TEST);
    applySurfaceViewport();
}

// ---------------------------------------------------------------------------------------------------------------------------------
// In-game recording (recorder.hpp)
// ---------------------------------------------------------------------------------------------------------------------------------

// Render thread. The picture sits where the display shows it: in the fitted view unless the game is shown fullscreen.
void EGLRenderer::captureRecording() {
    const bool shot = shotWanted.load();
    if ((!recorder.active() && !shot) || surface == EGL_NO_SURFACE || surfaceWidth <= 0 || surfaceHeight <= 0)
        return;
    int x = 0, y = 0, w = surfaceWidth, h = surfaceHeight;
    if (!fullscreen && viewTransformation.viewWidth > 0 && viewTransformation.viewHeight > 0) {
        x = std::clamp(viewTransformation.viewOffsetX, 0, surfaceWidth - 1);
        y = std::clamp(viewTransformation.viewOffsetY, 0, surfaceHeight - 1);
        w = std::min(viewTransformation.viewWidth, surfaceWidth - x);
        h = std::min(viewTransformation.viewHeight, surfaceHeight - y);
    }
    if (shot && shotWanted.exchange(false))
        grabScreenshot(x, y, w, h);
    if (recorder.active())
        recorder.capture(x, y, w, h, surfaceHeight);
}

// Render thread, with the screen's surface current and the picture drawn: reads it back, top row first and opaque.
void EGLRenderer::grabScreenshot(int x, int y, int w, int h) {
    std::vector<uint8_t> pixels((size_t) w * h * 4);
    GLint pack = 4, readFbo = 0;
    glGetIntegerv(GL_PACK_ALIGNMENT, &pack);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &readFbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint) readFbo);
    glPixelStorei(GL_PACK_ALIGNMENT, pack);
    const size_t row = (size_t) w * 4;
    std::vector<uint8_t> tmp(row);
    for (int i = 0; i < h / 2; i++) {
        uint8_t *top = pixels.data() + i * row, *bottom = pixels.data() + (size_t) (h - 1 - i) * row;
        memcpy(tmp.data(), top, row);
        memcpy(top, bottom, row);
        memcpy(bottom, tmp.data(), row);
    }
    for (size_t i = 3; i < pixels.size(); i += 4)
        pixels[i] = 255;
    {
        std::lock_guard<std::mutex> guard(shotLock);
        shotPixels.swap(pixels);
        shotW = w;
        shotH = h;
        shotReady = true;
    }
    shotCv.notify_all();
}

bool EGLRenderer::screenshot(std::vector<uint8_t> &pixels, int &w, int &h) {
    {
        std::lock_guard<std::mutex> guard(shotLock);
        shotReady = false;
        shotPixels.clear();
    }
    shotWanted = true;
    requestRenderer(true);                          // a frame has to be drawn for it, even when the game is still
    std::unique_lock<std::mutex> lock(shotLock);
    if (!shotCv.wait_for(lock, std::chrono::seconds(2), [this] { return shotReady; })) {
        shotWanted = false;
        return false;
    }
    pixels.swap(shotPixels);
    w = shotW;
    h = shotH;
    return w > 0 && h > 0;
}

bool EGLRenderer::startRecording(ANativeWindow *encoderWindow, int fps) {
    auto result = std::make_shared<std::promise<bool>>();
    std::future<bool> done = result->get_future();
    queueEvent([this, encoderWindow, fps, result]() {
        bool ok = false;
        if (display != EGL_NO_DISPLAY && surface != EGL_NO_SURFACE && context != EGL_NO_CONTEXT && contextMajor >= 3)
            ok = recorder.start(display, config, encoderWindow, fps);
        else
            ANativeWindow_release(encoderWindow);
        result->set_value(ok);
    });
    if (done.wait_for(std::chrono::seconds(3)) != std::future_status::ready)
        return false;       // the caller stops the recording too, which also undoes a start that comes late
    return done.get();
}

void EGLRenderer::stopRecording() {
    auto result = std::make_shared<std::promise<void>>();
    std::future<void> done = result->get_future();
    queueEvent([this, result]() {
        recorder.stop(display);
        result->set_value();
    });
    done.wait_for(std::chrono::seconds(3));
}
