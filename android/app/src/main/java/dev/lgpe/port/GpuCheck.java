package dev.lgpe.port;

import android.content.Context;
import android.content.SharedPreferences;
import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLSurface;
import android.opengl.GLES20;
import android.os.Build;

/**
 * Whether the device has an Arm Mali GPU, which the game's renderer does not support: the picker and the setup screen
 * warn (and let the player go on). The GPU is asked through a throwaway OpenGL ES context (its GL_VENDOR "ARM" and
 * GL_RENDERER "Mali-..." are the same GPU Vulkan reports as vendor 0x13B5), once per system build (cached).
 *
 * debug.lgpe.mali_warning (adb shell setprop) overrides it: 1 always warns, 0 never does.
 */
final class GpuCheck {
    private GpuCheck() { }

    /** Blocking (an EGL context the first time): call it off the UI thread. */
    static boolean isMali(Context c) {
        String forced = property("debug.lgpe.mali_warning");
        if ("1".equals(forced)) return true;
        if ("0".equals(forced)) return false;
        SharedPreferences prefs = c.getSharedPreferences("gpu", Context.MODE_PRIVATE);
        String key = "mali:" + Build.FINGERPRINT;
        if (prefs.contains(key)) return prefs.getBoolean(key, false);
        String[] gpu = query();
        boolean mali = gpu != null && ("ARM".equalsIgnoreCase(gpu[0].trim()) || gpu[1].toLowerCase(java.util.Locale.ROOT).contains("mali"));
        android.util.Log.i("LGPE", "GPU: " + (gpu != null ? gpu[0] + " / " + gpu[1] : "unknown") + (mali ? " (Mali: not supported)" : ""));
        if (gpu != null) prefs.edit().putBoolean(key, mali).apply();
        return mali;
    }

    /** {GL_VENDOR, GL_RENDERER}, or null when no context could be made. */
    private static String[] query() {
        EGLDisplay d = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
        int[] v = new int[2];
        if (d == EGL14.EGL_NO_DISPLAY || !EGL14.eglInitialize(d, v, 0, v, 1)) return null;
        EGLContext ctx = EGL14.EGL_NO_CONTEXT;
        EGLSurface surface = EGL14.EGL_NO_SURFACE;
        try {
            EGLConfig[] configs = new EGLConfig[1];
            int[] n = new int[1];
            int[] attrs = {EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT, EGL14.EGL_SURFACE_TYPE, EGL14.EGL_PBUFFER_BIT,
                           EGL14.EGL_NONE};
            if (!EGL14.eglChooseConfig(d, attrs, 0, configs, 0, 1, n, 0) || n[0] < 1) return null;
            ctx = EGL14.eglCreateContext(d, configs[0], EGL14.EGL_NO_CONTEXT,
                                         new int[] {EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE}, 0);
            surface = EGL14.eglCreatePbufferSurface(d, configs[0], new int[] {EGL14.EGL_WIDTH, 1, EGL14.EGL_HEIGHT, 1, EGL14.EGL_NONE}, 0);
            if (ctx == EGL14.EGL_NO_CONTEXT || surface == EGL14.EGL_NO_SURFACE || !EGL14.eglMakeCurrent(d, surface, surface, ctx))
                return null;
            String vendor = GLES20.glGetString(GLES20.GL_VENDOR), renderer = GLES20.glGetString(GLES20.GL_RENDERER);
            return new String[] {vendor != null ? vendor : "", renderer != null ? renderer : ""};
        } finally {
            EGL14.eglMakeCurrent(d, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);
            if (surface != EGL14.EGL_NO_SURFACE) EGL14.eglDestroySurface(d, surface);
            if (ctx != EGL14.EGL_NO_CONTEXT) EGL14.eglDestroyContext(d, ctx);
            EGL14.eglTerminate(d);
        }
    }

    /** A system property (android.os.SystemProperties is not public API), "" when unknown. */
    static String property(String name) {
        try {
            Class<?> sp = Class.forName("android.os.SystemProperties");
            Object value = sp.getMethod("get", String.class).invoke(null, name);
            return value != null ? value.toString() : "";
        } catch (ReflectiveOperationException | RuntimeException e) {
            return "";
        }
    }
}
