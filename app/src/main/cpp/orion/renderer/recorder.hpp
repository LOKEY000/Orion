#pragma once

#include <android/native_window.h>
#include <android/log.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <vector>

#ifndef EGL_RECORDABLE_ANDROID
#define EGL_RECORDABLE_ANDROID 0x3142
#endif

// In-game video recording. The picture that is on its way to the screen is copied into the input surface of the phone's hardware video
// encoder (MediaCodec). The copy is taken just before the touch controls are drawn, so the video holds the game and its cursor and no buttons.
//
// Two steps, so that the screen's surface is never left in the middle of a frame (on Mali that blacks the screen out):
//   capture(): the screen's surface is still current. The picture is copied (scaled) into a small off-screen buffer of the context.
//   flush():   after the screen's frame has been swapped. The encoder's surface is made current, the buffer is copied into it, and the screen's
//              surface is made current again. Nothing of the screen's frame is touched by this.
//
// Everything here runs on the render thread, the only one that owns the EGL context.
class GameRecorder {
    public:
        bool active() const { return surface != EGL_NO_SURFACE; }

        // any thread. While paused no frame is taken.
        void setPaused(bool value) { paused = value; }

        // any thread. A picture drawn over the video, e.g. the performance display: RGBA rows from the top, at (x, y) from the top left of the screen's
        // surface. Null (or an empty size) takes it away.
        void setOverlay(const uint8_t *pixels, int w, int h, int x, int y) {
            std::lock_guard<std::mutex> guard(overlayLock);
            if (pixels == nullptr || w <= 0 || h <= 0) {
                overlayVisible = false;
                return;
            }
            overlayPixels.assign(pixels, pixels + (size_t) w * h * 4);
            overlayW = w;
            overlayH = h;
            overlayX = x;
            overlayY = y;
            overlayVisible = true;
            overlayDirty = true;
        }

        // Takes over `encoderWindow` (a reference from ANativeWindow_fromSurface); it is released by stop(), or here when starting fails.
        bool start(EGLDisplay display, EGLConfig shownConfig, ANativeWindow *encoderWindow, int fps) {
            stop(display);
            if (display == EGL_NO_DISPLAY || encoderWindow == nullptr) {
                if (encoderWindow) ANativeWindow_release(encoderWindow);
                return false;
            }
            blit = (BlitFramebuffer) eglGetProcAddress("glBlitFramebuffer");
            presentationTime = (PFNEGLPRESENTATIONTIMEANDROIDPROC) eglGetProcAddress("eglPresentationTimeANDROID");
            if (blit == nullptr || presentationTime == nullptr) {
                __android_log_print(ANDROID_LOG_WARN, "Recorder", "recording needs OpenGL ES 3 and EGL_ANDROID_presentation_time on this phone");
                ANativeWindow_release(encoderWindow);
                return false;
            }

            // a config like the one the screen uses, but one the encoder accepts; the plain one when the phone has no such config
            EGLint renderable = EGL_OPENGL_ES2_BIT;
            eglGetConfigAttrib(display, shownConfig, EGL_RENDERABLE_TYPE, &renderable);
            const EGLint attribs[] = {
                EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                EGL_DEPTH_SIZE, 0, EGL_STENCIL_SIZE, 0,
                EGL_RENDERABLE_TYPE, renderable,
                EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                EGL_RECORDABLE_ANDROID, EGL_TRUE,
                EGL_NONE
            };
            EGLConfig recordable = nullptr;
            EGLint count = 0;
            if (eglChooseConfig(display, attribs, &recordable, 1, &count) != EGL_TRUE || count < 1)
                recordable = shownConfig;

            surface = eglCreateWindowSurface(display, recordable, encoderWindow, nullptr);
            if (surface == EGL_NO_SURFACE && recordable != shownConfig)
                surface = eglCreateWindowSurface(display, shownConfig, encoderWindow, nullptr);
            if (surface == EGL_NO_SURFACE) {
                __android_log_print(ANDROID_LOG_WARN, "Recorder", "could not create the encoder surface (EGL error 0x%x)", eglGetError());
                ANativeWindow_release(encoderWindow);
                return false;
            }
            window = encoderWindow;
            eglQuerySurface(display, surface, EGL_WIDTH, &width);
            eglQuerySurface(display, surface, EGL_HEIGHT, &height);
            fps = std::clamp(fps, 10, 60);
            step = std::chrono::nanoseconds(1000000000LL / fps);
            slack = std::min(std::chrono::nanoseconds(4000000LL), step / 4);
            next = std::chrono::steady_clock::now();
            swapIntervalSet = false;
            pending = false;
            paused = false;
            __android_log_print(ANDROID_LOG_INFO, "Recorder", "recording %dx%d at up to %d fps", width, height, fps);
            return true;
        }

