package dev.lgpe.port;

import android.app.Activity;
import android.content.Context;
import android.content.SharedPreferences;
import android.os.SystemClock;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.util.Log;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.ScaleGestureDetector;
import android.view.View;
import android.view.ViewGroup;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

/**
 * On-screen controls: the left stick, A B X Y, Plus and Minus, and a d-pad the player can add (off by default). No right
 * stick, shoulders or triggers: the game is played without them.
 *
 * Each group (stick, d-pad, face buttons, Plus, Minus) is its own small view, a sibling of SDL's layout in the activity's
 * content frame. Android splits multi-touch between siblings, so a finger on a control is that view's alone (SDL never
 * sees it: it can't become a touch-screen tap or turn the Poké Ball aim), while a finger anywhere else still reaches the
 * game's touch screen, even with the stick held. A touch that lands on a group's empty corner is declined and falls
 * through to the game too.
 *
 * The state goes to the runtime as one word (runtime/hle/input.c nativeSetState: Switch button bits and the stick), sent
 * only when it changes. The runtime drops it while the sidebar or a name entry has the controls.
 *
 * Shown when switched on, except while a real controller is in use (hidden at its first button or stick push, back at
 * the next touch on the screen). The switch defaults to off on handhelds with their own controller (builtInController).
 * After FADE_DELAY_MS without a touch on them they fade to nearly invisible; they still work faded, and a touch brings
 * them back at once. The sidebar (CeruleanSidebar) has the settings and the layout editor (drag to move, pinch to
 * resize one group). A group's drawn size = the global Size × its own pinch scale.
 *
 * With the d-pad switched off, it stands in for the stick, at the stick's place and size, while the game wants picks
 * rather than walking: a battle, a menu (the bag, the shop...), a Yes / No or list choice (the runtime says which:
 * runtime/hle/dpad_context.c, polled every POLL_MS). Only what is drawn changes; the saved layout stays the player's.
 */
final class TouchControls {
    private static native void nativeSetState(int buttons, int lx, int ly);
    private static native boolean nativeDpadWanted();  // runtime/hle/dpad_context.c

    // runtime/hle/input.c BTN_* (Switch button bits)
    private static final int BTN_A = 1, BTN_B = 1 << 1, BTN_X = 1 << 2, BTN_Y = 1 << 3, BTN_PLUS = 1 << 10,
                             BTN_MINUS = 1 << 11, BTN_LEFT = 1 << 12, BTN_UP = 1 << 13, BTN_RIGHT = 1 << 14,
                             BTN_DOWN = 1 << 15;

    private static final int STICK = 0, DPAD = 1, FACE = 2, PLUS = 3, MINUS = 4, COUNT = 5;
    private static final String[] NAMES = {"stick", "dpad", "face", "plus", "minus"};
    // Default centres as shares of the screen (landscape): stick left, face buttons right, Plus / Minus top centre
    private static final float[] DEFAULT_X = {0.13f, 0.30f, 0.87f, 0.60f, 0.40f};
    private static final float[] DEFAULT_Y = {0.62f, 0.84f, 0.62f, 0.09f, 0.09f};

    static final int SIZE_MIN = 50, SIZE_MAX = 200, OPACITY_MIN = 20, OPACITY_MAX = 100, STEP = 10;
    private static final float GROUP_SCALE_MIN = 0.5f, GROUP_SCALE_MAX = 2.0f;  // one group's own size (pinch)
    private static final String[] LABELS = {"Stick", "D-pad", "Buttons", "Plus", "Minus"};
    private static final int SIZE_DEFAULT = 100, OPACITY_DEFAULT = 70;
    private static final long FADE_DELAY_MS = 4000, FADE_MS = 333, WAKE_MS = 120;
    private static final float IDLE_SHARE = 0.12f;  // faded alpha = opacity × this: nearly invisible

    // Handhelds whose built-in controller Android lists as external (seen on the Retroid Pocket 6 / Duo and the AYN
    // Thor): known by name. runtime/hle/input.c note_family names the same two for the button layout.
    private static final String[] BUILT_IN_NAMES = {"Retroid Pocket Controller", "Odin Controller"};

