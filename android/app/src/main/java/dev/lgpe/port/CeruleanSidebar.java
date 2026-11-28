package dev.lgpe.port;

import android.animation.Animator;
import android.animation.AnimatorListenerAdapter;
import android.app.Activity;
import android.content.res.ColorStateList;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.animation.DecelerateInterpolator;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.Switch;
import android.widget.TextView;

import java.util.ArrayList;
import java.util.List;

/**
 * Cerulean: the project's in-game sidebar, opened and closed with Back, sliding in from the left. Built from Android's
 * own views (no AndroidX, no extra libraries), created the first time it opens and composited by the system over the
 * game's surface, so the game's renderer does no work for it. While it is open the game's controls are held at rest by
 * the runtime (runtime/cerulean.c); the keys and sticks still reach SDL, so nothing is left pressed when it closes.
 *
 * Sections: Gameplay (the wild battle switches), Display (frame rate, Docked / Handheld profile, dynamic resolution),
 * Mods (the installed ROM hacks, the importer, the restart that applies them), a row that opens the touch controls'
 * own menu, the GPU driver and Help. Switching a mod on or off (or
 * importing one) first asks, in the panel: a data hack plays its own save file (runtime/services/fs.c), and the change
 * applies at the next boot.
 *
 * Navigation: touch, or the d-pad / left stick (up and down pick a row, left and right switch it off and on or pick
 * a side), the game's A button to switch or run, its B button or Back to close (from the touch controls' menu: back
 * to the main one).
 */
final class CeruleanSidebar {
    interface Host {
        int state();                       // runtime/cerulean.c CER_* bits
        void set(int which, boolean on);   // 0 wild battles, 1 catching, 2 60 fps, 3 handheld, 4 dynamic resolution, 5 fps counter, 6 Better Chaining
        void opened(boolean open);
        String resolution();               // the render resolution now ("1920 × 1080 (100%)")
        String mods();                     // the active mods, '|' between them
        void setMods(String list);
        void restart();                    // the game booted again in place (applies the mods)
        void pickMod();                    // the system's file picker; the result comes back to importFinished
        boolean pikachu();                 // the game being played is Let's Go Pikachu
        String gpuDriver();                // the GPU driver the next start uses (a folder of files/gpu_drivers, "" system)
        void setGpuDriver(String name);
        String gpuDriverActive();          // the one running: "<folder or empty>\n<the driver's own name and version>"
        void pickDriver();                 // the file picker for a driver .zip; the result comes back to driverImportFinished
        void restartProcess();             // the game process ends and starts again (applies the GPU driver)
        void saveLog();                    // the log to Download/lgpe_logs (LogExporter); the result comes to logSaved
        TouchControls touchControls();     // the on-screen controls (null: none in this activity)
    }

    // runtime/cerulean.c
    static final int CER_WILD = 1, CER_CATCH = 2, CER_AVAILABLE = 4, CER_BOOTED = 8, CER_CATCH_READY = 16,
                     CER_IN_BATTLE = 32, CER_XBOX = 64, CER_FPS60 = 128, CER_HANDHELD = 256, CER_DYNRES = 512,
                     CER_MODS_CHANGED = 1024, CER_FPS_FORCED = 2048, CER_MOD_SAVE = 4096,
                     CER_SHOW_FPS = 8192, CER_CHAIN = 16384, CER_CHAIN_AVAILABLE = 32768;

    private static final int ACCENT = 0xFF2A9DF4;      // cerulean
    private static final int PANEL = 0xF20E1824;       // deep navy, nearly opaque
    private static final int ROW_FOCUS = 0xFF183247;
    private static final int SEG_BG = 0xFF1A2836;
    private static final int TEXT = 0xFFF2F6FA, TEXT_DIM = 0xFF93A8BC, WARN = 0xFFF2C14E;

    private static final int SWITCH = 0, CHOICE = 1, ACTION = 2, STEPPER = 3;

    private final Activity activity;
    private final Host host;
    private FrameLayout root;
    private View scrim;
    private LinearLayout panel, content;
    private ScrollView scroll;
    private final List<Row> rows = new ArrayList<>();
    private TextView footer;
    private int focus;
    private String focusKey = "wild";
    private boolean open, closing;
    private int state;
    private int stickY, stickX;  // the last direction the stick / hat gave (-1, 0, 1): one step per push
    private String importStatus;  // the importer's last message (shown under "Import a mod")
    private boolean importing;
    private String driverStatus;  // the driver importer's last message (shown under "Import a driver")
    private boolean driverImporting;
    private String logStatus;     // the last "Save diagnostic log" result
    private boolean logSaving;
    private Row dynRow;
    /** A mod switched on or off, waiting for the player's answer (the restart prompt), or null. */
    private static final class Pending {
        String id, name;
        boolean on;
        boolean imported;  // just imported (the prompt says so)
    }
    private Pending pending;
    private boolean catchPrompt;  // the restart prompt for the CATCH button is up
    private boolean touchPage;    // the touch controls' menu is up in place of the sections
    private String pressedKey;    // the row the confirm button went down on
    private final Runnable ticker = new Runnable() {  // the render resolution, live while open
        @Override public void run() {
            if (!open) return;
            if (dynRow != null) dynRow.desc.setText(dynDesc());
            panel.postDelayed(this, 1000);
        }
    };

