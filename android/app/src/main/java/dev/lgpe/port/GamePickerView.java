package dev.lgpe.port;

import android.animation.ValueAnimator;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RadialGradient;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;

import java.util.List;

/**
 * The game picker shown at launch (after Twinleaf's, the BDSP port's): one slanted slice per game side by side across
 * the screen, each in its own colour with an emblem drawn here (original shapes, no artwork from the games: a bolt
 * badge for Pikachu, a star of petals for Eevee). Everything is sized from the view's size, so it fits any screen.
 *
 * Touch: tap a slice to select it, tap it again to start, hold it to set the game up (again). Controller: left / right
 * (d-pad, stick, L / R) choose, A starts (A or B: the controller layout is a setting of the game, unknown here), X or
 * Y sets the selected game up. "Licenses" in the top right corner, or Select, shows the licenses.
 */
final class GamePickerView extends View {
    interface Listener {
        void onChosen(Entry e);
        void onSetup(Entry e);  // set the game up from the player's files (again)
        void onLicenses();
    }

    static final int PIKACHU = 0, EEVEE = 1;

    static final class Entry {
        final String key, title;
        final int emblem, background;
        String subtitle;      // under the title (a mod that's on, or "Not installed")
        boolean installed;
        Entry(String key, String title, int emblem, int background) {
            this.key = key;
            this.title = title;
            this.emblem = emblem;
            this.background = background;
        }
    }

    private final List<Entry> games;
    private final Listener listener;
    private int sel;
    private float selAnim = 1f;  // 0..1: how far the highlight has grown on the selected slice
    private int prevSel = -1;
    private ValueAnimator anim;
    private boolean stickHeld, busy, longPressed;
    private final Runnable longPress = this::longPress;

