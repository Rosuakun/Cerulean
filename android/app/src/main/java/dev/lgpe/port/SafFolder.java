package dev.lgpe.port;

import android.content.ContentResolver;
import android.database.Cursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.DocumentsContract;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * A folder picked with the system's document picker, as the native setup reads it (runtime/romfs_build.h FileSource,
 * runtime/platform/android_setup.c): it lists folders and opens files by their path in the picked folder, and the
 * setup's own code decides what in there is the game. Called from the native setup on its thread only.
 */
final class SafFolder {
    private final ContentResolver resolver;
    private final Uri tree;
    // document ids by path ("" = the picked folder); a folder's children are added when it is listed
    private final Map<String, String> ids = new HashMap<>();
    private final Map<String, Boolean> folders = new HashMap<>();

    SafFolder(ContentResolver resolver, Uri tree) {
        this.resolver = resolver;
        this.tree = tree;
        ids.put("", DocumentsContract.getTreeDocumentId(tree));
        folders.put("", true);
    }

    /** The entries of the folder rel: "d\t<name>" or "f\t<size>\t<name>"; null when it isn't a folder. */
    String[] list(String rel) {
        String id = ids.get(rel);
        if (id == null || !Boolean.TRUE.equals(folders.get(rel))) return null;
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, id);
        String[] cols = {DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                         DocumentsContract.Document.COLUMN_MIME_TYPE, DocumentsContract.Document.COLUMN_SIZE};
        List<String> out = new ArrayList<>();
        try (Cursor c = resolver.query(children, cols, null, null, null)) {
            if (c == null) return null;
            while (c.moveToNext()) {
                String child = c.getString(0), name = c.getString(1);
                if (child == null || name == null || name.isEmpty() || name.equals(".") || name.equals("..")
                    || name.indexOf('/') >= 0 || name.indexOf('\t') >= 0)
                    continue;
                boolean dir = DocumentsContract.Document.MIME_TYPE_DIR.equals(c.getString(2));
                String path = rel.isEmpty() ? name : rel + "/" + name;
                ids.put(path, child);
                folders.put(path, dir);
                out.add(dir ? "d\t" + name : "f\t" + (c.isNull(3) ? 0 : c.getLong(3)) + "\t" + name);
            }
        } catch (RuntimeException e) {
            android.util.Log.w("LGPE", "setup: can't list " + rel + ": " + e);
            return null;
        }
        return out.toArray(new String[0]);
    }

    /** The file rel, read-only: a descriptor the native side owns (and closes); -1 when it can't be opened. */
    int open(String rel) {
        String id = ids.get(rel);
        if (id == null || Boolean.TRUE.equals(folders.get(rel))) return -1;
        try {
            ParcelFileDescriptor pfd = resolver.openFileDescriptor(DocumentsContract.buildDocumentUriUsingTree(tree, id), "r");
            return pfd != null ? pfd.detachFd() : -1;
        } catch (Exception e) {
            android.util.Log.w("LGPE", "setup: can't open " + rel + ": " + e);
            return -1;
        }
    }
}
