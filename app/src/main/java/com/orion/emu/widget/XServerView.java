package com.orion.emu.widget;

import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Choreographer;
import androidx.appcompat.app.AppCompatActivity;
import androidx.core.app.ActivityCompat;
import com.orion.emu.R;
import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import com.orion.emu.math.Mathf;
import com.orion.emu.math.XForm;
import com.orion.emu.renderer.GPUImage;
import com.orion.emu.renderer.ViewTransformation;
import com.orion.emu.xserver.Bitmask;
import com.orion.emu.xserver.Cursor;
import com.orion.emu.xserver.CursorManager;
import com.orion.emu.xserver.Drawable;
import com.orion.emu.xserver.InputDeviceManager;
import com.orion.emu.xserver.Pointer;
import com.orion.emu.xserver.Property;
import com.orion.emu.xserver.Window;
import com.orion.emu.xserver.WindowAttributes;
import com.orion.emu.xserver.WindowManager;
import com.orion.emu.xserver.XLock;
import com.orion.emu.xserver.XServer;
import dalvik.annotation.optimization.CriticalNative;
import dalvik.annotation.optimization.FastNative;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.concurrent.Executor;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;
import java.util.concurrent.locks.Condition;
import java.util.concurrent.locks.ReentrantLock;

public class XServerView extends SurfaceView implements SurfaceHolder.Callback, WindowManager.OnWindowModificationListener, Pointer.OnPointerMotionListener, CursorManager.OnCursorModificationListener {
    static final String RENDERER_LOG_STRING = "Renderer";
    private XServer xServer;
    private Context context;
    private int surfaceWidth;
    private int surfaceHeight;
    private boolean fullscreen = false;
    private String unviewableWMClass = null;
    private boolean screenOffsetYRelativeToCursor = false;
    private boolean toggleFullscreen = false;
    private boolean magnifierEnabled = true;
    private boolean viewportNeedsUpdate = true;
    private float magnifierZoom = 1.0f;
    private boolean cursorVisible = true;
    