    private void longPress() {
        if (busy || games.isEmpty()) return;
        longPressed = true;
        performHapticFeedback(android.view.HapticFeedbackConstants.LONG_PRESS);
        listener.onSetup(games.get(sel));
    }
    private String message;     // a line at the bottom (what's missing, "Preparing...")

    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG), dim = new Paint(Paint.ANTI_ALIAS_FLAG),
            edge = new Paint(Paint.ANTI_ALIAS_FLAG), text = new Paint(Paint.ANTI_ALIAS_FLAG),
            sub = new Paint(Paint.ANTI_ALIAS_FLAG), mark = new Paint(Paint.ANTI_ALIAS_FLAG),
            line = new Paint(Paint.ANTI_ALIAS_FLAG), pill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Path path = new Path(), shape = new Path();
    private final RectF rect = new RectF(), licenses = new RectF();  // (licenses: the corner label's touch area)

    GamePickerView(Context c, List<Entry> games, int initial, Listener l) {
        super(c);
        this.games = games;
        this.listener = l;
        this.sel = Math.max(0, Math.min(initial, games.size() - 1));
        dim.setColor(0x73000000);
        edge.setStyle(Paint.Style.STROKE);
        text.setColor(Color.WHITE);
        text.setTypeface(Typeface.create("sans-serif", Typeface.BOLD));
        text.setTextAlign(Paint.Align.CENTER);
        text.setShadowLayer(6f, 0f, 2f, 0x99000000);
        sub.setColor(0xE6FFFFFF);
        sub.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        sub.setTextAlign(Paint.Align.CENTER);
        sub.setShadowLayer(4f, 0f, 1f, 0x99000000);
        line.setStyle(Paint.Style.STROKE);
        line.setStrokeJoin(Paint.Join.ROUND);
        line.setStrokeCap(Paint.Cap.ROUND);
        setFocusable(true);
        setFocusableInTouchMode(true);
        setBackgroundColor(Color.BLACK);
    }

    void setMessage(String m) { message = m; invalidate(); }
    void setBusy(boolean b) { busy = b; invalidate(); }
    int selected() { return sel; }
    boolean busy() { return busy; }

    private void select(int i) {
        i = Math.max(0, Math.min(i, games.size() - 1));
        if (i == sel || busy) return;
        prevSel = sel;
        sel = i;
        message = null;
        if (anim != null) anim.cancel();
        anim = ValueAnimator.ofFloat(0f, 1f);
        anim.setDuration(160);
        anim.addUpdateListener(a -> { selAnim = (float) a.getAnimatedValue(); invalidate(); });
        anim.start();
    }

    private void choose() {
        if (!busy && !games.isEmpty()) listener.onChosen(games.get(sel));
    }

    /** The slant: how far a slice edge leans across the full height. */
    private float slant() { return getHeight() * 0.22f; }

    /** x of the boundary between slice k-1 and slice k at height y (k = 0 and k = n are past the screen's edges). */
    private float boundary(int k, float y) {
        int n = games.size();
        float w = getWidth();
        if (k <= 0) return -slant() - 2;
        if (k >= n) return w + slant() + 2;
        float t = 0.5f - y / getHeight();  // +0.5 at the top, -0.5 at the bottom: leans right going up
        return w * k / n + slant() * t;
    }

    private void slicePath(int i) {
        float h = getHeight();
        path.reset();
        path.moveTo(boundary(i, 0), 0);
        path.lineTo(boundary(i + 1, 0), 0);
        path.lineTo(boundary(i + 1, h), h);
        path.lineTo(boundary(i, h), h);
        path.close();
    }

    /** The slice's centre line at height y, kept inside the screen for the outer slices. */
    private float centreX(int i, float y) {
        int n = games.size();
        float sliceW = getWidth() / (float) n;
        float cx = (boundary(i, y) + boundary(i + 1, y)) / 2f;
        if (i == 0) cx = Math.max(cx, sliceW * 0.5f);
        if (i == n - 1) cx = Math.min(cx, getWidth() - sliceW * 0.5f);
        return cx;
    }

    @Override
    protected void onDraw(Canvas c) {
        int n = games.size();
        float w = getWidth(), h = getHeight();
        if (n == 0 || w <= 0 || h <= 0) return;
        float sliceW = w / n;
        float iconY = h * 0.40f;
        float iconBase = Math.min(sliceW * 0.62f, h * 0.46f);
        for (int i = 0; i < n; i++) {
            Entry e = games.get(i);
            slicePath(i);
            int bg = e.background;
            fill.setShader(new LinearGradient(0, 0, 0, h, lighten(bg, 0.12f), darken(bg, 0.30f), Shader.TileMode.CLAMP));
            c.drawPath(path, fill);
            fill.setShader(null);
            float grow = i == sel ? selAnim : i == prevSel ? 1f - selAnim : 0f;
            float cx = centreX(i, iconY);
            float size = iconBase * (0.92f + 0.10f * grow);
            c.save();
            c.clipPath(path);
            // a soft light behind the emblem
            fill.setShader(new RadialGradient(cx, iconY, size * 0.9f, 0x40FFFFFF, 0x00FFFFFF, Shader.TileMode.CLAMP));
            c.drawCircle(cx, iconY, size * 0.9f, fill);
            fill.setShader(null);
            if (e.emblem == PIKACHU) drawBolt(c, cx, iconY, size, e.installed);
            else drawStar(c, cx, iconY, size, e.installed);
            c.restore();
            // title (and subtitle) under the emblem, shrunk to fit the slice
            float ts = Math.min(h * 0.058f, sliceW * 0.085f);
            text.setTextSize(ts);
            float maxW = sliceW * 0.84f;
            float tw = text.measureText(e.title);
            if (tw > maxW) text.setTextSize(ts * maxW / tw);
            float ty = iconY + iconBase / 2f + h * 0.10f;
            c.drawText(e.title, centreX(i, ty), ty, text);
            if (e.subtitle != null) {
                sub.setTextSize(ts * 0.55f);
                float sw = sub.measureText(e.subtitle);
                if (sw > maxW) sub.setTextSize(ts * 0.55f * maxW / sw);
                float sy = ty + ts * 0.95f;
                c.drawText(e.subtitle, centreX(i, sy), sy, sub);
            }
            if (i != sel) {  // not selected: dimmed
                dim.setAlpha((int) (0x73 * (1f - grow)));
                c.drawPath(path, dim);
            }
        }
        // the dividing edges, then the selected slice's outline
        edge.setStrokeWidth(Math.max(2f, h * 0.006f));
        edge.setColor(0x59FFFFFF);
        for (int k = 1; k < n; k++) c.drawLine(boundary(k, 0), 0, boundary(k, h), h, edge);
        if (n > 1) {
            slicePath(sel);
            edge.setColor(Color.argb((int) (0xF2 * selAnim), 255, 255, 255));
            edge.setStrokeWidth(Math.max(3f, h * 0.012f));
            c.drawPath(path, edge);
        }
        // the licenses label, in the top right corner
        float ls = h * 0.032f, inset = h * 0.04f;
        sub.setTextSize(ls);
        float lw = sub.measureText("Licenses");
        licenses.set(w - lw - 2 * inset, 0, w, ls + 2 * inset);  // (wider than the text, for a finger)
        c.drawText("Licenses", licenses.centerX(), inset + ls, sub);
        // the message line, on a dark pill at the bottom
        String m = message;
        if (m != null && !m.isEmpty()) {
            float ph = h * 0.075f, pad = h * 0.04f;
            pill.setTextSize(ph * 0.36f);
            pill.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
            String[] lines = m.split("\n");
            float pw = 0;
            for (String s : lines) pw = Math.max(pw, pill.measureText(s));
            pw = Math.min(pw + ph, w - 2 * pad);
            float lh = ph * 0.5f, boxH = ph * 0.5f + lh * lines.length;
            rect.set((w - pw) / 2, h - pad - boxH, (w + pw) / 2, h - pad);
            pill.setColor(0xD9101418);
            c.drawRoundRect(rect, ph / 2, ph / 2, pill);
            pill.setColor(0xFFF2F6FA);
            pill.setTextAlign(Paint.Align.CENTER);
            float y0 = rect.top + ph * 0.25f + lh * 0.5f - (pill.descent() + pill.ascent()) / 2;
            for (int k = 0; k < lines.length; k++) c.drawText(lines[k], rect.centerX(), y0 + k * lh, pill);
        }
    }

    // ------------------------------------------------------------------ emblems (original shapes)

    /** A round badge with a slanted lightning bolt across it. */
    private void drawBolt(Canvas c, float cx, float cy, float size, boolean on) {
        float r = size * 0.42f;
        mark.setStyle(Paint.Style.FILL);
        mark.setShader(new LinearGradient(cx, cy - r, cx, cy + r, on ? 0xFFFFF3B0 : 0xFFE8E8E8, on ? 0xFFFFC21A : 0xFFB0B0B0,
                                          Shader.TileMode.CLAMP));
        c.drawCircle(cx, cy, r, mark);
        mark.setShader(null);
        line.setColor(0x33000000);
        line.setStrokeWidth(size * 0.025f);
        c.drawCircle(cx, cy, r * 0.86f, line);
        // the bolt: a zigzag of two parallelograms
        float u = r / 10f;
        shape.reset();
        shape.moveTo(cx + 2.6f * u, cy - 7.8f * u);
        shape.lineTo(cx - 4.4f * u, cy + 1.0f * u);
        shape.lineTo(cx - 0.2f * u, cy + 1.0f * u);
        shape.lineTo(cx - 2.6f * u, cy + 7.8f * u);
        shape.lineTo(cx + 4.6f * u, cy - 1.4f * u);
        shape.lineTo(cx + 0.4f * u, cy - 1.4f * u);
        shape.close();
        mark.setColor(on ? 0xFF3A2A12 : 0xFF555555);
        c.drawPath(shape, mark);
        line.setColor(on ? 0xFFFFFFFF : 0xFFDDDDDD);
        line.setStrokeWidth(size * 0.018f);
        c.drawPath(shape, line);
    }

    /** Eight rounded petals around a small ring: a star of possibilities. */
    private void drawStar(Canvas c, float cx, float cy, float size, boolean on) {
        float r = size * 0.44f;
        mark.setStyle(Paint.Style.FILL);
        int[] petals = on ? new int[] {0xFFFFF1D6, 0xFFE7B97A} : new int[] {0xFFEDEDED, 0xFFBDBDBD};
        for (int k = 0; k < 8; k++) {
            double a = Math.PI * 2 * k / 8 - Math.PI / 2;
            float dx = (float) Math.cos(a), dy = (float) Math.sin(a);
            float len = k % 2 == 0 ? 1f : 0.78f;  // (long and short petals in turn)
            float tipX = cx + dx * r * len, tipY = cy + dy * r * len;
            float baseX = cx + dx * r * 0.22f, baseY = cy + dy * r * 0.22f;
            float nx = -dy, ny = dx, wdt = r * (k % 2 == 0 ? 0.26f : 0.18f);
            float midX = cx + dx * r * 0.55f, midY = cy + dy * r * 0.55f;
            shape.reset();
            shape.moveTo(baseX, baseY);
            shape.quadTo(midX + nx * wdt * 1.6f, midY + ny * wdt * 1.6f, tipX, tipY);
            shape.quadTo(midX - nx * wdt * 1.6f, midY - ny * wdt * 1.6f, baseX, baseY);
            shape.close();
            mark.setShader(new LinearGradient(baseX, baseY, tipX, tipY, petals[0], petals[1], Shader.TileMode.CLAMP));
            c.drawPath(shape, mark);
        }
        mark.setShader(null);
        mark.setColor(on ? 0xFF5A3418 : 0xFF555555);
        c.drawCircle(cx, cy, r * 0.20f, mark);
        mark.setColor(on ? 0xFFFFF6E6 : 0xFFEEEEEE);
        c.drawCircle(cx, cy, r * 0.11f, mark);
    }

    private static int lighten(int c, float f) {
        return Color.rgb((int) (Color.red(c) + (255 - Color.red(c)) * f), (int) (Color.green(c) + (255 - Color.green(c)) * f),
                         (int) (Color.blue(c) + (255 - Color.blue(c)) * f));
    }

    private static int darken(int c, float f) {
        return Color.rgb((int) (Color.red(c) * (1 - f)), (int) (Color.green(c) * (1 - f)), (int) (Color.blue(c) * (1 - f)));
    }

    // ------------------------------------------------------------------ input

    private int sliceAt(float x, float y) {
        for (int i = 0; i < games.size(); i++) if (x >= boundary(i, y) && x < boundary(i + 1, y)) return i;
        return -1;
    }

    @Override
    public boolean onTouchEvent(MotionEvent ev) {
        if (ev.getActionMasked() == MotionEvent.ACTION_DOWN) downOnLicenses = licenses.contains(ev.getX(), ev.getY());
        if (downOnLicenses) {  // (the corner is not part of the slice under it)
            if (ev.getActionMasked() == MotionEvent.ACTION_UP && licenses.contains(ev.getX(), ev.getY()) && !busy)
                listener.onLicenses();
            return true;
        }
        int i = sliceAt(ev.getX(), ev.getY());
        if (ev.getActionMasked() == MotionEvent.ACTION_DOWN) {
            longPressed = false;
            if (i >= 0 && i != sel) { select(i); downOnSelected = false; }
            else downOnSelected = i == sel;
            if (i >= 0) postDelayed(longPress, android.view.ViewConfiguration.getLongPressTimeout() * 2L);
        } else if (ev.getActionMasked() == MotionEvent.ACTION_UP) {
            removeCallbacks(longPress);
            if (i >= 0 && i == sel && downOnSelected && !longPressed) choose();
        } else if (ev.getActionMasked() == MotionEvent.ACTION_CANCEL || (ev.getActionMasked() == MotionEvent.ACTION_MOVE && i != sel)) {
            removeCallbacks(longPress);
        }
        return true;
    }
    private boolean downOnSelected, downOnLicenses;

    /** Keys from the activity. True when used. */
    boolean key(KeyEvent e) {
        int k = e.getKeyCode();
        if (k == KeyEvent.KEYCODE_BACK) return false;  // (the system's: leaves the app)
        if (e.getAction() != KeyEvent.ACTION_DOWN) return true;
        switch (k) {
        case KeyEvent.KEYCODE_DPAD_LEFT: case KeyEvent.KEYCODE_BUTTON_L1: select(sel - 1); return true;
        case KeyEvent.KEYCODE_DPAD_RIGHT: case KeyEvent.KEYCODE_BUTTON_R1: select(sel + 1); return true;
        case KeyEvent.KEYCODE_BUTTON_A: case KeyEvent.KEYCODE_BUTTON_B: case KeyEvent.KEYCODE_DPAD_CENTER:
        case KeyEvent.KEYCODE_ENTER: case KeyEvent.KEYCODE_BUTTON_START: case KeyEvent.KEYCODE_SPACE:
            if (e.getRepeatCount() == 0) choose();
            return true;
        case KeyEvent.KEYCODE_BUTTON_X: case KeyEvent.KEYCODE_BUTTON_Y:
            if (e.getRepeatCount() == 0 && !busy && !games.isEmpty()) listener.onSetup(games.get(sel));
            return true;
        case KeyEvent.KEYCODE_BUTTON_SELECT:
            if (e.getRepeatCount() == 0 && !busy) listener.onLicenses();
            return true;
        default:
            return false;
        }
    }

    /** Stick and hat from the activity: one step per push. */
    boolean motion(MotionEvent ev) {
        if ((ev.getSource() & InputDevice.SOURCE_JOYSTICK) != InputDevice.SOURCE_JOYSTICK) return false;
        float x = ev.getAxisValue(MotionEvent.AXIS_X), hat = ev.getAxisValue(MotionEvent.AXIS_HAT_X);
        float v = Math.abs(hat) > 0.5f ? hat : x;
        if (Math.abs(v) < 0.35f) { stickHeld = false; return true; }
        if (!stickHeld && Math.abs(v) > 0.6f) {
            stickHeld = true;
            select(sel + (v > 0 ? 1 : -1));
        }
        return true;
    }
}
