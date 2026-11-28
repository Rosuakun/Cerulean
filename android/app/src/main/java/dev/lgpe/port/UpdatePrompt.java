package dev.lgpe.port;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageInstaller;
import android.util.Log;
import android.widget.ProgressBar;

import java.io.File;
import java.io.IOException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.function.BooleanSupplier;

/**
 * The picker's update notice: looks for a newer release (at most once a day, quietly when that fails too), shows what is
 * new in it, and on "Update" downloads and installs it (Updater). Plain system dialogs, as Licenses: touch and a
 * controller both work. UI thread only, apart from the work it hands to its own thread.
 */
final class UpdatePrompt {
    private static final String RESULT = "dev.lgpe.port.UPDATE_RESULT";

    private final Activity activity;
    private final BooleanSupplier idle;  // may a pop-up appear now (no game or setup starting or running)
    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private final AtomicBoolean cancel = new AtomicBoolean();
    private Updater.Release found;       // checked, not yet shown
    private AlertDialog dialog;
    private Intent confirm;              // the installer's question, until the app is in front to show it
    private boolean resumed, registered;

    private final BroadcastReceiver results = new BroadcastReceiver() {
        @Override
        public void onReceive(Context c, Intent in) {
            int status = in.getIntExtra(PackageInstaller.EXTRA_STATUS, PackageInstaller.STATUS_FAILURE);
            if (status == PackageInstaller.STATUS_PENDING_USER_ACTION) {
                confirm = in.getParcelableExtra(Intent.EXTRA_INTENT, Intent.class);
                showConfirm();
            } else if (status != PackageInstaller.STATUS_SUCCESS && status != PackageInstaller.STATUS_FAILURE_ABORTED) {
                // (success replaces the app, which ends it; aborted: the user said no)
                String why = in.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE);
                Log.w("lgpe", "updates: install failed " + status + " " + why);
                failed("Android could not install the update" + (why != null ? ":\n" + why : "."));
            }
        }
    };

    UpdatePrompt(Activity activity, BooleanSupplier idle) {
        this.activity = activity;
        this.idle = idle;
    }

    /** Once, from the activity's onCreate. */
    void check() {
        if (!Updater.due(activity)) return;
        Context app = activity.getApplicationContext();
        worker.execute(() -> {
            try {
                Updater.Release r = Updater.check(app);
                if (r == null) Updater.later(app);
                else activity.runOnUiThread(() -> {
                    found = r;
                    showFound();
                });
            } catch (IOException | RuntimeException e) {
                Log.i("lgpe", "updates: " + e);  // (offline, or no release to see)
                Updater.later(app);
            }
        });
    }

    void onResume() {
        resumed = true;
        showConfirm();
        showFound();
    }

    void onPause() { resumed = false; }

    void onDestroy() {
        cancel.set(true);
        worker.shutdown();
        if (registered) activity.unregisterReceiver(results);
        registered = false;
        if (dialog != null) dialog.dismiss();
    }

    /** (Not from the background: Android would not let it open.) */
    private void showConfirm() {
        if (confirm == null || !resumed || gone()) return;
        Intent ask = confirm;
        confirm = null;
        activity.startActivity(ask);
    }

    private boolean gone() { return activity.isDestroyed() || activity.isFinishing(); }

    private void showFound() {
        Updater.Release r = found;
        if (r == null || !resumed || gone() || !idle.getAsBoolean() || !Updater.enabled(activity)) return;
        found = null;
        String message = "You have " + BuildConfig.VERSION_NAME + ".\n\n"
                + (r.notes.isEmpty() ? "" : r.notes + "\n\n")
                + "Download: " + Math.max(1, r.apkSize >> 20) + " MB. Your saves are kept. Afterwards the game is checked "
                + "the next time you start it, which can take a while if its code has to be built again.";
        dialog = new AlertDialog.Builder(activity)
                .setTitle("Cerulean " + r.version + " is available")
                .setMessage(message)
                .setPositiveButton("Update", (d, w) -> download(r))
                .setNegativeButton("Later", (d, w) -> Updater.later(activity))
                .setNeutralButton("Skip this version", (d, w) -> Updater.skip(activity, r))
                .setOnCancelListener(d -> Updater.later(activity))
                .show();
    }

    private void download(Updater.Release r) {
        if (!idle.getAsBoolean()) return;
        cancel.set(false);
        ProgressBar bar = new ProgressBar(activity, null, android.R.attr.progressBarStyleHorizontal);
        bar.setMax(1000);
        int pad = (int) (24 * activity.getResources().getDisplayMetrics().density);
        bar.setPadding(pad, pad / 2, pad, 0);
        AlertDialog progress = new AlertDialog.Builder(activity)
                .setTitle("Downloading Cerulean " + r.version)
                .setView(bar)
                .setNegativeButton("Cancel", (d, w) -> cancel.set(true))
                .setOnCancelListener(d -> cancel.set(true))
                .show();
        progress.setCanceledOnTouchOutside(false);
        dialog = progress;
        Context app = activity.getApplicationContext();
        worker.execute(() -> {
            try {
                int[] shown = {-1};
                File apk = Updater.download(app, r, cancel, (done, total) -> {
                    int at = (int) (done * 1000 / total);
                    if (at == shown[0]) return;
                    shown[0] = at;
                    activity.runOnUiThread(() -> bar.setProgress(at));
                });
                if (apk == null) return;
                activity.runOnUiThread(() -> {
                    if (gone() || cancel.get()) return;
                    progress.dismiss();
                    install(apk);
                });
            } catch (IOException | RuntimeException e) {
                Log.w("lgpe", "updates: " + e);
                activity.runOnUiThread(() -> {
                    if (gone() || cancel.get()) return;
                    progress.dismiss();
                    failed(e.getMessage());
                });
            }
        });
    }

    private void install(File apk) {
        if (!registered) {
            activity.registerReceiver(results, new IntentFilter(RESULT), Context.RECEIVER_NOT_EXPORTED);
            registered = true;
        }
        Context app = activity.getApplicationContext();
        worker.execute(() -> {
            try {
                Updater.install(app, apk, RESULT);
            } catch (IOException | RuntimeException e) {
                Log.w("lgpe", "updates: " + e);
                activity.runOnUiThread(() -> failed(e.getMessage()));
            }
        });
    }

    private void failed(String why) {
        if (gone()) return;
        dialog = new AlertDialog.Builder(activity)
                .setTitle("Update not installed")
                .setMessage(why != null ? why : "Something went wrong. Try again later.")
                .setPositiveButton("Close", null)
                .show();
    }
}
