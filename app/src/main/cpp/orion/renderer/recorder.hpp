#pragma once

#include <android/native_window.h>
#include <android/log.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

#include <algorithm>
#include <chrono>
#include <cstdint>

#ifndef EGL_RECORDABLE_ANDROID
#define EGL_RECORDABLE_ANDROID 0x3142
#endif

// In-game video recording. The picture that is already on its way to the screen is copied, once per recorded frame, into the input surface of
// the phone's hardware video encoder (MediaCodec): one GPU copy and nothing else, so the cost is a fraction of a system screen recorder.
// The copy is taken just before the touch controls are drawn, so the video holds the game (and its cursor) and no on-screen buttons.
//
// Everything here runs on the render thread, the only one that owns the EGL context.
class GameRecorder {
    public:
        bool active() const { return surface != EGL_NO_SURFACE; }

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
            __android_log_print(ANDROID_LOG_INFO, "Recorder", "recording %dx%d at up to %d fps", width, height, fps);
            return true;
        }

        void stop(EGLDisplay display) {
            if (surface != EGL_NO_SURFACE && display != EGL_NO_DISPLAY)
                eglDestroySurface(display, surface);
            surface = EGL_NO_SURFACE;
            if (window) ANativeWindow_release(window);
            window = nullptr;
        }

        // Call with the screen's surface current, after the picture is drawn and before the touch controls are. (srcX, srcY, srcW, srcH) is where the
        // picture is on the screen's surface, in pixels from its bottom left corner.
        void capture(EGLDisplay display, EGLSurface shown, EGLContext context, int srcX, int srcY, int srcW, int srcH) {
            if (surface == EGL_NO_SURFACE || srcW <= 0 || srcH <= 0 || width <= 0 || height <= 0)
                return;
            auto now = std::chrono::steady_clock::now();
            if (now + slack < next)
                return;                                     // not yet: the screen may run faster than the video
            next += step;
            if (next < now)
                next = now + step;                          // fell behind (a stall): carry on from now, do not catch up in a burst

            // the picture is fitted into the video's frame with its own proportions; any room left over is black
            const double scale = std::min((double) width / srcW, (double) height / srcH);
            const int dstW = std::max(1, (int) (srcW * scale + 0.5));
            const int dstH = std::max(1, (int) (srcH * scale + 0.5));
            const int dstX = (width - dstW) / 2;
            const int dstY = (height - dstH) / 2;

            const bool scissor = glIsEnabled(GL_SCISSOR_TEST) == GL_TRUE;
            if (eglMakeCurrent(display, surface, shown, context) != EGL_TRUE) {
                __android_log_print(ANDROID_LOG_WARN, "Recorder", "could not draw into the encoder surface (EGL error 0x%x); recording stops", eglGetError());
                eglMakeCurrent(display, shown, shown, context);
                stop(display);
                return;
            }
            if (!swapIntervalSet) {
                eglSwapInterval(display, 0);                // never wait for a display refresh on the encoder's surface
                swapIntervalSet = true;
            }
            glDisable(GL_SCISSOR_TEST);
            if (dstW != width || dstH != height) {
                glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
                glClear(GL_COLOR_BUFFER_BIT);
                glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
            }
            // read: the screen's surface (the default framebuffer), draw: the encoder's
            blit(srcX, srcY, srcX + srcW, srcY + srcH, dstX, dstY, dstX + dstW, dstY + dstH, GL_COLOR_BUFFER_BIT, GL_LINEAR);
            presentationTime(display, surface, (EGLnsecsANDROID) std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count());
            eglSwapBuffers(display, surface);

            eglMakeCurrent(display, shown, shown, context);
            if (scissor) glEnable(GL_SCISSOR_TEST);
        }

    private:
        typedef void (*BlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
        EGLSurface surface = EGL_NO_SURFACE;
        ANativeWindow *window = nullptr;
        BlitFramebuffer blit = nullptr;
        PFNEGLPRESENTATIONTIMEANDROIDPROC presentationTime = nullptr;
        EGLint width = 0, height = 0;
        std::chrono::nanoseconds step{33333333};
        std::chrono::nanoseconds slack{4000000};
        std::chrono::steady_clock::time_point next;
        bool swapIntervalSet = false;
};