    private interface Flip { void apply(boolean on); }
    private interface Step { String apply(int dir); }  // the value shown after the step

    private static final class Row {
        String key;
        int kind;
        LinearLayout view;
        TextView title, desc;
        Switch toggle;              // SWITCH
        TextView[] sides;           // CHOICE: the two options
        boolean on;                 // SWITCH: on; CHOICE: the second option chosen
        boolean enabled = true;
        Flip flip;                  // SWITCH / CHOICE: the new value
        Runnable run;               // ACTION
        Step step;                  // STEPPER: one step down (-1) or up (1)
        TextView value;             // STEPPER: the value between - and +
        boolean prompts;            // SWITCH: the flip opens the restart prompt (which redraws the sidebar itself)
    }

    CeruleanSidebar(Activity activity, Host host) {
        this.activity = activity;
        this.host = host;
    }

    boolean isOpen() { return open; }

    /** Back: opens the sidebar, leaves the touch controls' menu, or closes. */
    void toggle() {
        if (!open) show();
        else if (touchPage && pending == null && !catchPrompt && !closing) showTouchPage(false);
        else close();
    }

    void show() {
        if (open) return;
        if (root == null) build();
        open = true;
        closing = false;
        host.opened(true);
        refresh();
        root.setVisibility(View.VISIBLE);
        root.bringToFront();
        float w = panelWidth();
        panel.setTranslationX(-w);
        scrim.setAlpha(0f);
        panel.animate().translationX(0f).setDuration(200).setInterpolator(new DecelerateInterpolator(2f)).setListener(null).start();
        scrim.animate().alpha(1f).setDuration(200).start();
        panel.removeCallbacks(ticker);
        panel.postDelayed(ticker, 1000);
    }

    void close() {
        if (!open || closing) return;
        if (pending != null) { focusKey = "mod:" + pending.id; pending = null; }  // (unanswered: nothing changes)
        if (catchPrompt) { catchPrompt = false; focusKey = "catch"; }
        if (touchPage) { touchPage = false; focusKey = "touch"; }  // (it opens on the main menu next time)
        closing = true;
        panel.removeCallbacks(ticker);
        scrim.animate().alpha(0f).setDuration(160).start();
        panel.animate().translationX(-panelWidth()).setDuration(160).setInterpolator(new DecelerateInterpolator())
            .setListener(new AnimatorListenerAdapter() {
                @Override public void onAnimationEnd(Animator a) {
                    panel.animate().setListener(null);
                    root.setVisibility(View.GONE);
                    open = closing = false;
                    host.opened(false);
                }
            }).start();
    }

    /** A key while open: true when the sidebar used it (the caller still passes it to SDL). */
    boolean onKey(KeyEvent e) {
        if (!open || closing) return false;
        boolean down = e.getAction() == KeyEvent.ACTION_DOWN, up = e.getAction() == KeyEvent.ACTION_UP;
        boolean xbox = (state & CER_XBOX) != 0;
        int confirm = xbox ? KeyEvent.KEYCODE_BUTTON_A : KeyEvent.KEYCODE_BUTTON_B;  // (the game's A: runtime/hle/bindings.c)
        int cancel = xbox ? KeyEvent.KEYCODE_BUTTON_B : KeyEvent.KEYCODE_BUTTON_A;
        int k = e.getKeyCode();
        if (k == KeyEvent.KEYCODE_DPAD_UP) { if (down) move(-1); return true; }
        if (k == KeyEvent.KEYCODE_DPAD_DOWN) { if (down) move(1); return true; }
        if (k == KeyEvent.KEYCODE_DPAD_LEFT) { if (down) setFocused(false); return true; }
        if (k == KeyEvent.KEYCODE_DPAD_RIGHT) { if (down) setFocused(true); return true; }
        if (k == confirm || k == KeyEvent.KEYCODE_DPAD_CENTER || k == KeyEvent.KEYCODE_ENTER) {
            // (an action runs on the release: a restart or the file picker shouldn't leave the button down)
            Row r = focused();
            // (and only for a press that began on it: the press that switched something on and brought up a restart
            // prompt must not answer the prompt as it's released)
            if (down && e.getRepeatCount() == 0) pressedKey = r != null ? r.key : null;
            if (r != null && r.kind == ACTION) { if (up && r.key.equals(pressedKey)) activate(r); }
            else if (down && e.getRepeatCount() == 0) activate(r);
            return true;
        }
        // (closed on the release: the button is up again before the game sees the controls)
        if (k == cancel || k == KeyEvent.KEYCODE_ESCAPE) {
            if (up) {
                if (pending != null) answer(false, false);
                else if (catchPrompt) answerCatch(false);
                else if (touchPage) showTouchPage(false);
                else close();
            }
            return true;
        }
        return false;
    }