    public XServerView(Context context, XServer xserver) {
        super(context);
        this.xServer = xserver;
        this.context = context;
        getHolder().addCallback(this);
        xServer.windowManager.addOnWindowModificationListener(this);
        xServer.pointer.addOnPointerMotionListener(this);
        xServer.cursorManager.addOnCursorModificationListener(this);
        nativeInit(this.context, xServer);
    }
    
    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        nativeCreateSurface(getHolder().getSurface());
    }
    
    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        nativeDestroySurface();
    }
    
    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        nativeChangeSurface(width, height);
    }
    
    public void onDestroy() {
        nativeStop();
    }
    
    public void onPause() {
        nativePause();
    }
    
    public void onResume() {
        nativeResume();
    }
    
    public void toggleFullscreen() {
        toggleFullscreen = true;
        // the touch mapping asks which of the two views is up
        fullscreen = !fullscreen;
        nativeToggleFullscreen();
    }

    /** Shows only this part of the screen, filling the view with it; 0 x 0 shows all of it. */
    public void setScreenArea(int x, int y, int width, int height) {
        nativeSetScreenArea(x, y, width, height);
    }
    
    public void setCursorVisible(boolean cursorVisible) {
        this.cursorVisible = cursorVisible;
        nativeSetCursorVisible(cursorVisible);
    }

    public void setScreenOffsetYRelativeToCursor(boolean screenOffsetYRelativeToCursor) {
        this.screenOffsetYRelativeToCursor = screenOffsetYRelativeToCursor;
        nativeSetScreenOffsetYRelativeToCursor(screenOffsetYRelativeToCursor);
    }

    public boolean isFullscreen() {
        return fullscreen;
    }

    public float getMagnifierZoom() {
        return magnifierZoom;
    }

    public void setMagnifierZoom(float magnifierZoom) {
        this.magnifierZoom = magnifierZoom;
        nativeSetMagnifierZoom(magnifierZoom);
    }

    public void setUnviewableWMClass(String unviewableWMName) {
        this.unviewableWMClass = unviewableWMName;
        nativeSetUnviewableWMClass(this.unviewableWMClass);
    }
    
    @Override
    public void onCreateWindow(Window window, Window parent) {
        nativeCreateWindow(window, parent.id);      
    }
    
    @Override
    public void onDestroyWindow(Window window) {
        nativeDestroyWindow(window.id);
    }

    @Override
    public void onMapWindow(Window window) {
        if (unviewableWMClass != null) {
            String wmClass = window.getClassName();
            if (wmClass.contains(unviewableWMClass)) {
                if (window.attributes.isEnabled()) {
                    window.disableAllDescendants();
                }    
            }
        }
        
        nativeMapWindow(window.id);
    }

    @Override
    public void onUnmapWindow(Window window) {
        nativeUnmapWindow(window.id);
    }

    @Override
    public void onChangeWindowZOrder(Window.StackMode stackMode, Window window, Window sibling) {
        nativeChangeWindowZOrder(stackMode == Window.StackMode.ABOVE ? 1 : 0, window.id, (sibling != null) ? sibling.id : -1);
    }
    
    @Override
    public void onUpdateWindowContent(Window window) {
        nativeUpdateWindowContent(window.id);
    }
    
    @Override 
    public void onUpdateWindowContentDirect(Window window, Drawable drawable) {
        nativeUpdateDirectContent(window.id, drawable.id);
    }

    @Override
    public void onUpdateWindowGeometry(final Window window, boolean resized) {
        nativeUpdateWindowGeometry(window.id, window.getWidth(), window.getHeight(), window.getX(), window.getY(), resized, window);
    }

    @Override
    public void onUpdateWindowAttributes(Window window, Bitmask mask) {
        if (mask.isSet(WindowAttributes.FLAG_CURSOR)) {
            Cursor cursor = window.attributes.getCursor();
            if (cursor != null)
                nativeBindCursor(window.id, cursor.id, cursor.isVisible());
        }    
    }
    
    @Override
    public void onModifyWindowProperty(Window window, Property property) {
        if (property.nameAsString().equals("WM_CLASS"))
            nativeSetWindowClassName(window.id, property.toString());
    }
    
    @Override
    public void onReparentWindow(Window window, Window newParent, short x, short y) {
        nativeReparentWindow(window.id, newParent.id, x, y);
    }
    
    @Override
    public void onPointerMove(short x, short y) {
        nativePointerMove(x, y);
    }
    
    @Override
    public void onCreateCursor(Cursor cursor) {
        nativeCreateCursor(cursor);
    }
    
    @Override
    public void onFreeCursor(Cursor cursor) {
        nativeFreeCursor(cursor.id);
    }
    
    static {
        System.loadLibrary("orion");
    }
    
    @FastNative
    public native void nativeCreateSurface(Surface surface);
    @FastNative
    public native void nativeDestroySurface();
    @FastNative
    public native void nativeInit(Context context, XServer xserver);
    @FastNative
    public native void nativeChangeSurface(int width, int height);
    @FastNative
    public native void nativeCreateWindow(Window window, int parentId);
    @FastNative
    public native void nativeDestroyWindow(int id);
    @FastNative
    public native void nativeCreateCursor(Cursor cursor);
    @FastNative
    public native void nativeFreeCursor(int id);
    @FastNative
    public native void nativeBindCursor(int windowId, int cursorId, boolean visible);
    @FastNative
    public native void nativeMapWindow(int id);
    @FastNative
    public native void nativeUnmapWindow(int id);
    @FastNative
    public native void nativeChangeWindowZOrder(int stackMode, int id, int siblingId);
    @FastNative
    public native void nativeUpdateWindowGeometry(int id, int width, int height, int x, int y, boolean resized, Window window);
    public native static void nativePointerMove(int x, int y);
    @FastNative
    /** What drew the last frame's windows: 0 plain, 1 upscaled, 2 sharpened, in the low byte; the scale in hundredths above it. */
    public native int nativeFilterState();
    public native void nativeToggleFullscreen();

    @FastNative
    public native void nativeSetCursorVisible(boolean visible);
    @FastNative
    public native void nativeSetScreenOffsetYRelativeToCursor(boolean cond);
    @FastNative
    public native void nativeSetMagnifierZoom(float magnifierZoom);

    /** The bitmap the touch controls are drawn into (null: none); the renderer shows it over the picture. */
    public native void nativeSetControlsBitmap(android.graphics.Bitmap bitmap);
    /** The rows [top, bottom) of that bitmap changed. */
    public native void nativeUpdateControls(int[] tiles, int left, int top, int right, int bottom);
    @FastNative
    public native void nativeShowControls(boolean shown);
    @FastNative
    public native void nativeNudgeControls();

    /** A colour preset as the 20 numbers of ColorPresets.values; null shows the picture as it is. */
    public native void nativeSetColorGrade(float[] values);

    /** The screen's refresh rate in hertz now. */
    public native void nativeSetRefreshRate(float hertz);

    /** Frame generation. mode: 0 automatic, 1 fixed multiplier, 2 target frame rate; multiplier 2..4 (the most the automatic mode may use); target in frames a second. */
    public native void nativeSetFrameGenPaused(boolean paused);
    /** In-game recording (GameRecorder): the input surface of a video encoder; both wait for the render thread, so call them off the UI thread. */
    public native boolean nativeStartRecording(android.view.Surface surface, int fps);
    public native void nativeStopRecording();
    /** Recording: stops taking frames (true) or goes on (false). */
    public native void nativeSetRecordingPaused(boolean paused);
    /** Recording: a picture drawn over the video (the performance display) at x, y on the screen, RGBA rows from the top; null for none. */
    public native void nativeSetRecordingOverlay(java.nio.ByteBuffer pixels, int width, int height, int x, int y);
    /** A still of the game: RGBA rows from the top, size written to {width, height}; null when it failed. Waits for the render thread. */
    public native byte[] nativeScreenshot(int[] size);
    public native void nativeSetFrameGen(boolean enabled, int mode, int multiplier, int target, boolean quality, int cost, boolean force);
    /** {state (0 off, 1 on but not generating, 2 generating, 3 not available), frames shown per game frame, the game's frame rate, the frame rate shown, GPU ms per generated frame}. */
    public native float[] nativeFrameGenStats();
    /** A made-up game presenting at this many frames a second (0 stops it), for testing frame generation. Debug builds only. */
    public native void nativeSetTestSource(int fps, int pattern);
    public native void nativeSetTestLoad(int gpuLoad, int cpuThreads, int cpuPercent);
    /** Why frame generation is not available on this phone, when the state says so. */
    public native String nativeFrameGenReason();
    @FastNative
    public native void nativeSetScreenArea(int x, int y, int width, int height);
    @FastNative
    public native void nativeSetUnviewableWMClass(String unviewableWMName);
    @FastNative
    public native void nativeSetWindowClassName(int id, String className);
    @FastNative
    public native void nativeUpdatePointWindow(int id);
    public native static void nativeUpdateWindowContent(int id);
    @FastNative
    public native void nativeReparentWindow(int id, int parentId, short x, short y);
    @FastNative
    public native void nativePause();
    @FastNative
    public native void nativeResume();
    @FastNative
    public native void nativeStop();
    @FastNative
    public native void nativeAddDirectContent(int windowId, Drawable drawable, boolean rgbaHoldsBgr);
    public native static void nativeUpdateDirectContent(int windowId, int drawableId);
    @FastNative
    public native void nativeRemoveDirectContent(int windowId, int pixmapId);
    @FastNative
    public native void nativeSetCompositeRedirected(int windowId, boolean redirected);
    public native static void nativeCompositeRedirect(int srcDrawableId, int dstDrawableId, short dstX, short dstY);
}