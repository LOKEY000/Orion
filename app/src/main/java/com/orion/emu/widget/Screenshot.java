package com.orion.emu.widget;

import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.graphics.Bitmap;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.provider.MediaStore;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;

/** A still of the game as it is now, taken by the renderer before the touch buttons are drawn, saved as a PNG. */
public final class Screenshot {
    private static final String TAG = "Screenshot";

    private Screenshot() {
    }

    /** Waits for the render thread: call off the UI thread. @return false when no picture could be taken or saved. */
    public static boolean save(Context context, XServerView view) {
        try {
            int[] size = new int[2];
            byte[] pixels = view.nativeScreenshot(size);
            if (pixels == null || size[0] <= 0 || size[1] <= 0)
                return false;
            Bitmap bitmap = Bitmap.createBitmap(size[0], size[1], Bitmap.Config.ARGB_8888);
            bitmap.copyPixelsFromBuffer(ByteBuffer.wrap(pixels));
            String name = "Orion_" + new SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(new Date()) + ".png";
            Uri uri = null;
            File file = null;
            OutputStream out;
            ContentResolver resolver = context.getContentResolver();
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                ContentValues values = new ContentValues();
                values.put(MediaStore.Images.Media.DISPLAY_NAME, name);
                values.put(MediaStore.Images.Media.MIME_TYPE, "image/png");
                values.put(MediaStore.Images.Media.RELATIVE_PATH, Environment.DIRECTORY_PICTURES + "/Orion");
                values.put(MediaStore.Images.Media.IS_PENDING, 1);
                uri = resolver.insert(MediaStore.Images.Media.EXTERNAL_CONTENT_URI, values);
                if (uri == null)
                    return false;
                out = resolver.openOutputStream(uri);
            } else {
                File dir = context.getExternalFilesDir(Environment.DIRECTORY_PICTURES);
                if (dir == null)
                    return false;
                dir.mkdirs();
                file = new File(dir, name);
                out = new FileOutputStream(file);
            }
            boolean ok;
            try {
                ok = out != null && bitmap.compress(Bitmap.CompressFormat.PNG, 100, out);
            } finally {
                if (out != null)
                    out.close();
                bitmap.recycle();
            }
            if (uri != null) {
                if (ok) {
                    ContentValues values = new ContentValues();
                    values.put(MediaStore.Images.Media.IS_PENDING, 0);
                    resolver.update(uri, values, null, null);
                } else {
                    resolver.delete(uri, null, null);
                }
            } else if (!ok && file != null) {
                file.delete();
            }
            return ok;
        } catch (IOException | OutOfMemoryError e) {
            Log.w(TAG, "screenshot failed: " + e);
            return false;
        }
    }
}