    /** A stick or hat movement while open: up / down / left / right as the d-pad, one step per push. */
    void onMotion(MotionEvent e) {
        if (!open || closing || (e.getSource() & InputDevice.SOURCE_JOYSTICK) != InputDevice.SOURCE_JOYSTICK) return;
        float hy = e.getAxisValue(MotionEvent.AXIS_HAT_Y), ly = e.getAxisValue(MotionEvent.AXIS_Y);
        float hx = e.getAxisValue(MotionEvent.AXIS_HAT_X), lx = e.getAxisValue(MotionEvent.AXIS_X);
        int y = Math.abs(hy) > 0.5f ? (int) Math.signum(hy) : Math.abs(ly) > 0.6f ? (int) Math.signum(ly) : 0;
        int x = Math.abs(hx) > 0.5f ? (int) Math.signum(hx) : Math.abs(lx) > 0.6f ? (int) Math.signum(lx) : 0;
        if (y != stickY && y != 0) move(y);
        if (x != stickX && x != 0) setFocused(x > 0);
        stickY = y;
        stickX = x;
    }

    /** The importer's answer (GameActivity, on the UI thread). */
    void importFinished(ModImporter.Result r) {
        importing = false;
        if (r == null) importStatus = null;  // (the picker was cancelled)
        else if (!r.ok) importStatus = r.message;
        else {
            importStatus = null;
            if (!activeMods().contains(r.id)) {
                Pending p = new Pending();
                p.id = r.id;
                p.name = r.name;
                p.on = true;
                p.imported = true;
                ask(p);
                return;
            }
        }
        if (open) refresh();
    }

    /** The driver importer's answer (GameActivity, on the UI thread): an imported driver is chosen for the next start. */
    void driverImportFinished(GpuDrivers.Result r) {
        driverImporting = false;
        if (r == null) driverStatus = null;
        else if (!r.ok) driverStatus = r.message;
        else {
            driverStatus = r.message + " Chosen for the next start.";
            host.setGpuDriver(r.id);
            focusKey = "gpu:" + r.id;
        }
        if (open) refresh();
    }

    void logSaved(String message) {
        logSaving = false;
        logStatus = message;
        if (open) refresh();
    }

    void driverImportStarted() {
        driverImporting = true;
        driverStatus = "Importing…";
        if (open) refresh();
    }

    void importStarted() {
        importing = true;
        importStatus = "Importing…";
        if (open) refresh();
    }

    /** Shows the restart prompt for a mod switched on or off (nothing is changed until it's answered). */
    private void ask(Pending p) {
        pending = p;
        focusKey = "confirm:restart";
        if (!open) show(); else refresh();
    }

    /** The prompt's answer: apply = the mod list changes (now = and the game restarts), else nothing changes. */
    private void answer(boolean apply, boolean now) {
        Pending p = pending;
        pending = null;
        if (p == null) return;
        focusKey = "mod:" + p.id;
        if (apply) {
            List<String> l = activeMods();
            l.remove(p.id);
            if (p.on) l.add(p.id);
            host.setMods(String.join("|", l));
            if (now) {
                close();
                panel.postDelayed(host::restart, 200);
                return;
            }
            focusKey = "restart";
        }
        refresh();
    }

    /** The restart prompt, in place of the sections. */
    private void buildPrompt() {
        Pending p = pending;
        section(p.on ? "TURN ON MOD" : "TURN OFF MOD", false);
        TextView name = text(p.name, 20, TEXT, true);
        name.setPadding(dp(16), 0, dp(12), dp(10));
        content.addView(name);
        String save = p.on
            ? "This mod keeps its own save file. Your current save isn't touched, and it comes back when you turn the "
              + "mod off. The first time, the game starts a new adventure."
            : "The game goes back to your own save file. The mod's save is kept for when you turn it on again.";
        note((p.imported ? "Imported.\n\n" : "") + save, TEXT);
        note("Mods load when the game starts. Restarting loses unsaved progress: save first.", WARN);
        actionRow("confirm:restart", p.on ? "Turn on and restart" : "Turn off and restart",
                  "The game starts again now.", () -> answer(true, true));
        actionRow("confirm:later", p.on ? "Turn on later" : "Turn off later",
                  "Applies the next time the game starts.", () -> answer(true, false));
        actionRow("confirm:cancel", "Cancel", p.on ? "The mod stays off." : "The mod stays on.", () -> answer(false, false));
    }

