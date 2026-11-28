package dev.lgpe.port;

import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import org.libsdl.app.SDLActivity;

public final class GameActivity extends SDLActivity {
    private android.app.AlertDialog textDialog;

    // ---------------------------------------------------------------- Cerulean, the in-game sidebar (Back)
    // runtime/cerulean.c. (A library without them - an older build - leaves the sidebar off: Back does nothing.)
    private static native int nativeCeruleanState();
    private static native void nativeCeruleanSet(int which, boolean on);
    private static native void nativeCeruleanOpen(boolean open);
    private static native String nativeCeruleanResolution();
    private static native String nativeCeruleanMods();
    private static native void nativeCeruleanSetMods(String list);
    private static native void nativeCeruleanRestart();
    // runtime/nvn/vulkan/gpu_driver.c: the Vulkan driver (a folder of files/gpu_drivers, "" = the system driver)
    private static native String nativeGpuDriver();
    private static native void nativeGpuDriverSet(String name);
    private static native String nativeGpuDriverActive();

    private static final int PICK_MOD = 0x4345;  // (SDL's own file dialogs use other codes)
    private static final int PICK_DRIVER = 0x4346;

    private CeruleanSidebar sidebar;
    private boolean ceruleanMissing;
    private TouchControls controls;  // the on-screen controls (null until SDL's layout is up)

    @Override
    protected void onCreate(android.os.Bundle state) {
        // Before SDL starts the runtime, whose log init truncates lasrecomp.log: a crash or an ANR last time keeps its
        // log, and the user is asked whether to save it to Downloads (LogExporter).
        String fault = LogExporter.stashPreviousFault(this);
        super.onCreate(state);
        if (fault != null) getWindow().getDecorView().post(() -> askToSaveFault(fault));
        // (after SDL's setContentView: the controls are siblings of its layout, added above it)
        if (!isFinishing()) controls = new TouchControls(this);
    }

    private void askToSaveFault(String reason) {
        if (isFinishing() || isDestroyed() || textDialog != null) return;
        android.app.AlertDialog dialog = LogExporter.askToSave(this, reason);
        textDialog = dialog;  // (the sidebar and the fullscreen restore wait for it, as for the name entry)
        dialog.setOnDismissListener(d -> {
            textDialog = null;
            getWindow().getDecorView().post(this::restoreFullscreen);
        });
        dialog.show();
    }

    /** The sidebar's "Save diagnostic log": this run's log so far. */
    private void saveLog() {
        String gpu = null;
        try {
            String act = nativeGpuDriverActive();
            if (act != null) gpu = "GPU driver: " + act.replace('\n', ' ').trim();
        } catch (UnsatisfiedLinkError ignored) { }
        String game = getIntent().getStringExtra("gameData");
        String extra = (gpu != null ? gpu : "") + (game != null ? (gpu != null ? "\n" : "") + "Game: "
                       + new java.io.File(game).getName() : "");
        LogExporter.export(this, LogExporter.logPath(this), null, "manual", "Saved from the sidebar", extra,
                           message -> { if (sidebar != null) sidebar.logSaved(message); });
    }

    private boolean isPikachu() {
        String data = getIntent().getStringExtra("gameData");
        return data != null && data.toLowerCase(java.util.Locale.ROOT).contains("pikachu");
    }

    private void pickMod() { pickZip(PICK_MOD); }

    private void pickZip(int code) {
        android.content.Intent pick = new android.content.Intent(android.content.Intent.ACTION_OPEN_DOCUMENT);
        pick.addCategory(android.content.Intent.CATEGORY_OPENABLE);
        pick.setType("*/*");
        pick.putExtra(android.content.Intent.EXTRA_MIME_TYPES,
                      new String[] {"application/zip", "application/x-zip-compressed", "application/octet-stream"});
        try {
            startActivityForResult(pick, code);
        } catch (android.content.ActivityNotFoundException e) {
            if (sidebar != null && code == PICK_DRIVER) {
                GpuDrivers.Result r = new GpuDrivers.Result();
                r.message = "No file picker on this device.";
                sidebar.driverImportFinished(r);
            } else if (sidebar != null) {
                ModImporter.Result r = new ModImporter.Result();
                r.message = "No file picker on this device.";
                sidebar.importFinished(r);
            }
        }
    }