    private static final int FILL = 0x80202832, FILL_PRESSED = 0xF02A9DF4, STROKE = 0xE6FFFFFF;
    private static final int LABEL = 0xFFFFFFFF;

    private final Activity activity;
    private final SharedPreferences prefs;
    private final boolean builtIn;
    private final ViewGroup parent;
    private final ControlView[] views = new ControlView[COUNT];
    private final float[] centerX = new float[COUNT], centerY = new float[COUNT];
    private final float[] groupScale = new float[COUNT];  // each group's own size on top of sizePct
    private boolean enabled, dpad, fade;
    private int sizePct, opacityPct;
    private boolean controllerActive, sidebarOpen, editing;
    private FrameLayout editor;
    private int editorTarget = -1;      // the group being moved or resized in the editor
    private boolean editorPinching;     // a pinch began since the first finger went down
    private boolean nativeMissing;
    // The d-pad in the stick's place (above). Swapped only while the outgoing control isn't held (a stick held into a
    // wild Pokémon would otherwise stay pushed); back to the stick SWAP_BACK_MS after the runtime stops asking, so a
    // textbox between two choices doesn't flip it.
    private static final long POLL_MS = 150, SWAP_BACK_MS = 400;
    private boolean swapped, contextMissing;
    private long wantedAt;
    private final Runnable poll = this::pollContext;
    private int sentButtons, sentLx, sentLy;
    private final Runnable fadeOut = this::fadeOutNow;

    TouchControls(Activity activity) {
        this.activity = activity;
        prefs = activity.getSharedPreferences("touch_controls", Context.MODE_PRIVATE);
        builtIn = builtInController();
        parent = activity.findViewById(android.R.id.content);
        load();
        for (int i = 0; i < COUNT; i++) {
            views[i] = new ControlView(activity, i);
            views[i].setVisibility(View.GONE);
            activity.addContentView(views[i], new FrameLayout.LayoutParams(1, 1));
        }
        parent.addOnLayoutChangeListener((v, l, t, r, b, ol, ot, or, ob) -> {
            if (r - l != or - ol || b - t != ob - ot) placeAll();
        });
        resize();
        apply();
        pollContext();
        Log.i("lgpe", "touch controls: " + (enabled ? "on" : "off") + (builtIn ? " (built-in controller found)" : ""));
    }