    /** Traditional Catching is on, but this boot has no CATCH button: it is made when the game starts. */
    private static boolean catchNeedsRestart(int s) {
        int on = CER_BOOTED | CER_AVAILABLE | CER_WILD | CER_CATCH;
        return (s & on) == on && (s & CER_CATCH_READY) == 0;
    }

    /** Switches wild battles (0) or Traditional Catching (1), and asks for the restart that CATCH may need. */
    private void setGameplay(int which, boolean on) {
        host.set(which, on);
        if (on && catchNeedsRestart(host.state())) {
            catchPrompt = true;
            focusKey = "confirm:restart";
        }
    }

    private void answerCatch(boolean now) {
        catchPrompt = false;
        focusKey = "catch";
        if (!now) { refresh(); return; }
        close();
        panel.postDelayed(host::restart, 200);
    }

    private void buildCatchPrompt() {
        section("RESTART THE GAME", false);
        note("Traditional Catching Mode is on. Restart the game to get the CATCH option in battle.", TEXT);
        note("Restarting loses unsaved progress: save first.", WARN);
        actionRow("confirm:restart", "Restart now", "The game starts again now.", () -> answerCatch(true));
        actionRow("confirm:later", "Restart later", "CATCH appears the next time the game starts.",
                  () -> answerCatch(false));
    }

    // ------------------------------------------------------------------ the touch controls' menu (TouchControls)

    private void showTouchPage(boolean show) {
        touchPage = show;
        focusKey = show ? "osc" : "touch";
        scroll.scrollTo(0, 0);  // (the focused row is then scrolled into view)
        refresh();
    }

    private void buildTouchPage(TouchControls tc) {
        section("TOUCH CONTROLS", false);
        boolean on = tc.enabled();
        String d = "Stick, A B X Y, + and −. Hidden while a controller is in use; a touch on the screen brings them back.";
        if (tc.builtIn()) d += "\nOff by default here: this device has its own controller.";
        switchRow("osc", "On-screen controls", d, on, tc::setEnabled);
        Row r = switchRow("osc-dpad", "D-pad", "Adds a d-pad beside the stick.", tc.dpad(), tc::setDpad);
        r.enabled = on;
        r = switchRow("osc-fade", "Fade when idle",
                      "Fades to nearly invisible after a few seconds without a touch. They still work faded.",
                      tc.fade(), tc::setFade);
        r.enabled = on;
        r = stepperRow("osc-size", "Size", tc.sizePercent() + "%", tc::stepSize);
        r.enabled = on;
        r = stepperRow("osc-opacity", "Opacity", tc.opacityPercent() + "%", tc::stepOpacity);
        r.enabled = on;
        r = actionRow("osc-edit", "Edit layout…", "Drag each control where you want it.",
                      () -> { close(); tc.startEditing(); });
        r.enabled = on;
        r = actionRow("osc-reset", "Reset layout", "Default places, size and opacity.",
                      () -> { tc.resetLayout(); refresh(); });
        r.enabled = on;
        actionRow("touch-back", "Back", "To the main menu.", () -> showTouchPage(false));
    }

    // ------------------------------------------------------------------ state

    private List<String> activeMods() {
        List<String> l = new ArrayList<>();
        String s = host.mods();
        if (s != null) for (String m : s.split("\\|")) if (!m.trim().isEmpty()) l.add(m.trim());
        return l;
    }

    private String dynDesc() {
        boolean dyn = (state & CER_DYNRES) != 0;
        String now = "Rendering at " + host.resolution() + ".";
        return (dyn ? "Lowers the resolution while the GPU can't keep up, raises it again when it can.\n"
                    : "Off: always the profile's full resolution.\n") + now;
    }

