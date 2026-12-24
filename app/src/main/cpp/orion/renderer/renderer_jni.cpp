#include "egl.hpp"

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#define LOG_TAG "Renderer"
#define printf(...) __android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__)

JNICache cache;
JNIXServer xserver;
WindowManager windowManager;
CursorManager cursorManager;
EGLRenderer renderer;

extern "C" jint JNI_OnLoad(JavaVM* vm, void*) {
    JNIEnv* env = nullptr;
    jint result = vm->GetEnv((void**)&env, JNI_VERSION_1_6);
    
    cache.init(vm, env);
    
    return JNI_VERSION_1_6;
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeInit(JNIEnv *env, jobject thiz, jobject context, jobject xServer) {
    windowManager.clear();

    jobject windowManagerObj = env->GetObjectField(xServer, cache.windowManager);
    jobject inputDeviceManagerObj = env->GetObjectField(xServer, cache.inputDeviceManager);
    jobject rootWindowObj = env->GetObjectField(windowManagerObj, cache.rootWindow);
    
    auto rootWindow = std::make_shared<struct Window>();
    
    rootWindow->id = env->GetIntField(rootWindowObj, cache.windowID);
    rootWindow->width = env->CallShortMethod(rootWindowObj, cache.windowGetWidth);
    rootWindow->height = env->CallShortMethod(rootWindowObj, cache.windowGetHeight);
    rootWindow->x = env->CallShortMethod(rootWindowObj, cache.windowGetX);
    rootWindow->y = env->CallShortMethod(rootWindowObj, cache.windowGetY);
    rootWindow->z_order = INT32_MIN;
    rootWindow->className = "";
    
    auto drawable = std::make_unique<struct Drawable>();
    jobject drawableObj = env->CallObjectMethod(rootWindowObj, cache.windowGetContent);
    jobject gpuImageObj = env->CallObjectMethod(drawableObj, cache.drawableGetGPUImage);
    
    drawable->id = env->GetIntField(drawableObj, cache.drawableID);
    drawable->glTexture = nullptr;
    drawable->width = env->GetShortField(drawableObj, cache.drawableWidth);
    drawable->height = env->GetShortField(drawableObj, cache.drawableHeight);
    
    drawable->ahb = (AHardwareBuffer *)env->CallLongMethod(gpuImageObj, cache.gpuImageGetAHB);
    drawable->stride = env->CallShortMethod(gpuImageObj, cache.gpuImageGetStride);
    drawable->format = env->GetIntField(gpuImageObj, cache.gpuImageFormat);
    
    drawable->data = nullptr;
    drawable->isDirectContent = false;
    
    rootWindow->drawable = std::move(drawable);
    
    env->DeleteLocalRef(drawableObj);
    env->DeleteLocalRef(gpuImageObj);
    
    rootWindow->cursor = nullptr;
    rootWindow->parent = nullptr;
    rootWindow->mapped = true;
    rootWindow->enabled = true;
    rootWindow->inputOutput = true;
    rootWindow->externalContent = nullptr;
    
    env->DeleteLocalRef(rootWindowObj);
    
    windowManager.setRootWindow(rootWindow.get());
    windowManager.addWindow(rootWindow->id, std::move(rootWindow));
    
    jclass contextClass = env->GetObjectClass(context);
    jmethodID getAssets = env->GetMethodID(contextClass, "getAssets", "()Landroid/content/res/AssetManager;");
    jobject assetManagerObject = env->CallObjectMethod(context, getAssets);
    AAssetManager *assetManager = AAssetManager_fromJava(env, assetManagerObject);
    
    AAsset *cursorAsset = AAssetManager_open(assetManager, "cursor.png", AASSET_MODE_BUFFER);
    off_t len = AAsset_getLength(cursorAsset);
    const unsigned char *data = static_cast<const unsigned char *>(AAsset_getBuffer(cursorAsset));
    
    int w, h, c, ret;
    unsigned char *cursorData = stbi_load_from_memory(data, len, &w, &h, &c, 4);
    
    AAsset_close(cursorAsset);
    
    auto cursorDrawable = std::make_unique<struct Drawable>();
    cursorDrawable->id = -1;
    cursorDrawable->glTexture = nullptr;
    cursorDrawable->isDirectContent = false;
    cursorDrawable->format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    cursorDrawable->width = w;
    cursorDrawable->height = h;
    cursorDrawable->data = nullptr;
    cursorDrawable->isDirectContent = false;
    
    AHardwareBuffer_Desc desc{};
    desc.width = w;
    desc.height = h;
    desc.format = cursorDrawable->format;
    desc.layers = 1;
    desc.usage = AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
                 AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                 AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
                 
    ret = AHardwareBuffer_allocate(&desc, &cursorDrawable->ahb);
    if (ret != 0)
        return; 
        
    AHardwareBuffer_Desc outDesc{};
    AHardwareBuffer_describe(cursorDrawable->ahb, &outDesc);
    cursorDrawable->stride = outDesc.stride;
        
    uint8_t *dst, *src;
        
    ret = AHardwareBuffer_lock(cursorDrawable->ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, reinterpret_cast<void **>(&dst));
    if (ret != 0)    
        return;
        
    src = reinterpret_cast<uint8_t *>(cursorData);
    
    for (int y = 0; y < h; ++y) {
        memcpy(dst + y * cursorDrawable->stride * 4, src + y * cursorDrawable->width * 4, cursorDrawable->width * 4);
    }
    
    AHardwareBuffer_unlock(cursorDrawable->ahb, nullptr);
    
    auto rootCursor = std::make_unique<struct Cursor>();
    rootCursor->id = cursorDrawable->id;
    rootCursor->image = std::move(cursorDrawable);
    rootCursor->hotspotX = 0;
    rootCursor->hotspotY = 0;
    rootCursor->visible = true;
    
    cursorManager.setRootCursor(std::move(rootCursor));
    
    xserver.windowManager = env->NewGlobalRef(windowManagerObj);
    xserver.inputDeviceManager = env->NewGlobalRef(inputDeviceManagerObj);
    // the debug bench activity (FgBenchActivity) is not an XServerDisplayActivity but answers getRefreshRate the same way
    const bool isDisplayActivity = env->IsInstanceOf(context, cache.xserverDisplayActivityClass);
    if (isDisplayActivity) {
        xserver.refreshRate = env->CallFloatMethod(context, cache.getRefreshRate);
    } else {
        jclass own = env->GetObjectClass(context);
        xserver.refreshRate = env->CallFloatMethod(context, env->GetMethodID(own, "getRefreshRate", "()F"));
        env->DeleteLocalRef(own);
    }
    xserver.xserver = env->NewGlobalRef(xServer);
    xserver.xserverDisplayActivity = env->NewGlobalRef(context);
    
    env->DeleteLocalRef(windowManagerObj);
    env->DeleteLocalRef(inputDeviceManagerObj);
    
    renderer.windowManager = &windowManager;
    renderer.cursorManager = &cursorManager;
    renderer.cache = &cache;
    renderer.xServer = &xserver;
    
    renderer.setTextureFilter(isDisplayActivity ? env->GetIntField(context, cache.textureFilter) : 1);
    renderer.start();
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeCreateWindow(JNIEnv *env, jobject thiz, jobject windowObj, jint parentId) {
    auto window = std::make_shared<struct Window>();
    window->id = env->GetIntField(windowObj, cache.windowID);
    window->width = env->CallShortMethod(windowObj, cache.windowGetWidth);
    window->height = env->CallShortMethod(windowObj, cache.windowGetHeight);
    window->x = env->CallShortMethod(windowObj, cache.windowGetX);
    window->y = env->CallShortMethod(windowObj, cache.windowGetY);
    window->z_order = 100;
    window->className = "";
    
    bool isInputOutput = env->CallBooleanMethod(windowObj, cache.windowIsInputOutput);
    window->inputOutput = isInputOutput;
    window->drawable = nullptr;
    
    if (isInputOutput) {
        auto drawable = std::make_unique<struct Drawable>();
        jobject drawableObj = env->CallObjectMethod(windowObj, cache.windowGetContent);
        jobject gpuImageObj = env->CallObjectMethod(drawableObj, cache.drawableGetGPUImage);
        
        drawable->id = env->GetIntField(drawableObj, cache.drawableID);
        drawable->glTexture = nullptr;
        drawable->width = env->GetShortField(drawableObj, cache.drawableWidth);
        drawable->height = env->GetShortField(drawableObj, cache.drawableHeight);
        drawable->data = nullptr;
        
        drawable->ahb = (AHardwareBuffer *)env->CallLongMethod(gpuImageObj, cache.gpuImageGetAHB);
        drawable->stride = env->CallShortMethod(gpuImageObj, cache.gpuImageGetStride);
        drawable->format = env->GetIntField(gpuImageObj, cache.gpuImageFormat);
        
        drawable->isDirectContent = false;
        window->drawable = std::move(drawable);
        
        env->DeleteLocalRef(drawableObj);
        env->DeleteLocalRef(gpuImageObj);
    }
    
    window->cursor = nullptr;
    window->mapped = false;
    window->parent = nullptr;
    window->compositeRedirected = false;
    window->externalContent = nullptr;
    window->enabled = true;
    
    {
        auto lock = windowManager.windowLock.lock();
        if (parentId > -1) {
            auto parent = windowManager.getWindow(parentId);
            if (parent) {
                window->parent = parent.get();
                parent->children.push_back(window.get());
            }
        }
        windowManager.addWindow(window->id, std::move(window));
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeMapWindow(JNIEnv *env, jobject thiz, jint id) {
    auto window = windowManager.getWindow(id);
    if (!window) 
        return;
        
    if (!windowManager.getUnviewableWMClass().empty() && !strcmp(window->className.c_str(), windowManager.getUnviewableWMClass().c_str()))
        window->enabled = false;
    
    window->mapped = true;
    
    renderer.queueEvent([]{ renderer.updateScene(); });
    renderer.requestRenderer();
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeUnmapWindow(JNIEnv *env, jobject thiz, jint id) {
    auto window = windowManager.getWindow(id);
    if (!window) 
        return;
    
    window->mapped = false;
    
    renderer.queueEvent([]{ renderer.updateScene(); });
    renderer.requestRenderer();
}

static void destroyWindowResourcesOnRenderThread(Window *window) {
    if (!window)
        return;

    std::vector<Window *> childrenCopy;
    {
        auto lock = windowManager.windowLock.lock();
        childrenCopy = window->children;
    }
    for (Window *child : childrenCopy)
        destroyWindowResourcesOnRenderThread(child);

    if (window->drawable && window->drawable->glTexture != nullptr) {
        renderer.destroyTexture(window->drawable->glTexture.get());
        window->drawable->glTexture.reset();
    }

    std::vector<Drawable *> orphaned;
    {
        std::lock_guard<std::mutex> dLock(window->directLock);
        window->destroyed = true;
        window->externalContent.store(nullptr, std::memory_order_release);
        for (auto &entry : window->directContents) {
            if (entry.second)
                orphaned.push_back(entry.second.release());
        }
        window->directContents.clear();
    }
    for (Drawable *old : orphaned) {
        if (old->glTexture != nullptr)
            renderer.destroyTexture(old->glTexture.get());
        delete old;
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeDestroyWindow(JNIEnv *env, jobject thiz, jint id) {
    auto window = windowManager.getWindow(id);
    if (!window)
        return;

    {
        std::lock_guard<std::mutex> dLock(window->directLock);
        window->destroyed = true;
    }

    renderer.queueEvent([window] {
        destroyWindowResourcesOnRenderThread(window.get());
        windowManager.deleteWindow(window.get());
        renderer.updateScene();
    });
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeCreateCursor(JNIEnv *env, jobject thiz, jobject cursorObj) {
    auto drawable = std::make_unique<struct Drawable>();
    jobject drawableObj = env->GetObjectField(cursorObj, cache.cursorImage);
    jobject gpuImageObj = env->CallObjectMethod(drawableObj, cache.drawableGetGPUImage);
    
    drawable->id = env->GetIntField(drawableObj, cache.drawableID);
    drawable->width = env->GetShortField(drawableObj, cache.drawableWidth);
    drawable->height = env->GetShortField(drawableObj, cache.drawableHeight);
    drawable->data = nullptr;
    
    drawable->ahb = (AHardwareBuffer *)env->CallLongMethod(gpuImageObj, cache.gpuImageGetAHB);
    drawable->stride = env->CallShortMethod(gpuImageObj, cache.gpuImageGetStride);
    drawable->format = env->GetIntField(gpuImageObj, cache.gpuImageFormat);
    
    drawable->isDirectContent = false;
    drawable->glTexture = nullptr;
    
    env->DeleteLocalRef(drawableObj);
    env->DeleteLocalRef(gpuImageObj);
    
    auto cursor = std::make_unique<struct Cursor>();
    cursor->id = env->GetIntField(cursorObj, cache.cursorID);
    cursor->image = std::move(drawable);
    cursor->hotspotX = env->GetIntField(cursorObj, cache.cursorHotspotX);
    cursor->hotspotY = env->GetIntField(cursorObj, cache.cursorHotspotY);
    cursor->visible = env->CallBooleanMethod(cursorObj, cache.cursorIsVisible);
   
    cursorManager.addCursor(cursor->id, std::move(cursor));
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeFreeCursor(JNIEnv *env, jobject thiz, jint id) {
    auto cursor = cursorManager.getCursor(id);
    if (!cursor)
        return;
    
    renderer.queueEvent([cursor] { 
        JNIEnv *env = cache.getEnv();
        if (cursor->image->glTexture != nullptr)
            renderer.destroyTexture(cursor->image->glTexture.get()); 
            
        jobject pointWindowObj = env->CallObjectMethod(xserver.inputDeviceManager, cache.getPointWindow);
        jint id = env->GetIntField(pointWindowObj, cache.windowID);
        auto pointWindow = windowManager.getWindow(id);
        if (pointWindow && pointWindow->cursor == cursor) pointWindow->cursor = nullptr;     
            
        cursorManager.removeCursor(env, cursor);
    });
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeBindCursor(JNIEnv *env, jobject thiz, jint windowId, jint cursorId, jboolean visible) {
    auto window = windowManager.getWindow(windowId);
    if (!window) 
        return;
        
    auto cursor = cursorManager.getCursor(cursorId);
    if (!cursor) 
        return;
      
    cursor->visible = visible;
    
    window->cursor = cursor;
    {
        auto lock = windowManager.windowLock.lock();
        for (auto &child : window->children)
            child->cursor = cursor;
    }
    
    renderer.requestRenderer();
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativePointerMove(JNIEnv *env, jclass obj, jint posX, jint posY) {
    cursorManager.pointer.posX = posX;
    cursorManager.pointer.posY = posY;

    // A pointer that is not drawn (games that take the mouse hide it, and Wine reports where it is on every move) and
    // that moves nothing else (the follow and zoom views) changes nothing in the picture: a frame for each move would
    // only take the GPU from the game.
    bool moves = renderer.screenOffsetYRelativeToCursor || (renderer.magnifierEnabled && renderer.magnifierZoom != 1.0f);
    if (renderer.cursorVisible || moves)
        renderer.requestRenderer(false);
}


extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeChangeWindowZOrder(JNIEnv *env, jobject thiz, jint stackMode, jint id, jint siblingId) {
    auto window = windowManager.getWindow(id);
    auto sibling = windowManager.getWindow(siblingId);
    
    if (!window) 
        return;
    
    windowManager.changeZOrder(stackMode, window.get(), sibling.get());
    
    renderer.queueEvent([]{ renderer.updateScene(); });
    renderer.requestRenderer();
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeUpdateWindowGeometry(JNIEnv *env, jobject thiz, jint id, jint width, jint height, jint x, jint y, jboolean resized, jobject windowObj) {
    auto window = windowManager.getWindow(id);
    if (!window)
        return;
    
    window->width = width;
    window->height = height;
    window->x = x;
    window->y = y;
    
    if (resized && window->inputOutput) {
        jobject drawableObj = env->CallObjectMethod(windowObj, cache.windowGetContent);
        jobject gpuImageObj = env->CallObjectMethod(drawableObj, cache.drawableGetGPUImage);
        
        window->drawable->data = nullptr;
        window->drawable->width = width;
        window->drawable->height = height;
        window->drawable->ahb = (AHardwareBuffer *)env->CallLongMethod(gpuImageObj, cache.gpuImageGetAHB);
        window->drawable->stride = env->CallShortMethod(gpuImageObj, cache.gpuImageGetStride);
        
        env->DeleteLocalRef(drawableObj);
        env->DeleteLocalRef(gpuImageObj);
        
        if (window->drawable->glTexture != nullptr) 
            window->drawable->glTexture->sizeChanged = true;
    }
    
    if (resized) {
        renderer.queueEvent([]{ renderer.updateScene(); });
    } else {
        renderer.queueEvent([window]{ renderer.updateWindowPosition(window.get()); });
        renderer.queueEvent([]{ renderer.updateScene(); });
    }
    renderer.requestRenderer();
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeUpdateWindowContent(JNIEnv *env, jclass obj, jint id) {
    auto window = windowManager.getWindow(id);
    if (!window) 
        return;
    
    window->hasContent = true;
    
    renderer.markContentUpdate(id, false);
    renderer.requestRenderer();
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeReparentWindow(JNIEnv *env, jobject thiz, jint id, jint parentId, jshort x, jshort y) {
    auto window = windowManager.getWindow(id);
    auto parent = windowManager.getWindow(parentId);
    
    if (!window || !parent) 
        return;
    
    window->x = x;
    window->y = y;
    
    windowManager.reparentWindow(window.get(), parent.get());
    
    renderer.queueEvent([window]{ renderer.updateWindowPosition(window.get()); });
    renderer.queueEvent([]{ renderer.updateScene(); });
    renderer.requestRenderer();
}


extern "C" JNIEXPORT jint JNICALL
Java_com_orion_emu_widget_XServerView_nativeFilterState(JNIEnv *env, jobject thiz) {
    return renderer.drawnFilter.load();
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeToggleFullscreen(JNIEnv *env, jobject thiz) {
    renderer.toggleFullscreen = true;
    
    renderer.requestRenderer();
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeSetScreenArea(JNIEnv *env, jobject thiz, jint x, jint y, jint width, jint height) {
    renderer.areaX = x;
    renderer.areaY = y;
    renderer.areaWidth = width;
    renderer.areaHeight = height;
    renderer.areaChanged = true;
    renderer.requestRenderer();
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeSetCursorVisible(JNIEnv *env, jobject thiz, jboolean visible) {
    renderer.cursorVisible = visible;
    renderer.requestRenderer();
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeSetScreenOffsetYRelativeToCursor(JNIEnv *env, jobject thiz, jboolean cond) {
    renderer.screenOffsetYRelativeToCursor = cond;
    renderer.requestRenderer();
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeSetMagnifierZoom(JNIEnv *env, jobject thiz, float magnifierZoom) {
    renderer.magnifierZoom = magnifierZoom;
    renderer.requestRenderer();
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeSetColorGrade(JNIEnv *env, jobject thiz, jfloatArray values) {
    if (values == nullptr || env->GetArrayLength(values) < 20) {
        renderer.setColorGrade(nullptr);
        return;
    }
    jfloat *numbers = env->GetFloatArrayElements(values, nullptr);
    renderer.setColorGrade(numbers);
    env->ReleaseFloatArrayElements(values, numbers, JNI_ABORT);
}

// The touch controls, drawn by the app into a bitmap and shown over the picture by the renderer (see EGLRenderer::renderControls).
extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeSetControlsBitmap(JNIEnv *env, jobject thiz, jobject bitmap) {
    renderer.setControlsBitmap(env, bitmap);
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeUpdateControls(JNIEnv *env, jobject thiz, jintArray tiles, jint left, jint top, jint right, jint bottom) {
    const jsize count = tiles != nullptr ? env->GetArrayLength(tiles) / 4 : 0;
    jint *places = tiles != nullptr ? env->GetIntArrayElements(tiles, nullptr) : nullptr;
    renderer.stageControls(env, places, count, left, top, right, bottom);
    if (places != nullptr)
        env->ReleaseIntArrayElements(tiles, places, JNI_ABORT);
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeShowControls(JNIEnv *env, jobject thiz, jboolean shown) {
    renderer.showControls(shown);
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeNudgeControls(JNIEnv *env, jobject thiz) {
    renderer.nudgeControls();
}

// A made-up game that presents at [fps] (0 stops it), for trying frame generation without one. Debug builds only call this.
extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeSetTestSource(JNIEnv *env, jobject thiz, jint fps, jint pattern) {
    renderer.setTestSource(fps, pattern);
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeSetTestLoad(JNIEnv *env, jobject thiz, jint gpuLoad, jint cpuThreads, jint cpuPercent) {
    renderer.setTestLoad(gpuLoad, cpuThreads, cpuPercent);
}

// The screen's refresh rate changed (the system or the app moved it): frame generation reads it for how many frames the screen can show.
extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeSetRefreshRate(JNIEnv *env, jobject thiz, jfloat hertz) {
    if (hertz >= 20.0f) xserver.refreshRate = hertz;
}

// The in-game menu is up (true) or gone: while it is, no frames are generated. Safe from any thread.
extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeSetFrameGenPaused(JNIEnv *env, jobject thiz, jboolean paused) {
    renderer.fgPaused = paused;
}

// In-game recording: the Surface is the input of a MediaCodec video encoder. Blocks until the render thread has done it, so call from a worker thread.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_orion_emu_widget_XServerView_nativeStartRecording(JNIEnv *env, jobject thiz, jobject surface, jint fps) {
    ANativeWindow *encoderWindow = ANativeWindow_fromSurface(env, surface);
    if (!encoderWindow)
        return JNI_FALSE;
    return renderer.startRecording(encoderWindow, fps) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeStopRecording(JNIEnv *env, jobject thiz) {
    renderer.stopRecording();
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeSetRecordingPaused(JNIEnv *env, jobject thiz, jboolean paused) {
    renderer.setRecordingPaused(paused == JNI_TRUE);
}

// A picture (a direct ByteBuffer of RGBA rows from the top) drawn over the recording; null takes it away.
extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeSetRecordingOverlay(JNIEnv *env, jobject thiz, jobject pixels, jint width, jint height, jint x, jint y) {
    const uint8_t *data = pixels ? (const uint8_t *) env->GetDirectBufferAddress(pixels) : nullptr;
    if (data && env->GetDirectBufferCapacity(pixels) < (jlong) width * height * 4)
        data = nullptr;
    renderer.setRecordingOverlay(data, width, height, x, y);
}

extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_orion_emu_widget_XServerView_nativeScreenshot(JNIEnv *env, jobject thiz, jintArray size) {
    std::vector<uint8_t> pixels;
    int w = 0, h = 0;
    if (!renderer.screenshot(pixels, w, h))
        return nullptr;
    jbyteArray out = env->NewByteArray((jsize) pixels.size());
    if (!out)
        return nullptr;
    env->SetByteArrayRegion(out, 0, (jsize) pixels.size(), (const jbyte *) pixels.data());
    const jint dims[2] = {w, h};
    env->SetIntArrayRegion(size, 0, 2, dims);
    return out;
}

// Frame generation: on or off, how many frames to show per game frame, and which engine. Safe from any thread.
extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeSetFrameGen(JNIEnv *env, jobject thiz, jboolean enabled, jint mode, jint multiplier, jint target, jboolean quality, jint cost, jboolean force) {
    renderer.fgMode = mode;
    renderer.fgMultiplier = multiplier;
    renderer.fgTarget = target;
    renderer.fgQuality = quality;
    renderer.fgCost = cost;
    renderer.fgForce = force;
    renderer.fgGuard.cap = 0;       // a new choice starts the guard again
    renderer.fgEnabled = enabled;
    renderer.requestRenderer();
}

// {state (0 off, 1 on but not generating, 2 generating, 3 not available), frames shown per game frame, the game's frame rate, the frame rate shown, GPU ms per generated frame, the engine's cost tier}
extern "C" JNIEXPORT jfloatArray JNICALL
Java_com_orion_emu_widget_XServerView_nativeFrameGenStats(JNIEnv *env, jobject thiz) {
    float values[6] = { (float) renderer.fgState.load(), renderer.fgStatMultiplier.load(), renderer.fgStatGameFps.load(), renderer.fgStatShownFps.load(), renderer.fgStatMs.load(), renderer.fgStatTier.load() };
    jfloatArray result = env->NewFloatArray(6);
    env->SetFloatArrayRegion(result, 0, 6, values);
    return result;
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_orion_emu_widget_XServerView_nativeFrameGenReason(JNIEnv *env, jobject thiz) {
    return env->NewStringUTF(renderer.frameGenReason().c_str());
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeSetUnviewableWMClass(JNIEnv *env, jobject thiz, jstring unviewableWMName) {
    const char *chars = env->GetStringUTFChars(unviewableWMName, nullptr);
    std::string str(chars);
    env->ReleaseStringUTFChars(unviewableWMName, chars);
    windowManager.setUnviewableWMClass(str);
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeSetWindowClassName(JNIEnv *env, jobject thiz, jint id, jstring className) {
    auto window = windowManager.getWindow(id);
    if (!window) 
        return;
    
    const char *chars = env->GetStringUTFChars(className, nullptr);
    std::string str(chars);
    env->ReleaseStringUTFChars(className, chars);
    window->className = str;
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeCreateSurface(JNIEnv *env, jobject thiz, jobject surface) {
    ANativeWindow *window = ANativeWindow_fromSurface(env, surface);
    renderer.createSurface(window);
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeDestroySurface(JNIEnv *env, jobject thiz) {
    renderer.destroySurface();
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeChangeSurface(JNIEnv *env, jobject thiz, jint width, jint height) {
    renderer.changeSurface(width, height);
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativePause(JNIEnv *env, jobject thiz) {
    renderer.pause();
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeResume(JNIEnv *env, jobject thiz) {
    renderer.resume();
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeStop(JNIEnv *env, jobject thiz) {
    renderer.stop();
    windowManager.clear();
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeAddDirectContent(JNIEnv *env, jobject thiz, jint windowId, jobject drawableObj, jboolean rgbaHoldsBgr) {
    auto window = windowManager.getWindow(windowId);
    if (!window)
        return;

    if (window->parent)
        window->parent->surface = window.get();

    auto drawable = std::make_unique<struct Drawable>();
    drawable->id = env->GetIntField(drawableObj, cache.drawableID);
    drawable->glTexture = nullptr;
    drawable->width = env->GetShortField(drawableObj, cache.drawableWidth);
    drawable->height = env->GetShortField(drawableObj, cache.drawableHeight);
    drawable->data = nullptr;

    jobject gpuImageObj = env->CallObjectMethod(drawableObj, cache.drawableGetGPUImage);
    drawable->ahb = (AHardwareBuffer *)env->CallLongMethod(gpuImageObj, cache.gpuImageGetAHB);
    drawable->stride = env->CallShortMethod(gpuImageObj, cache.gpuImageGetStride);
    drawable->format = env->GetIntField(gpuImageObj, cache.gpuImageFormat);

    drawable->isDirectContent = true;
    // As in Winlator Mali: whatever wrapper filled the buffer, one declared RGBA is read with red and blue swapped, so colours are right with any of them
    drawable->swapRB = rgbaHoldsBgr && (drawable->format == AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM || drawable->format == AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM);

    env->DeleteLocalRef(gpuImageObj);

    Drawable *old = nullptr;
    {
        std::lock_guard<std::mutex> dLock(window->directLock);
        if (window->destroyed)
            return;
        window->externalContent.store(nullptr, std::memory_order_release);
        auto &slot = window->directContents[drawable->id];
        if (slot)
            old = slot.release();
        slot = std::move(drawable);
    }

    if (old) {
        /* an older content with this id: the render thread may still be drawing it, so it is freed there */
        renderer.queueEvent([old] {
            if (old->glTexture != nullptr)
                renderer.destroyTexture(old->glTexture.get());
            delete old;
        });
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeUpdateDirectContent(JNIEnv *env, jclass obj, jint windowId, jint drawableId) {
    auto window = windowManager.getWindow(windowId);
    if (!window)
        return;

    bool found = false;
    {
        std::lock_guard<std::mutex> dLock(window->directLock);
        if (!window->destroyed) {
            auto it = window->directContents.find(drawableId);
            if (it != window->directContents.end() && it->second) {
                window->externalContent.store(it->second.get(), std::memory_order_release);
                found = true;
            }
        }
    }
    if (!found)
        return;

    renderer.markContentUpdate(windowId, true);

    {
        auto lock = windowManager.windowLock.lock();
        if (window->hasSiblings() && !window->isOnTop()) {
            windowManager.changeZOrder(1, window.get(), nullptr);
            renderer.queueEvent([]{ renderer.updateScene(); });
        }
    }

    renderer.requestRenderer();
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeRemoveDirectContent(JNIEnv *env, jclass obj, jint windowId, jint drawableId) {
    auto window = windowManager.getWindow(windowId);
    if (!window)
        return;

    Drawable *old = nullptr;
    {
        std::lock_guard<std::mutex> dLock(window->directLock);
        auto it = window->directContents.find(drawableId);
        if (it == window->directContents.end())
            return;
        old = it->second.release();
        window->directContents.erase(it);
        if (window->externalContent.load(std::memory_order_relaxed) == old)
            window->externalContent.store(nullptr, std::memory_order_release);
    }

    renderer.queueEvent([old] {
        if (old->glTexture != nullptr)
            renderer.destroyTexture(old->glTexture.get());
        delete old;
    });
    renderer.requestRenderer();
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeSetCompositeRedirected(JNIEnv *env, jclass obj, jint windowId, jboolean redirected) {
    auto window = windowManager.getWindow(windowId);
    if (!window) 
        return;
    
    window->compositeRedirected = redirected;
}

extern "C" JNIEXPORT void JNICALL
Java_com_orion_emu_widget_XServerView_nativeCompositeRedirect(JNIEnv *env, jclass obj, jint srcDrawableId, jint dstDrawableId, jshort dstX, jshort dstY) {
    auto srcWindow = windowManager.getWindow(srcDrawableId);
    if (!srcWindow) 
        return;
    
    auto dstWindow = windowManager.getWindow(dstDrawableId);
    if (!dstWindow)
        return;
    
    if (!srcWindow->isAncestorOf(dstWindow.get())) {
        bool positionChanged = false;
        bool zOrderChanged = false;
        std::shared_ptr<Window> sibling = nullptr;
        {
            auto lock = windowManager.windowLock.lock();
            Window *sib = srcWindow->getWindowSibling(dstWindow.get());
            if (!sib)
                return;
            sibling = windowManager.getWindow(sib->id);
            if (!sibling)
                return;

            int posX = dstWindow->x + dstX;
            int posY = dstWindow->y + dstY;

            if (sibling->x != posX || sibling->y != posY) {
                sibling->x = posX;
                sibling->y = posY;
                positionChanged = true;
            }

            if (sibling->z_order <= dstWindow->z_order) {
                windowManager.changeZOrder(1, sibling.get(), dstWindow.get());
                zOrderChanged = true;
            }
        }

        if (positionChanged || zOrderChanged)  {
            renderer.queueEvent([sibling]{ renderer.updateWindowPosition(sibling.get()); });
            renderer.queueEvent([]{ renderer.updateScene(); });
        }
    }
}