    /** The game process ends and the launcher starts the same game again in a new one (a GPU driver is chosen when
     *  the process starts). Unsaved progress is lost, as with the in-place restart. */
    private void restartProcess() {
        android.content.Intent again = new android.content.Intent(this, GamePickerActivity.class);
        again.addFlags(android.content.Intent.FLAG_ACTIVITY_NEW_TASK);
        again.putExtra("relaunchData", getIntent().getStringExtra("gameData"));
        again.putExtra("relaunchLibrary", getIntent().getStringExtra("gameLibrary"));
        startActivity(again);
        finish();  // (the picker is in this task now, above the game: the task stays, the game leaves it)
        getWindow().getDecorView().postDelayed(() -> android.os.Process.killProcess(android.os.Process.myPid()), 150);
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, android.content.Intent data) {
        if (requestCode != PICK_MOD && requestCode != PICK_DRIVER) { super.onActivityResult(requestCode, resultCode, data); return; }
        android.net.Uri uri = resultCode == RESULT_OK && data != null ? data.getData() : null;
        if (sidebar == null) return;
        if (requestCode == PICK_DRIVER) {
            if (uri == null) { sidebar.driverImportFinished(null); return; }
            sidebar.driverImportStarted();
            new Thread(() -> {
                GpuDrivers.Result r = GpuDrivers.importZip(this, uri);
                runOnUiThread(() -> { if (sidebar != null) sidebar.driverImportFinished(r); });
            }, "cerulean-driverimport").start();
            return;
        }
        if (uri == null) { sidebar.importFinished(null); return; }
        sidebar.importStarted();
        boolean pikachu = isPikachu();
        new Thread(() -> {
            ModImporter.Result r = ModImporter.importZip(this, uri, pikachu);
            runOnUiThread(() -> { if (sidebar != null) sidebar.importFinished(r); });
        }, "cerulean-modimport").start();
    }

    private CeruleanSidebar sidebar() {
        if (sidebar == null && !ceruleanMissing) {
            try {
                nativeCeruleanState();
            } catch (UnsatisfiedLinkError e) {
                ceruleanMissing = true;
                return null;
            }
            sidebar = new CeruleanSidebar(this, new CeruleanSidebar.Host() {
                @Override public int state() { return nativeCeruleanState(); }
                @Override public void set(int which, boolean on) { nativeCeruleanSet(which, on); }
                @Override public void opened(boolean open) {
                    nativeCeruleanOpen(open);
                    if (controls != null) controls.setSidebarOpen(open);
                }
                @Override public TouchControls touchControls() { return controls; }
                @Override public String resolution() { return nativeCeruleanResolution(); }
                @Override public String mods() { return nativeCeruleanMods(); }
                @Override public void setMods(String list) { nativeCeruleanSetMods(list); }
                @Override public void restart() { nativeCeruleanRestart(); }
                @Override public void pickMod() { GameActivity.this.pickMod(); }
                @Override public boolean pikachu() { return isPikachu(); }
                @Override public String gpuDriver() { return nativeGpuDriver(); }
                @Override public void setGpuDriver(String name) { nativeGpuDriverSet(name); }
                @Override public String gpuDriverActive() { return nativeGpuDriverActive(); }
                @Override public void pickDriver() { pickZip(PICK_DRIVER); }
                @Override public void restartProcess() { GameActivity.this.restartProcess(); }
                @Override public void saveLog() { GameActivity.this.saveLog(); }
            });
        }
        return sidebar;
    }

    private void toggleSidebar() {
        if (textDialog != null || isFinishing()) return;
        CeruleanSidebar s = sidebar();
        if (s != null) s.toggle();
    }

    // Back (the button, from any device, or the gesture) opens and closes the sidebar; it never leaves the game.
    // SDL would otherwise send a gamepad's Back to the game as Minus and finish the activity on any other.
    // (the layout editor is left with Back instead: Done saves the same way)
    @Override
    public boolean dispatchKeyEvent(android.view.KeyEvent event) {
        if (event.getKeyCode() == android.view.KeyEvent.KEYCODE_BACK) {
            if (event.getAction() == android.view.KeyEvent.ACTION_UP && !event.isCanceled()) {
                if (controls != null && controls.editing()) controls.stopEditing(); else toggleSidebar();
            }
            return true;
        }
        if (controls != null && event.getAction() == android.view.KeyEvent.ACTION_DOWN && TouchControls.fromController(event))
            controls.controllerUsed();
        // (open: it reads the key, and SDL still gets it - the runtime holds the game's controls at rest - so a button
        // held through the sidebar isn't left pressed)
        if (sidebar != null && sidebar.isOpen()) sidebar.onKey(event);
        return super.dispatchKeyEvent(event);
    }

    @Override
    public boolean dispatchGenericMotionEvent(android.view.MotionEvent event) {
        if (sidebar != null && sidebar.isOpen()) sidebar.onMotion(event);
        if (controls != null && TouchControls.fromController(event)) controls.controllerUsed();
        return super.dispatchGenericMotionEvent(event);
    }

    // A finger on the screen brings back controls a controller hid (seen before the views get it, so it can take one).
    @Override
    public boolean dispatchTouchEvent(android.view.MotionEvent event) {
        if (controls != null && event.getActionMasked() == android.view.MotionEvent.ACTION_DOWN
            && event.isFromSource(android.view.InputDevice.SOURCE_TOUCHSCREEN)) controls.screenTouched();
        return super.dispatchTouchEvent(event);
    }

    @Override
    public void onBackPressed() {
        if (controls != null && controls.editing()) controls.stopEditing(); else toggleSidebar();
    }

    @Override
    protected void onPause() {
        if (controls != null) controls.release();
        super.onPause();
    }