    /** Builds the rows again from the runtime's state (a switch, an import or opening the sidebar). */
    private void refresh() {
        state = host.state();
        boolean booted = (state & CER_BOOTED) != 0, available = (state & CER_AVAILABLE) != 0;
        boolean wild = (state & CER_WILD) != 0, catching = (state & CER_CATCH) != 0;
        boolean usable = !booted || available;

        int scrollY = pending != null || catchPrompt ? 0 : scroll.getScrollY();
        content.removeAllViews();
        rows.clear();
        dynRow = null;
        if (pending != null) {
            buildPrompt();
            finishRefresh(scrollY);
            return;
        }
        if (catchPrompt) {
            buildCatchPrompt();
            finishRefresh(scrollY);
            return;
        }
        if (touchPage) {
            buildTouchPage(host.touchControls());
            finishRefresh(scrollY);
            return;
        }

        // ---- Gameplay
        section("GAMEPLAY", false);
        String wd = "Touching a wild Pokémon starts a battle. No battle has a time limit.";
        if (!usable) wd = "Not available for this version of the game.";
        else if (wild && booted && (state & CER_CATCH_READY) == 0) wd += "\nThe CATCH button appears after the game restarts.";
        else if (!booted) wd += "\nApplies when the game starts.";
        Row w = switchRow("wild", "Traditional Wild Battle Mode", wd, wild, on -> setGameplay(0, on));
        w.enabled = usable;
        Row c = switchRow("catch", "Traditional Catching Mode",
                          !usable ? "Not available for this version of the game."
                          : wild ? "Pick a Poké Ball or a berry from the battle menu. No aiming."
                          : "Turn on Traditional Wild Battle Mode first.", catching, on -> setGameplay(1, on));
        c.enabled = usable && wild;
        if (catchNeedsRestart(state))
            actionRow("catch-restart", "Restart game for CATCH",
                      "Save first: unsaved progress is lost.", () -> { close(); panel.postDelayed(host::restart, 200); })
                    .title.setTextColor(WARN);
        boolean chainUsable = !booted || (state & CER_CHAIN_AVAILABLE) != 0;
        Row ch = switchRow("chain", "Better Chaining",
                           !chainUsable ? "Not available for this version of the game."
                           : "A catch combo's shiny bonus lasts for every appearance of the chained Pokémon until the "
                             + "combo breaks. Re-enter an area for new ones.",
                           (state & CER_CHAIN) != 0, on -> host.set(6, on));
        ch.enabled = chainUsable;

        // ---- Display
        section("DISPLAY", true);
        boolean fps60 = (state & CER_FPS60) != 0;
        String fd = fps60 ? "The world, battles, catching and menus at 60 fps. Cutscenes, conversations and the title keep the game's 30."
                          : "The game's own 30 fps. Uses less power.";
        if ((state & CER_FPS_FORCED) != 0) fd += "\nOverridden now by the debug.lgpe.fps test property.";
        choiceRow("fps", "Frame rate", fd, "30 FPS", "60 FPS", fps60, on -> host.set(2, on));
        boolean handheld = (state & CER_HANDHELD) != 0;
        choiceRow("profile", "Profile",
                  handheld ? "The game runs as on the Switch's own screen: 720p, normal clocks."
                           : "The game runs as on a TV: full resolution, boost clocks.",
                  "Docked", "Handheld", handheld, on -> host.set(3, on));
        dynRow = switchRow("dynres", "Dynamic resolution", "", (state & CER_DYNRES) != 0, on -> host.set(4, on));
        dynRow.desc.setText(dynDesc());
        switchRow("showfps", "Frame rate counter", "Frames per second and frame time in the top-left corner.",
                  (state & CER_SHOW_FPS) != 0, on -> host.set(5, on));

        // ---- Mods
        section("MODS", true);
        List<String> active = activeMods();
        List<ModImporter.Installed> mods = ModImporter.installed(activity);
        ModImporter.Known known = ModImporter.KNOWN[0];
        boolean knownInstalled = false;
        boolean changed = (state & CER_MODS_CHANGED) != 0;
        for (ModImporter.Installed m : mods) {
            knownInstalled |= m.id.equals(known.id);
            String d = (m.author != null ? "by " + m.author + ". " : "") + (m.summary != null ? m.summary : "");
            boolean on = active.contains(m.id);
            d = d.trim() + "\n" + (on && !changed && (state & CER_MOD_SAVE) != 0 ? "Playing its own save file now."
                                                                                : "Uses its own save file.");
            Row mr = switchRow("mod:" + m.id, m.name, d, on, v -> {
                Pending p = new Pending();
                p.id = m.id;
                p.name = m.name;
                p.on = v;
                ask(p);
            });
            mr.prompts = true;
        }
        if (!knownInstalled) {
            Row imp = actionRow("import", "Import " + known.name + "\u2026",
                                importStatus != null ? importStatus
                                : "Choose the mod's .zip (by " + known.author + "). It gets its own save file.",
                                () -> { if (!importing) host.pickMod(); });
            imp.enabled = !importing;
        }
        if (changed) {
            Row r = actionRow("restart", "Restart game to apply",
                              "Mods and their save load when the game starts. Save first: unsaved progress is lost.",
                              () -> { close(); panel.postDelayed(host::restart, 200); });
            r.title.setTextColor(WARN);
        }

        // ---- On-screen controls (their own menu: buildTouchPage)
        TouchControls tc = host.touchControls();
        if (tc != null) {
            section("TOUCH CONTROLS", true);
            actionRow("touch", "On-screen controls…",
                      (tc.enabled() ? "On" : "Off") + ". D-pad, fading, size, opacity and layout.",
                      () -> showTouchPage(true));
        }

        // ---- GPU driver (runtime/nvn/vulkan/gpu_driver.c): chosen when the game process starts
        section("GPU DRIVER", true);
        String act = host.gpuDriverActive();
        int nl = act != null ? act.indexOf('\n') : -1;
        String runningId = nl >= 0 ? act.substring(0, nl) : "", runningName = nl >= 0 ? act.substring(nl + 1).trim() : "";
        String chosen = host.gpuDriver();
        if (chosen == null) chosen = "";
        note("Running on: " + (runningName.isEmpty() ? "?" : runningName)
             + (runningId.isEmpty() ? " (system driver)" : " (" + runningId + ")"), TEXT_DIM);
        final String chosenF = chosen;
        switchRow("gpu:", "System driver", "The device's own Vulkan driver.", chosen.isEmpty(),
                  v -> { host.setGpuDriver(""); focusKey = "gpu:"; });
        for (GpuDrivers.Driver d : GpuDrivers.installed(activity)) {
            String desc = (d.version != null ? d.version : "")
                          + (d.author != null ? (d.version != null ? ", by " : "by ") + d.author : "");
            if (desc.isEmpty()) desc = d.id;
            switchRow("gpu:" + d.id, d.name, desc, chosenF.equals(d.id),
                      v -> { host.setGpuDriver(v ? d.id : ""); focusKey = "gpu:" + d.id; });
        }
        Row di = actionRow("gpu-import", "Import a driver\u2026",
                           driverStatus != null ? driverStatus
                           : "Choose a driver package .zip (meta.json and the driver library, e.g. Mesa Turnip).",
                           () -> { if (!driverImporting) host.pickDriver(); });
        di.enabled = !driverImporting;
        if (!chosen.equals(runningId)) {
            Row r = actionRow("gpu-restart", "Restart game to apply",
                              "The driver is chosen when the game starts. If it fails, the system driver is used. "
                              + "Save first: unsaved progress is lost.",
                              () -> { close(); panel.postDelayed(host::restartProcess, 200); });
            r.title.setTextColor(WARN);
        }

        // ---- Help (LogExporter)
        section("HELP", true);
        actionRow("save-log", "Save diagnostic log",
                           logStatus != null ? logStatus
                           : "Saves the game's log to Download/" + LogExporter.FOLDER + ". Attach it to bug reports.",
                           () -> {
                               if (logSaving) return;  // (the row stays enabled: a disabled focused row moves focus)
                               logSaving = true;
                               logStatus = "Saving…";
                               host.saveLog();
                               refresh();
                           });
        switchRow("updates", "Check for updates",
                  "Asks GitHub for a newer Cerulean when the start screen opens, at most once a day.",
                  Updater.enabled(activity), on -> { Updater.setEnabled(activity, on); focusKey = "updates"; refresh(); });
        actionRow("licenses", "Licenses", "Cerulean's license and the third-party software in it.",
                  () -> Licenses.show(activity));
        finishRefresh(scrollY);
    }

