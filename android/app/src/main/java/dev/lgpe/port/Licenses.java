package dev.lgpe.port;

import android.app.Activity;
import android.app.AlertDialog;
import android.util.Log;
import android.widget.ArrayAdapter;
import android.widget.ListView;
import android.widget.Toast;

import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/**
 * The licenses the APK carries (assets/licenses/, put there by tools/android_kit.py): a list of the files, the notices
 * first, and the chosen file's text. Plain system dialogs, so the picker and the game's sidebar can both show them,
 * and touch and a controller both work.
 */
final class Licenses {
    private static final String DIR = "licenses", NOTICES = "NOTICES.md";

    static void show(Activity a) {
        List<String> files = new ArrayList<>();
        try {
            collect(a, "", files);
        } catch (IOException e) {
            failed(a, e);
            return;
        }
        files.sort(String.CASE_INSENSITIVE_ORDER);
        if (files.remove(NOTICES)) files.add(0, NOTICES);
        new AlertDialog.Builder(a)
                .setTitle("Licenses")
                .setItems(files.toArray(new String[0]), (d, i) -> showFile(a, files.get(i)))
                .setNegativeButton("Close", null)
                .show();
    }

    /** The files under assets/licenses/<under>, folders included (termux/). */
    private static void collect(Activity a, String under, List<String> out) throws IOException {
        String[] names = a.getAssets().list(under.isEmpty() ? DIR : DIR + "/" + under);
        if (names == null) return;
        for (String n : names) {
            String path = under.isEmpty() ? n : under + "/" + n;
            if (n.contains(".")) out.add(path);
            else collect(a, path, out);
        }
    }

    private static void showFile(Activity a, String name) {
        String text;
        try (InputStream in = a.getAssets().open(DIR + "/" + name)) {
            text = new String(in.readAllBytes(), StandardCharsets.UTF_8);
        } catch (IOException e) {
            failed(a, e);
            return;
        }
        // One row per paragraph: some files are hundreds of KB, and a list only lays out what is on screen (and
        // scrolls with a controller's d-pad).
        ListView list = new ListView(a);
        list.setAdapter(new ArrayAdapter<>(a, android.R.layout.simple_list_item_1, text.split("\r?\n\\s*\r?\n")));
        list.setDivider(null);
        new AlertDialog.Builder(a)
                .setTitle(name)
                .setView(list)
                .setNegativeButton("Back", (d, w) -> show(a))
                .setPositiveButton("Close", null)
                .show();
    }

    private static void failed(Activity a, IOException e) {
        Log.w("lgpe", "licenses: " + e);
        Toast.makeText(a, "The licenses could not be read.", Toast.LENGTH_LONG).show();
    }
}
