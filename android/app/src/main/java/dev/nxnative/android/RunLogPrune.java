package dev.nxnative.android;

import java.io.File;
import java.io.IOException;
import java.util.Arrays;

/**
 * Diagnostic build only (BuildConfig.NX_DIAG). Keeps the KEEP newest run logs and their digests.
 * A log is deleted only when ALL of these hold: it is not the run about to start; it was not written in the last QUIET_MS (a run
 * in progress is never touched); and it was shared (its ".shared" marker, written by LogProvider when another app opened it).
 * An unshared log is never deleted, so the only copy of a report is never lost. Its digest and marker are deleted with it.
 */
final class RunLogPrune {
    static final int KEEP = 5;
    static final long QUIET_MS = 120_000L;
    static final String SHARED = ".shared";

    private RunLogPrune() {}

    /** The marker LogProvider leaves when a log is opened for sharing. */
    static void markShared(File log) {
        try {
            new File(log.getPath() + SHARED).createNewFile();
        } catch (IOException | SecurityException e) {
            /* the marker is only a deletion guard: failing to write it keeps the log */
        }
    }

    /** Prunes the run-log folder; any failure leaves the files as they are. */
    static void prune(android.content.Context c, File current) {
        try {
            File ext = c.getExternalFilesDir(null);
            if (ext == null) return;
            File[] all = new File(ext, "logs").listFiles((d, n) -> n.endsWith(".log"));
            if (all == null || all.length <= KEEP) return;
            Arrays.sort(all, (a, b) -> Long.compare(b.lastModified(), a.lastModified()));
            long now = System.currentTimeMillis();
            for (int i = KEEP; i < all.length; i++) {
                File f = all[i];
                if (current != null && f.equals(current)) continue;
                if (now - f.lastModified() < QUIET_MS) continue;
                File marker = new File(f.getPath() + SHARED);
                if (!marker.isFile()) continue;
                String base = f.getName().substring(0, f.getName().length() - ".log".length());
                File digest = new File(f.getParentFile(), base + ".digest.txt");
                f.delete();
                digest.delete();
                marker.delete();
            }
        } catch (RuntimeException e) {
            /* never let the diagnostic build stop a game from starting */
        }
    }
}