    private void finishRefresh(int scrollY) {
        for (Row r : rows) {
            r.view.setAlpha(r.enabled ? 1f : 0.38f);
            if (r.toggle != null) r.toggle.setEnabled(r.enabled);
        }
        footer.setText(pending != null || catchPrompt ? "\u2191\u2193 select   A choose   B cancel" :
                       ((state & CER_IN_BATTLE) != 0 ? "Gameplay changes apply from the next battle.\n" : "")
                       + "↑↓ select   ←→ / A switch   B / Back " + (touchPage ? "main menu" : "close"));
        focus = 0;
        for (int i = 0; i < rows.size(); i++) if (rows.get(i).key.equals(focusKey)) focus = i;
        if (!rows.get(focus).enabled) move(1);
        paintFocus();
        scroll.post(() -> { scroll.scrollTo(0, scrollY); reveal(); });
    }

    private Row focused() { return focus >= 0 && focus < rows.size() ? rows.get(focus) : null; }

    private void activate(Row r) {
        if (r == null || !r.enabled) return;
        if (r.kind == ACTION) { r.run.run(); return; }
        if (r.kind == STEPPER) return;  // (its - and + take the touches; left / right step it)
        r.flip.apply(!r.on);
        if (!r.prompts) refresh();
    }

    private void setFocused(boolean on) {
        Row r = focused();
        if (r == null || !r.enabled || r.kind == ACTION) return;
        if (r.kind == STEPPER) { r.value.setText(r.step.apply(on ? 1 : -1)); return; }
        if (r.on != on) activate(r);
    }

    private void move(int d) {
        int n = focus;
        for (int i = 0; i < rows.size(); i++) {
            n = (n + d + rows.size()) % rows.size();
            if (rows.get(n).enabled) break;
        }
        focus = n;
        focusKey = rows.get(n).key;
        paintFocus();
        reveal();
    }

    /** The focused row scrolled into view. */
    private void reveal() {
        Row r = focused();
        if (r == null) return;
        int top = r.view.getTop() - dp(40), bottom = r.view.getBottom() + dp(16), h = scroll.getHeight();
        if (h <= 0) return;
        if (top < scroll.getScrollY()) scroll.smoothScrollTo(0, Math.max(0, top));
        else if (bottom > scroll.getScrollY() + h) scroll.smoothScrollTo(0, bottom - h);
    }