        void stop(EGLDisplay display) {
            pending = false;
            if (stagingFbo != 0 || stagingRbo != 0) {
                if (eglGetCurrentContext() != EGL_NO_CONTEXT) {     // the names die with the context anyway
                    if (stagingFbo) glDeleteFramebuffers(1, &stagingFbo);
                    if (stagingRbo) glDeleteRenderbuffers(1, &stagingRbo);
                }
                stagingFbo = stagingRbo = 0;
                stagingW = stagingH = 0;
            }
            if (overlayFbo != 0 || overlayTex != 0) {
                if (eglGetCurrentContext() != EGL_NO_CONTEXT) {
                    if (overlayFbo) glDeleteFramebuffers(1, &overlayFbo);
                    if (overlayTex) glDeleteTextures(1, &overlayTex);
                }
                overlayFbo = overlayTex = 0;
                overlayTexW = overlayTexH = 0;
                overlayReady = false;
            }
            if (surface != EGL_NO_SURFACE && display != EGL_NO_DISPLAY)
                eglDestroySurface(display, surface);
            surface = EGL_NO_SURFACE;
            if (window) ANativeWindow_release(window);
            window = nullptr;
        }

        // Step 1. Call with the screen's surface current, after the picture is drawn and before the touch controls are. (srcX, srcY, srcW, srcH) is
        // where the picture is on the screen's surface, in pixels from its bottom left corner.
        void capture(int srcX, int srcY, int srcW, int srcH, int surfaceH) {
            pending = false;
            if (surface == EGL_NO_SURFACE || paused.load() || srcW <= 0 || srcH <= 0 || width <= 0 || height <= 0)
                return;
            auto now = std::chrono::steady_clock::now();
            if (now + slack < next)
                return;                                     // not yet: the screen may run faster than the video

            // the picture is fitted into the video's frame with its own proportions; any room left over is black
            const double scale = std::min((double) width / srcW, (double) height / srcH);
            dstW = std::max(1, (int) (srcW * scale + 0.5));
            dstH = std::max(1, (int) (srcH * scale + 0.5));
            dstX = (width - dstW) / 2;
            dstY = (height - dstH) / 2;
            if (!ensureStaging(dstW, dstH))
                return;
            capX = srcX;
            capY = srcY;
            capW = srcW;
            capH = srcH;
            capSurfaceH = surfaceH;

            GLint readFbo = 0, drawFbo = 0;
            glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &readFbo);
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawFbo);
            uploadOverlay();                                // may bind other framebuffers: they are put back below
            const bool scissor = glIsEnabled(GL_SCISSOR_TEST) == GL_TRUE;
            if (scissor) glDisable(GL_SCISSOR_TEST);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);      // the screen's surface
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, stagingFbo);
            blit(srcX, srcY, srcX + srcW, srcY + srcH, 0, 0, dstW, dstH, GL_COLOR_BUFFER_BIT, GL_LINEAR);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint) readFbo);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint) drawFbo);
            if (scissor) glEnable(GL_SCISSOR_TEST);

            next += step;
            if (next < now)
                next = now + step;                          // fell behind (a stall): carry on from now, do not catch up in a burst
            stamp = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
            pending = true;
        }

        // Step 2. Call right after the screen's frame was swapped, with the screen's surface still current.
        void flush(EGLDisplay display, EGLSurface shown, EGLContext context) {
            if (!pending)
                return;
            pending = false;
            if (surface == EGL_NO_SURFACE || stagingFbo == 0)
                return;
            if (eglMakeCurrent(display, surface, surface, context) != EGL_TRUE) {
                __android_log_print(ANDROID_LOG_WARN, "Recorder", "could not draw into the encoder surface (EGL error 0x%x); recording stops", eglGetError());
                eglMakeCurrent(display, shown, shown, context);
                stop(display);
                return;
            }
            if (!swapIntervalSet) {
                eglSwapInterval(display, 0);                // never wait for a display refresh on the encoder's surface
                swapIntervalSet = true;
            }
            const bool scissor = glIsEnabled(GL_SCISSOR_TEST) == GL_TRUE;
            if (scissor) glDisable(GL_SCISSOR_TEST);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);      // the encoder's surface
            if (dstW != width || dstH != height) {
                GLfloat clear[4];
                glGetFloatv(GL_COLOR_CLEAR_VALUE, clear);
                glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
                glClear(GL_COLOR_BUFFER_BIT);
                glClearColor(clear[0], clear[1], clear[2], clear[3]);
            }
            glBindFramebuffer(GL_READ_FRAMEBUFFER, stagingFbo);
            blit(0, 0, dstW, dstH, dstX, dstY, dstX + dstW, dstY + dstH, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            if (overlayShown && capW > 0 && capH > 0) {
                // where the overlay lies in the video: its place on the screen, scaled like the picture
                const double sx = (double) dstW / capW, sy = (double) dstH / capH;
                const double glBottom = capSurfaceH - (drawY + drawH);          // the screen's y runs up from the bottom
                const int x0 = dstX + (int) ((drawX - capX) * sx + 0.5);
                const int y0 = dstY + (int) ((glBottom - capY) * sy + 0.5);
                const int x1 = x0 + std::max(1, (int) (drawW * sx + 0.5));
                const int y1 = y0 + std::max(1, (int) (drawH * sy + 0.5));
                glBindFramebuffer(GL_READ_FRAMEBUFFER, overlayFbo);
                blit(0, 0, drawW, drawH, x0, y1, x1, y0, GL_COLOR_BUFFER_BIT, GL_LINEAR);     // top and bottom swapped: the bitmap's first row is its top
            }
            presentationTime(display, surface, (EGLnsecsANDROID) stamp);
            eglSwapBuffers(display, surface);

            eglMakeCurrent(display, shown, shown, context);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            if (scissor) glEnable(GL_SCISSOR_TEST);
        }

    private:
        // Render thread, in capture(): puts a new overlay picture into its texture, and notes whether one is to be drawn this frame.
        void uploadOverlay() {
            std::lock_guard<std::mutex> guard(overlayLock);
            overlayShown = false;
            if (!overlayVisible)
                return;
            if (overlayDirty) {
                overlayDirty = false;
                GLint bound = 0;
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
                if (overlayTex == 0) {
                    glGenTextures(1, &overlayTex);
                    glBindTexture(GL_TEXTURE_2D, overlayTex);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                } else {
                    glBindTexture(GL_TEXTURE_2D, overlayTex);
                }
                if (overlayTexW == overlayW && overlayTexH == overlayH) {
                    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, overlayW, overlayH, GL_RGBA, GL_UNSIGNED_BYTE, overlayPixels.data());
                } else {
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, overlayW, overlayH, 0, GL_RGBA, GL_UNSIGNED_BYTE, overlayPixels.data());
                    overlayTexW = overlayW;
                    overlayTexH = overlayH;
                }
                glBindTexture(GL_TEXTURE_2D, (GLuint) bound);
                if (overlayFbo == 0)
                    glGenFramebuffers(1, &overlayFbo);
                glBindFramebuffer(GL_FRAMEBUFFER, overlayFbo);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, overlayTex, 0);
                overlayReady = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
                drawX = overlayX;
                drawY = overlayY;
                drawW = overlayW;
                drawH = overlayH;
            }
            overlayShown = overlayReady;
        }

        typedef void (*BlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);

        bool ensureStaging(int w, int h) {
            if (stagingFbo != 0 && stagingW == w && stagingH == h)
                return true;
            if (stagingFbo == 0) glGenFramebuffers(1, &stagingFbo);
            if (stagingRbo == 0) glGenRenderbuffers(1, &stagingRbo);
            GLint fbo = 0, rbo = 0;
            glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
            glGetIntegerv(GL_RENDERBUFFER_BINDING, &rbo);
            glBindRenderbuffer(GL_RENDERBUFFER, stagingRbo);
            glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, w, h);
            glBindFramebuffer(GL_FRAMEBUFFER, stagingFbo);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, stagingRbo);
            const bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
            glBindFramebuffer(GL_FRAMEBUFFER, (GLuint) fbo);
            glBindRenderbuffer(GL_RENDERBUFFER, (GLuint) rbo);
            if (!complete) {
                __android_log_print(ANDROID_LOG_WARN, "Recorder", "the recording buffer is not complete; no frame is recorded");
                stagingW = stagingH = 0;
                return false;
            }
            stagingW = w;
            stagingH = h;
            return true;
        }

        EGLSurface surface = EGL_NO_SURFACE;                // the encoder's
        ANativeWindow *window = nullptr;
        BlitFramebuffer blit = nullptr;
        PFNEGLPRESENTATIONTIMEANDROIDPROC presentationTime = nullptr;
        EGLint width = 0, height = 0;                       // the video frame
        int dstX = 0, dstY = 0, dstW = 0, dstH = 0;         // where the picture sits in it
        GLuint stagingFbo = 0, stagingRbo = 0;
        int stagingW = 0, stagingH = 0;
        bool pending = false;                               // a frame sits in the staging buffer, waiting for flush()
        std::atomic_bool paused{false};
        int capX = 0, capY = 0, capW = 0, capH = 0, capSurfaceH = 0;     // where the picture lay on the screen when it was taken

        // the overlay: set from any thread, drawn from the render thread
        std::mutex overlayLock;
        std::vector<uint8_t> overlayPixels;
        int overlayW = 0, overlayH = 0, overlayX = 0, overlayY = 0;
        bool overlayVisible = false, overlayDirty = false;
        GLuint overlayTex = 0, overlayFbo = 0;                          // render thread only, from here on
        int overlayTexW = 0, overlayTexH = 0;
        bool overlayReady = false, overlayShown = false;
        int drawX = 0, drawY = 0, drawW = 0, drawH = 0;                 // the overlay as it is in the texture
        int64_t stamp = 0;
        std::chrono::nanoseconds step{33333333};
        std::chrono::nanoseconds slack{4000000};
        std::chrono::steady_clock::time_point next;
        bool swapIntervalSet = false;
};