    /** A handheld with its own controller: a gamepad Android calls internal, or one of the known built-in names. */
    private static boolean builtInController() {
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice d = InputDevice.getDevice(id);
            if (d == null || d.isVirtual()) continue;
            int s = d.getSources();
            boolean pad = (s & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                          || (s & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
            if (!pad) continue;
            if (!d.isExternal()) return true;
            for (String n : BUILT_IN_NAMES) if (n.equals(d.getName())) return true;
        }
        return false;
    }

    // ------------------------------------------------------------------ settings (the sidebar's)

    boolean builtIn() { return builtIn; }
    boolean enabled() { return enabled; }
    boolean dpad() { return dpad; }
    boolean fade() { return fade; }
    int sizePercent() { return sizePct; }
    int opacityPercent() { return opacityPct; }
    boolean editing() { return editing; }

    void setEnabled(boolean on) {
        enabled = on;
        prefs.edit().putBoolean("enabled", on).apply();
        apply();
        pollContext();
    }
    void setDpad(boolean on) {
        dpad = on;
        prefs.edit().putBoolean("dpad", on).apply();
        unswap();  // (switched on: the player's own d-pad; off: the next poll may swap again)
        apply();
    }
    void setFade(boolean on) { fade = on; prefs.edit().putBoolean("fade", on).apply(); wake(); }

    /** One step bigger (1) or smaller (-1); the new size as the sidebar shows it. */
    String stepSize(int dir) {
        sizePct = clamp(sizePct + dir * STEP, SIZE_MIN, SIZE_MAX);
        prefs.edit().putInt("size", sizePct).apply();
        resize();
        return sizePct + "%";
    }

    String stepOpacity(int dir) {
        opacityPct = clamp(opacityPct + dir * STEP, OPACITY_MIN, OPACITY_MAX);
        prefs.edit().putInt("opacity", opacityPct).apply();
        wake();
        return opacityPct + "%";
    }

    /** Default places, sizes (global and each group's) and opacity (the switches stay as they are). */
    void resetLayout() {
        SharedPreferences.Editor e = prefs.edit().remove("size").remove("opacity");
        for (String n : NAMES) e.remove(n + "_x").remove(n + "_y").remove(n + "_scale");
        e.apply();
        load();
        resize();
        wake();
    }

    private void load() {
        enabled = prefs.contains("enabled") ? prefs.getBoolean("enabled", true) : !builtIn;
        dpad = prefs.getBoolean("dpad", false);
        fade = prefs.getBoolean("fade", true);
        sizePct = clamp(prefs.getInt("size", SIZE_DEFAULT), SIZE_MIN, SIZE_MAX);
        opacityPct = clamp(prefs.getInt("opacity", OPACITY_DEFAULT), OPACITY_MIN, OPACITY_MAX);
        for (int i = 0; i < COUNT; i++) {
            centerX[i] = clampShare(prefs.getFloat(NAMES[i] + "_x", DEFAULT_X[i]));
            centerY[i] = clampShare(prefs.getFloat(NAMES[i] + "_y", DEFAULT_Y[i]));
            groupScale[i] = clampScale(prefs.getFloat(NAMES[i] + "_scale", 1f));
        }
    }

    private static int clamp(int v, int lo, int hi) { return Math.max(lo, Math.min(hi, v)); }
    private static float clampShare(float v) { return Float.isNaN(v) ? 0.5f : Math.max(0f, Math.min(1f, v)); }
    private static float clampScale(float v) {
        return Float.isNaN(v) ? 1f : Math.max(GROUP_SCALE_MIN, Math.min(GROUP_SCALE_MAX, v));
    }

    // ------------------------------------------------------------------ what shows when (GameActivity's events)

    /** A button or stick of a real controller: the controls hide until the screen is touched again. */
    void controllerUsed() {
        if (controllerActive) return;
        controllerActive = true;
        apply();
    }

    /** A finger went down anywhere on the screen (before the views get it: a touch on a hidden stick takes it). */
    void screenTouched() {
        if (!controllerActive) return;
        controllerActive = false;
        apply();
    }

    /** The sidebar is open: the controls show as a preview of the settings (the sidebar takes every touch). */
    void setSidebarOpen(boolean open) {
        sidebarOpen = open;
        if (open) unswap();  // (the preview shows the player's own layout)
        apply();
    }

    /** Pause, lost focus: nothing stays held. */
    void release() {
        for (ControlView v : views) v.reset();
        send();
    }

    private void apply() {
        boolean show = enabled && (editing || sidebarOpen || !controllerActive);
        for (int i = 0; i < COUNT; i++) {
            boolean on = i == DPAD ? dpad || swapped : i != STICK || !swapped;
            views[i].setVisibility(show && on ? View.VISIBLE : View.GONE);
        }
        if (!show || editing || sidebarOpen) release();
        wake();
    }

    /** Full opacity now; the fade starts again from here. */
    private void wake() {
        parent.removeCallbacks(fadeOut);
        float a = opacityPct / 100f;
        for (ControlView v : views) v.animate().alpha(a).setDuration(WAKE_MS).start();
        if (fade && !editing && !sidebarOpen) parent.postDelayed(fadeOut, FADE_DELAY_MS);
    }

    private void fadeOutNow() {
        for (ControlView v : views) if (v.pressed()) { parent.postDelayed(fadeOut, FADE_DELAY_MS); return; }
        float a = opacityPct / 100f * IDLE_SHARE;
        for (ControlView v : views) v.animate().alpha(a).setDuration(FADE_MS).start();
    }

    /** Asks the runtime whether the game wants the d-pad now, and swaps it in or out (see swapped). */
    private void pollContext() {
        parent.removeCallbacks(poll);
        if (!enabled || contextMissing) return;
        boolean want;
        try {
            want = nativeDpadWanted();
        } catch (UnsatisfiedLinkError e) {  // (a runtime library without it: the stick stays)
            contextMissing = true;
            return;
        }
        long now = SystemClock.uptimeMillis();
        if (want) wantedAt = now;
        boolean target = !dpad && !editing && !sidebarOpen && (want || (swapped && now - wantedAt < SWAP_BACK_MS));
        if (target != swapped && !views[target ? STICK : DPAD].pressed()) setSwapped(target);
        parent.postDelayed(poll, POLL_MS);
    }

    private void setSwapped(boolean on) {
        swapped = on;
        views[on ? STICK : DPAD].reset();
        send();
        resize();
        apply();
    }

    private void unswap() {
        if (swapped) setSwapped(false);
    }

    /** Whose place and size a view takes: the d-pad standing in for the stick takes the stick's. */
    private int slot(int i) { return swapped && i == DPAD ? STICK : i; }

    /** The views' state to the runtime, when it changed. */
    private void send() {
        int b = 0, lx = 0, ly = 0;
        for (ControlView v : views) {
            b |= v.buttons;
            if (v.type == STICK) { lx = v.stickX; ly = v.stickY; }
        }
        if (b == sentButtons && lx == sentLx && ly == sentLy) return;
        sentButtons = b;
        sentLx = lx;
        sentLy = ly;
        if (nativeMissing) return;
        try {
            nativeSetState(b, lx, ly);
        } catch (UnsatisfiedLinkError e) {  // (a runtime library without them: the controls do nothing)
            nativeMissing = true;
        }
    }

    // ------------------------------------------------------------------ layout

    private float dp(float v) {
        return TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, activity.getResources().getDisplayMetrics());
    }