    private void paintFocus() {
        for (int i = 0; i < rows.size(); i++) {
            GradientDrawable bg = (GradientDrawable) rows.get(i).view.getBackground();
            bg.setColor(i == focus ? ROW_FOCUS : Color.TRANSPARENT);
            bg.setStroke(dp(1), i == focus ? ACCENT : Color.TRANSPARENT);
        }
    }

    // ------------------------------------------------------------------ views

    private int dp(float v) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, activity.getResources().getDisplayMetrics()));
    }

    private float panelWidth() {
        return panel.getWidth() > 0 ? panel.getWidth() : dp(400);
    }

    private void build() {
        root = new FrameLayout(activity);
        root.setVisibility(View.GONE);

        scrim = new View(activity);
        scrim.setBackgroundColor(0x73000000);
        scrim.setOnClickListener(v -> close());
        scrim.setFocusable(false);  // (none of the sidebar takes focus: SDL's surface keeps the keys, onKey sees them first)
        root.addView(scrim, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        panel = new LinearLayout(activity);
        panel.setOrientation(LinearLayout.VERTICAL);
        panel.setPadding(dp(28), dp(28), dp(28), dp(20));
        GradientDrawable pbg = new GradientDrawable();
        pbg.setColor(PANEL);
        float r = dp(22);
        pbg.setCornerRadii(new float[] {0, 0, r, r, r, r, 0, 0});  // (rounded on the right: it comes out of the left)
        panel.setBackground(pbg);
        panel.setElevation(dp(12));
        panel.setClickable(true);  // (a touch on the panel itself doesn't reach the scrim)
        panel.setFocusable(false);
        FrameLayout.LayoutParams plp = new FrameLayout.LayoutParams(dp(400), ViewGroup.LayoutParams.MATCH_PARENT, Gravity.START);
        root.addView(panel, plp);

        // the name, with a short cerulean bar under it
        TextView name = text("Cerulean", 30, TEXT, true);
        name.setLetterSpacing(0.02f);
        panel.addView(name);
        View bar = new View(activity);
        GradientDrawable bbg = new GradientDrawable();
        bbg.setColor(ACCENT);
        bbg.setCornerRadius(dp(2));
        bar.setBackground(bbg);
        LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(dp(44), dp(4));
        blp.topMargin = dp(8);
        blp.bottomMargin = dp(16);
        panel.addView(bar, blp);

        scroll = new ScrollView(activity);
        scroll.setVerticalScrollBarEnabled(false);
        scroll.setFocusable(false);
        scroll.setFillViewport(true);
        content = new LinearLayout(activity);
        content.setOrientation(LinearLayout.VERTICAL);
        scroll.addView(content, new ScrollView.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        panel.addView(scroll, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        footer = text("", 12, TEXT_DIM, false);
        footer.setLineSpacing(dp(3), 1f);
        footer.setPadding(0, dp(12), 0, 0);
        panel.addView(footer);

        activity.addContentView(root, new ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
    }

    private void section(String label, boolean gap) {
        TextView section = text(label, 12, ACCENT, true);
        section.setLetterSpacing(0.14f);
        LinearLayout.LayoutParams slp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        slp.topMargin = gap ? dp(18) : dp(4);
        slp.bottomMargin = dp(10);
        content.addView(section, slp);
    }

    /** A paragraph between rows (not selectable). */
    private void note(String s, int color) {
        TextView t = text(s, 14, color, false);
        t.setLineSpacing(dp(3), 1f);
        t.setPadding(dp(16), 0, dp(12), 0);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(14);
        content.addView(t, lp);
    }

    private Row baseRow(String key, int kind, String title, String desc) {
        Row row = new Row();
        row.key = key;
        row.kind = kind;
        row.view = new LinearLayout(activity);
        row.view.setOrientation(LinearLayout.HORIZONTAL);
        row.view.setGravity(Gravity.CENTER_VERTICAL);
        row.view.setPadding(dp(16), dp(12), dp(12), dp(12));
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(dp(14));
        bg.setColor(Color.TRANSPARENT);
        row.view.setBackground(bg);
        row.view.setFocusable(false);
        int index = rows.size();
        row.view.setOnClickListener(v -> { focus = index; focusKey = key; paintFocus(); activate(row); });

        LinearLayout texts = new LinearLayout(activity);
        texts.setOrientation(LinearLayout.VERTICAL);
        row.title = text(title, 17, TEXT, true);
        row.desc = text(desc, 13, TEXT_DIM, false);
        row.desc.setLineSpacing(dp(2), 1f);
        LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        dlp.topMargin = dp(4);
        texts.addView(row.title);
        if (!desc.isEmpty() || kind == SWITCH) texts.addView(row.desc, dlp);
        row.view.addView(texts, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rlp.bottomMargin = dp(6);
        content.addView(row.view, rlp);
        rows.add(row);
        return row;
    }

    private Row switchRow(String key, String title, String desc, boolean on, Flip flip) {
        Row row = baseRow(key, SWITCH, title, desc);
        row.on = on;
        row.flip = flip;
        row.toggle = new Switch(activity);
        row.toggle.setClickable(false);  // (the row switches it: one target for touch, d-pad and A)
        row.toggle.setFocusable(false);
        row.toggle.setChecked(on);
        int[][] st = {{-android.R.attr.state_enabled}, {android.R.attr.state_checked}, {}};
        row.toggle.setThumbTintList(new ColorStateList(st, new int[] {0xFF5A6773, ACCENT, 0xFFD5DEE6}));
        row.toggle.setTrackTintList(new ColorStateList(st, new int[] {0xFF2A333C, 0x802A9DF4, 0xFF46535F}));
        LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        tlp.leftMargin = dp(12);
        row.view.addView(row.toggle, tlp);
        return row;
    }

    /** Two options side by side under the description: left / right (or a touch on one) picks, A swaps. */
    private Row choiceRow(String key, String title, String desc, String first, String second, boolean secondOn, Flip flip) {
        Row row = baseRow(key, CHOICE, title, desc);
        row.on = secondOn;
        row.flip = flip;
        LinearLayout texts = (LinearLayout) row.view.getChildAt(0);
        LinearLayout seg = new LinearLayout(activity);
        seg.setOrientation(LinearLayout.HORIZONTAL);
        seg.setPadding(dp(3), dp(3), dp(3), dp(3));
        GradientDrawable sbg = new GradientDrawable();
        sbg.setColor(SEG_BG);
        sbg.setCornerRadius(dp(12));
        seg.setBackground(sbg);
        row.sides = new TextView[2];
        String[] labels = {first, second};
        for (int i = 0; i < 2; i++) {
            boolean chosen = (i == 1) == secondOn;
            TextView t = text(labels[i], 14, chosen ? 0xFF0E1824 : TEXT_DIM, true);
            t.setGravity(Gravity.CENTER);
            t.setPadding(dp(10), dp(7), dp(10), dp(7));
            GradientDrawable tbg = new GradientDrawable();
            tbg.setCornerRadius(dp(9));
            tbg.setColor(chosen ? ACCENT : Color.TRANSPARENT);
            t.setBackground(tbg);
            boolean want = i == 1;
            t.setOnClickListener(v -> {
                focus = rows.indexOf(row);
                focusKey = row.key;
                if (row.enabled && row.on != want) activate(row); else paintFocus();
            });
            row.sides[i] = t;
            seg.addView(t, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        }
        LinearLayout.LayoutParams glp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        glp.topMargin = dp(10);
        texts.addView(seg, glp);
        return row;
    }

    /** A value with - and + beside it (touch), or left / right while focused. */
    private Row stepperRow(String key, String title, String value, Step step) {
        Row row = baseRow(key, STEPPER, title, "");
        row.step = step;
        LinearLayout box = new LinearLayout(activity);
        box.setOrientation(LinearLayout.HORIZONTAL);
        box.setGravity(Gravity.CENTER_VERTICAL);
        GradientDrawable sbg = new GradientDrawable();
        sbg.setColor(SEG_BG);
        sbg.setCornerRadius(dp(12));
        box.setBackground(sbg);
        String[] signs = {"−", "+"};
        for (int i = 0; i < 3; i++) {
            TextView t = text(i == 1 ? value : signs[i / 2], i == 1 ? 15 : 20, i == 1 ? TEXT : ACCENT, true);
            t.setGravity(Gravity.CENTER);
            t.setPadding(dp(i == 1 ? 6 : 14), dp(4), dp(i == 1 ? 6 : 14), dp(4));
            if (i == 1) { t.setMinWidth(dp(52)); row.value = t; }
            else {
                int dir = i == 0 ? -1 : 1;
                t.setOnClickListener(v -> {
                    focus = rows.indexOf(row);
                    focusKey = row.key;
                    paintFocus();  // (no rebuild: the list stays where it is under the finger)
                    if (row.enabled) row.value.setText(row.step.apply(dir));
                });
            }
            box.addView(t);
        }
        LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        blp.leftMargin = dp(12);
        row.view.addView(box, blp);
        return row;
    }

    private Row actionRow(String key, String title, String desc, Runnable run) {
        Row row = baseRow(key, ACTION, title, desc);
        row.run = run;
        row.title.setTextColor(ACCENT);
        TextView chevron = text("›", 26, ACCENT, false);
        LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        clp.leftMargin = dp(12);
        row.view.addView(chevron, clp);
        return row;
    }

    private TextView text(String s, float sp, int color, boolean bold) {
        TextView t = new TextView(activity);
        t.setText(s);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        t.setTextColor(color);
        if (bold) t.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        return t;
    }
}