    @Override
    protected void onResume() {
        super.onResume();
        // SDL queues its window-style changes on the UI thread.
        getWindow().getDecorView().post(this::restoreFullscreen);
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) getWindow().getDecorView().post(this::restoreFullscreen);
        else if (controls != null) controls.release();
    }

    private void restoreFullscreen() {
        if (!hasWindowFocus() || isFinishing() || textDialog != null) return;
        getWindow().clearFlags(WindowManager.LayoutParams.FLAG_FORCE_NOT_FULLSCREEN);
        getWindow().setFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN,
                             WindowManager.LayoutParams.FLAG_FULLSCREEN);
        WindowInsetsController controller = getWindow().getInsetsController();
        if (controller != null) {
            controller.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            controller.hide(WindowInsets.Type.systemBars());
        }
    }

    // Native (runtime/perf_android.c): run the panel at the display mode of this size closest to hz. 30 and 60 fps both
    // divide 60 Hz evenly, and 60 Hz costs less power than 120 Hz while showing the same frames.
    public void setPreferredRefreshRate(float hz) {
        runOnUiThread(() -> {
            android.view.Display display = getWindowManager().getDefaultDisplay();
            android.view.Display.Mode current = display.getMode(), best = null;
            for (android.view.Display.Mode mode : display.getSupportedModes()) {
                if (mode.getPhysicalWidth() != current.getPhysicalWidth() ||
                    mode.getPhysicalHeight() != current.getPhysicalHeight()) continue;
                if (best == null || Math.abs(mode.getRefreshRate() - hz) < Math.abs(best.getRefreshRate() - hz)) best = mode;
            }
            if (best == null) return;
            WindowManager.LayoutParams params = getWindow().getAttributes();
            if (params.preferredDisplayModeId == best.getModeId()) return;
            params.preferredDisplayModeId = best.getModeId();
            getWindow().setAttributes(params);
        });
    }

    @Override
    protected void onDestroy() {
        if (textDialog != null) textDialog.dismiss();
        super.onDestroy();
    }

    public byte[] requestGameText(String initial, int maxLength) {
        return requestGameTextTitled(initial, maxLength, "Enter name", "Cancel");
    }

    // A question with a text field (a caught Pokemon's nickname): title, the text, OK and a "no" button of its own.
    public byte[] requestGameTextTitled(String initial, int maxLength, String title, String negative) {
        java.util.concurrent.CountDownLatch done = new java.util.concurrent.CountDownLatch(1);
        java.util.concurrent.atomic.AtomicReference<byte[]> result = new java.util.concurrent.atomic.AtomicReference<>();
        runOnUiThread(() -> {
            if (isFinishing() || isDestroyed()) { done.countDown(); return; }
            android.widget.EditText field = new android.widget.EditText(this);
            field.setSingleLine(true);
            field.setInputType(android.text.InputType.TYPE_CLASS_TEXT);
            // Landscape keyboards otherwise switch to a fullscreen editor that hides the dialog and the game.
            field.setImeOptions(android.view.inputmethod.EditorInfo.IME_FLAG_NO_EXTRACT_UI |
                                android.view.inputmethod.EditorInfo.IME_FLAG_NO_FULLSCREEN |
                                android.view.inputmethod.EditorInfo.IME_ACTION_DONE);
            field.setFilters(new android.text.InputFilter[] {
                new android.text.InputFilter.LengthFilter(maxLength > 0 ? maxLength : 8)
            });
            field.setText(initial);
            field.setSelection(field.length());
            android.app.AlertDialog dialog = new android.app.AlertDialog.Builder(this)
                .setTitle(title).setView(field)
                .setPositiveButton("OK", (d, which) ->
                    result.set(field.getText().toString().getBytes(java.nio.charset.StandardCharsets.UTF_8)))
                .setNegativeButton(negative, null).create();
            textDialog = dialog;
            field.setOnEditorActionListener((view, action, event) -> {
                if (action != android.view.inputmethod.EditorInfo.IME_ACTION_DONE) return false;
                result.set(field.getText().toString().getBytes(java.nio.charset.StandardCharsets.UTF_8));
                dialog.dismiss();
                return true;
            });
            dialog.setOnDismissListener(d -> {
                textDialog = null;
                done.countDown();
                getWindow().getDecorView().post(this::restoreFullscreen);
            });
            dialog.setOnShowListener(d -> {
                field.requestFocus();
                dialog.getWindow().setSoftInputMode(android.view.WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_VISIBLE);
                field.post(() -> ((android.view.inputmethod.InputMethodManager)
                    getSystemService(INPUT_METHOD_SERVICE)).showSoftInput(field, android.view.inputmethod.InputMethodManager.SHOW_IMPLICIT));
            });
            dialog.show();
        });
        try { done.await(); } catch (InterruptedException e) { Thread.currentThread().interrupt(); }
        return result.get();
    }

    @Override
    protected String[] getLibraries() {
        return new String[] {"SDL3", "lgpe"};
    }

    @Override
    protected String[] getArguments() {
        return new String[] {"--play", getIntent().getStringExtra("gameData"),
                             getIntent().getStringExtra("gameLibrary")};
    }
}