    private void resize() {
        for (int i = 0; i < COUNT; i++) views[i].measureSize(sizePct / 100f * groupScale[slot(i)]);
        placeAll();
    }

    private void placeAll() {
        for (int i = 0; i < COUNT; i++) place(i);
    }

    /** The view at its centre, kept whole on the screen. */
    private void place(int i) {
        ControlView v = views[i];
        int w = parent.getWidth(), h = parent.getHeight();
        if (w <= 0 || h <= 0) return;
        float half = v.side / 2f;
        float x = Math.max(half, Math.min(w - half, centerX[slot(i)] * w));
        float y = Math.max(half, Math.min(h - half, centerY[slot(i)] * h));
        v.setTranslationX(x - half);
        v.setTranslationY(y - half);
    }

    // ------------------------------------------------------------------ layout editor

    /** Every control shown; drag one to move it, pinch one to resize it. Done (or Back) saves and leaves. */
    void startEditing() {
        if (editing) return;
        editing = true;
        unswap();  // (the editor moves the player's own layout)
        if (editor == null) buildEditor();
        editor.setVisibility(View.VISIBLE);
        editor.bringToFront();
        apply();
    }

    void stopEditing() {
        if (!editing) return;
        editing = false;
        editor.setVisibility(View.GONE);
        SharedPreferences.Editor e = prefs.edit();
        for (int i = 0; i < COUNT; i++)
            e.putFloat(NAMES[i] + "_x", centerX[i]).putFloat(NAMES[i] + "_y", centerY[i])
             .putFloat(NAMES[i] + "_scale", groupScale[i]);
        e.apply();
        apply();
    }

    private TextView editorHint;
    private static final String EDITOR_HINT = "Drag to move \u00b7 pinch to resize";

    private void buildEditor() {
        // Pinch: the group the first finger holds (the second finger may land anywhere), else the one under the
        // pinch's centre. Its own scale changes; the global Size stays. While pinching (and until every finger is up)
        // the drag is paused, so lifting one finger doesn't make the group jump to the other.
        ScaleGestureDetector pinch = new ScaleGestureDetector(activity, new ScaleGestureDetector.SimpleOnScaleGestureListener() {
            @Override public boolean onScaleBegin(ScaleGestureDetector d) {
                if (editorTarget < 0) editorTarget = pick(d.getFocusX(), d.getFocusY());
                if (editorTarget < 0) return false;
                editorPinching = true;
                views[editorTarget].setHighlight(true);
                return true;
            }

            @Override public boolean onScale(ScaleGestureDetector d) {
                int t = editorTarget;
                if (t < 0) return false;
                float s = clampScale(groupScale[t] * d.getScaleFactor());
                if (s != groupScale[t]) {
                    groupScale[t] = s;
                    views[t].measureSize(sizePct / 100f * s);
                    place(t);
                }
                editorHint.setText(LABELS[t] + "  " + Math.round(s * 100) + "%");
                return true;
            }
        });
        pinch.setQuickScaleEnabled(false);  // (a double-tap-and-drag would resize while meaning to move)
        editor = new FrameLayout(activity) {
            private float offX, offY;

            @Override public boolean onTouchEvent(MotionEvent e) {
                pinch.onTouchEvent(e);
                switch (e.getActionMasked()) {
                    case MotionEvent.ACTION_DOWN:
                        editorPinching = false;
                        editorTarget = pick(e.getX(), e.getY());
                        if (editorTarget >= 0) {
                            ControlView v = views[editorTarget];
                            offX = e.getX() - (v.getTranslationX() + v.side / 2f);
                            offY = e.getY() - (v.getTranslationY() + v.side / 2f);
                            v.setHighlight(true);
                            editorHint.setText(LABELS[editorTarget] + "  " + Math.round(groupScale[editorTarget] * 100) + "%");
                        }
                        return true;
                    case MotionEvent.ACTION_MOVE: {
                        int t = editorTarget;
                        if (t >= 0 && !editorPinching && e.getPointerCount() == 1 && getWidth() > 0 && getHeight() > 0) {
                            float half = views[t].side / 2f;
                            float x = Math.max(half, Math.min(getWidth() - half, e.getX() - offX));
                            float y = Math.max(half, Math.min(getHeight() - half, e.getY() - offY));
                            centerX[t] = x / getWidth();
                            centerY[t] = y / getHeight();
                            place(t);
                        }
                        return true;
                    }
                    case MotionEvent.ACTION_UP:
                    case MotionEvent.ACTION_CANCEL:
                        if (editorTarget >= 0) {
                            // (a pinch near an edge may have grown the group past it: keep the stored centre on screen)
                            ControlView v = views[editorTarget];
                            if (getWidth() > 0 && getHeight() > 0) {
                                centerX[editorTarget] = (v.getTranslationX() + v.side / 2f) / getWidth();
                                centerY[editorTarget] = (v.getTranslationY() + v.side / 2f) / getHeight();
                            }
                            v.setHighlight(false);
                        }
                        editorTarget = -1;
                        editorPinching = false;
                        editorHint.setText(EDITOR_HINT);
                        return true;
                    default:
                        return true;
                }
            }
        };
        editor.setBackgroundColor(0x59000000);
        editor.setClickable(true);  // (every touch is the editor's: the game gets none while editing)

        LinearLayout bar = new LinearLayout(activity);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setGravity(Gravity.CENTER_VERTICAL);
        int p = Math.round(dp(14));
        bar.setPadding(p + p / 2, p, p, p);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(0xF20E1824);  // (the sidebar's panel)
        bg.setCornerRadius(dp(18));
        bar.setBackground(bg);
        bar.setElevation(dp(8));
        editorHint = label(EDITOR_HINT, 15, 0xFFF2F6FA);
        editorHint.setMinWidth(Math.round(dp(230)));  // (the bar keeps its width while the hint shows a size)
        bar.addView(editorHint);
        bar.addView(barButton("Reset", 0xFF93A8BC, v -> {
            resetLayout();  // (forgets the saved places and sizes too: Done then saves the defaults)
        }));
        bar.addView(barButton("Done", 0xFF2A9DF4, v -> stopEditing()));
        editor.addView(bar, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT,
                                                         ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.CENTER));
        editor.setVisibility(View.GONE);
        activity.addContentView(editor, new ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                                                                   ViewGroup.LayoutParams.MATCH_PARENT));
    }

    /** The topmost shown control under the point (editor coordinates = the views' parent's). */
    private int pick(float x, float y) {
        for (int i = COUNT - 1; i >= 0; i--) {
            ControlView v = views[i];
            if (v.getVisibility() != View.VISIBLE) continue;
            float l = v.getTranslationX(), t = v.getTranslationY();
            if (x >= l && x < l + v.side && y >= t && y < t + v.side) return i;
        }
        return -1;
    }

    private TextView label(String s, float sp, int color) {
        TextView t = new TextView(activity);
        t.setText(s);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        t.setTextColor(color);
        t.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        return t;
    }

    private TextView barButton(String s, int color, View.OnClickListener click) {
        TextView t = label(s, 15, color);
        int p = Math.round(dp(10));
        t.setPadding(p * 2, p, p, p);
        t.setOnClickListener(click);
        return t;
    }

    // ------------------------------------------------------------------ one group

    private final class ControlView extends View {
        final int type;
        int side;           // the view's width and height, px
        float unit;         // the group's main radius, px (stick base, d-pad arm, face button offset, Plus / Minus)
        float buttonR;      // face buttons' radius
        int buttons;        // Switch bits held now
        int stickX, stickY; // ±32767, y up
        private int stickPointer = -1;
        private float knobX, knobY;  // the knob's offset from the centre, px
        private boolean highlight;   // being dragged in the editor
        private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG), stroke = new Paint(Paint.ANTI_ALIAS_FLAG),
                            text = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Path cross = new Path(), arrow = new Path();

        ControlView(Context c, int type) {
            super(c);
            this.type = type;
            stroke.setStyle(Paint.Style.STROKE);
            stroke.setColor(STROKE);
            text.setColor(LABEL);
            text.setTextAlign(Paint.Align.CENTER);
            text.setTypeface(Typeface.create("sans-serif-medium", Typeface.BOLD));
            setFocusable(false);
        }

        boolean pressed() { return buttons != 0 || stickPointer >= 0; }

        void setHighlight(boolean on) { highlight = on; invalidate(); }

        void measureSize(float scale) {
            switch (type) {
                case STICK: unit = dp(60) * scale; side = Math.round(unit * 2.9f); break;
                case DPAD: unit = dp(56) * scale; side = Math.round(unit * 2.1f); break;
                case FACE: unit = dp(46) * scale; buttonR = dp(27) * scale; side = Math.round((unit + buttonR) * 2 + dp(4)); break;
                default: unit = dp(19) * scale; side = Math.round(unit * 2.8f); break;
            }
            stroke.setStrokeWidth(Math.max(1f, dp(2) * Math.min(1f, scale)));
            text.setTextSize(type == FACE ? buttonR * 0.95f : unit);
            ViewGroup.LayoutParams lp = getLayoutParams();
            if (lp != null && (lp.width != side || lp.height != side)) {
                lp.width = side;
                lp.height = side;
                setLayoutParams(lp);
            }
            if (type == DPAD) buildCross();
            invalidate();
        }

        private void buildCross() {
            float c = side / 2f, r = unit, w = unit * 0.66f, rr = w * 0.22f;
            Path h = new Path(), v = new Path();
            h.addRoundRect(new RectF(c - r, c - w / 2, c + r, c + w / 2), rr, rr, Path.Direction.CW);
            v.addRoundRect(new RectF(c - w / 2, c - r, c + w / 2, c + r), rr, rr, Path.Direction.CW);
            cross.reset();
            cross.op(h, v, Path.Op.UNION);
        }

        void reset() {
            buttons = 0;
            stickX = stickY = 0;
            stickPointer = -1;
            knobX = knobY = 0;
            invalidate();
        }

        // -------------------------------------------------------------- touch

        /** A first finger here counts only on the control itself (else it falls through to the game). */
        private boolean hit(float x, float y) {
            float dx = x - side / 2f, dy = y - side / 2f, d = (float) Math.hypot(dx, dy);
            switch (type) {
                case STICK: return d <= unit * 1.35f;
                case DPAD: return d <= unit * 1.05f;
                case FACE: return faceButtons(x, y) != 0;
                default: return d <= unit * 1.4f;
            }
        }

        @Override public boolean onTouchEvent(MotionEvent e) {
            if (editing) return false;  // (the editor's touches; it sits above anyway)
            int am = e.getActionMasked();
            if (am == MotionEvent.ACTION_DOWN && !hit(e.getX(), e.getY())) return false;
            int before = buttons, sx = stickX, sy = stickY;
            boolean held = pressed();
            if (am == MotionEvent.ACTION_CANCEL) {
                reset();
            } else if (type == STICK) {
                trackStick(e, am);
            } else {
                int up = am == MotionEvent.ACTION_UP || am == MotionEvent.ACTION_POINTER_UP ? e.getActionIndex() : -1;
                int b = 0;
                for (int i = 0; i < e.getPointerCount(); i++) if (i != up) b |= buttonsAt(e.getX(i), e.getY(i));
                buttons = b;
            }
            // (and again on the release: the fade counts from the last touch, not from a long hold's start)
            if (am == MotionEvent.ACTION_DOWN || am == MotionEvent.ACTION_POINTER_DOWN || (held && !pressed())) wake();
            if (buttons != before || stickX != sx || stickY != sy) {
                if (buttons != before && buttons != 0) performHapticFeedback(android.view.HapticFeedbackConstants.VIRTUAL_KEY);
                invalidate();
                send();
            }
            return true;
        }

        /** The finger that came down first drives the stick; full tilt at the base's edge. */
        private void trackStick(MotionEvent e, int am) {
            if (am == MotionEvent.ACTION_DOWN) stickPointer = e.getPointerId(0);
            int i = stickPointer >= 0 ? e.findPointerIndex(stickPointer) : -1;
            boolean lifted = (am == MotionEvent.ACTION_UP || am == MotionEvent.ACTION_POINTER_UP) && i == e.getActionIndex();
            if (i < 0 || lifted) {
                stickPointer = -1;
                knobX = knobY = 0;
                stickX = stickY = 0;
                return;
            }
            float dx = e.getX(i) - side / 2f, dy = e.getY(i) - side / 2f, d = (float) Math.hypot(dx, dy);
            if (d > unit) { dx *= unit / d; dy *= unit / d; }
            knobX = dx;
            knobY = dy;
            stickX = Math.round(dx / unit * 32767);
            stickY = Math.round(-dy / unit * 32767);
        }

        private int buttonsAt(float x, float y) {
            float dx = x - side / 2f, dy = y - side / 2f, d = (float) Math.hypot(dx, dy);
            switch (type) {
                case DPAD: {  // eight ways: an axis counts once the finger is past 22.5° from the other one
                    if (d < unit * 0.18f) return 0;
                    float k = d * 0.3827f;
                    int b = 0;
                    if (dx > k) b |= BTN_RIGHT;
                    if (dx < -k) b |= BTN_LEFT;
                    if (dy > k) b |= BTN_DOWN;
                    if (dy < -k) b |= BTN_UP;
                    return b;
                }
                case FACE: return faceButtons(x, y);
                case PLUS: return d <= unit * 1.4f ? BTN_PLUS : 0;
                case MINUS: return d <= unit * 1.4f ? BTN_MINUS : 0;
                default: return 0;
            }
        }

        /** Nintendo's places: X top, A right, B bottom, Y left. A finger between two presses both. */
        private int faceButtons(float x, float y) {
            float c = side / 2f, reach = buttonR * 1.3f;
            int b = 0;
            if (Math.hypot(x - c, y - (c - unit)) <= reach) b |= BTN_X;
            if (Math.hypot(x - (c + unit), y - c) <= reach) b |= BTN_A;
            if (Math.hypot(x - c, y - (c + unit)) <= reach) b |= BTN_B;
            if (Math.hypot(x - (c - unit), y - c) <= reach) b |= BTN_Y;
            return b;
        }

        // -------------------------------------------------------------- drawing

        @Override protected void onDraw(Canvas canvas) {
            float c = side / 2f;
            stroke.setColor(highlight ? 0xFF2A9DF4 : STROKE);
            switch (type) {
                case STICK:
                    circle(canvas, c, c, unit, false);
                    circle(canvas, c + knobX, c + knobY, unit * 0.45f, stickPointer >= 0);
                    break;
                case DPAD:
                    fill.setColor(FILL);
                    canvas.drawPath(cross, fill);
                    canvas.drawPath(cross, stroke);
                    dpadArm(canvas, c, BTN_UP, 0, -1);
                    dpadArm(canvas, c, BTN_DOWN, 0, 1);
                    dpadArm(canvas, c, BTN_LEFT, -1, 0);
                    dpadArm(canvas, c, BTN_RIGHT, 1, 0);
                    break;
                case FACE:
                    faceButton(canvas, c, c - unit, "X", BTN_X);
                    faceButton(canvas, c + unit, c, "A", BTN_A);
                    faceButton(canvas, c, c + unit, "B", BTN_B);
                    faceButton(canvas, c - unit, c, "Y", BTN_Y);
                    break;
                default: {
                    circle(canvas, c, c, unit, buttons != 0);
                    float a = unit * 0.45f;
                    Paint p = stroke;
                    float w = p.getStrokeWidth();
                    p.setStrokeWidth(Math.max(w, unit * 0.14f));
                    p.setColor(LABEL);
                    canvas.drawLine(c - a, c, c + a, c, p);
                    if (type == PLUS) canvas.drawLine(c, c - a, c, c + a, p);
                    p.setStrokeWidth(w);
                    break;
                }
            }
        }

        private void circle(Canvas canvas, float x, float y, float r, boolean on) {
            fill.setColor(on ? FILL_PRESSED : FILL);
            canvas.drawCircle(x, y, r, fill);
            canvas.drawCircle(x, y, r, stroke);
        }

        private void faceButton(Canvas canvas, float x, float y, String s, int bit) {
            circle(canvas, x, y, buttonR, (buttons & bit) != 0);
            canvas.drawText(s, x, y - (text.descent() + text.ascent()) / 2, text);
        }

        /** An arm's arrow, and the arm lit while held. */
        private void dpadArm(Canvas canvas, float c, int bit, int dx, int dy) {
            float w = unit * 0.66f, r = unit;
            if ((buttons & bit) != 0) {
                fill.setColor(FILL_PRESSED);
                float in = w * 0.5f;
                RectF arm = dx != 0 ? new RectF(Math.min(c + dx * in, c + dx * r), c - w / 2, Math.max(c + dx * in, c + dx * r), c + w / 2)
                                    : new RectF(c - w / 2, Math.min(c + dy * in, c + dy * r), c + w / 2, Math.max(c + dy * in, c + dy * r));
                canvas.drawRoundRect(arm, w * 0.22f, w * 0.22f, fill);
            }
            float tip = r * 0.82f, base = r * 0.52f, half = w * 0.24f;
            arrow.reset();
            arrow.moveTo(c + dx * tip, c + dy * tip);
            arrow.lineTo(c + dx * base - dy * half, c + dy * base - dx * half);
            arrow.lineTo(c + dx * base + dy * half, c + dy * base + dx * half);
            arrow.close();
            fill.setColor(LABEL);
            canvas.drawPath(arrow, fill);
        }
    }

    /** A key from a real controller (not Back, not a keyboard's): GameActivity.dispatchKeyEvent. */
    static boolean fromController(KeyEvent e) {
        if (e.getKeyCode() == KeyEvent.KEYCODE_BACK) return false;
        InputDevice d = e.getDevice();
        if (d == null || d.isVirtual()) return false;
        int s = d.getSources();
        return (s & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
               || (s & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
    }

    /** A stick, hat or trigger pushed well past rest (a resting stick's jitter doesn't count). */
    static boolean fromController(MotionEvent e) {
        if ((e.getSource() & InputDevice.SOURCE_JOYSTICK) != InputDevice.SOURCE_JOYSTICK) return false;
        for (int a : CONTROLLER_AXES) if (Math.abs(e.getAxisValue(a)) > 0.5f) return true;
        return false;
    }

    private static final int[] CONTROLLER_AXES = {
        MotionEvent.AXIS_X, MotionEvent.AXIS_Y, MotionEvent.AXIS_Z, MotionEvent.AXIS_RZ, MotionEvent.AXIS_HAT_X,
        MotionEvent.AXIS_HAT_Y, MotionEvent.AXIS_LTRIGGER, MotionEvent.AXIS_RTRIGGER, MotionEvent.AXIS_GAS, MotionEvent.AXIS_BRAKE
    };
}
