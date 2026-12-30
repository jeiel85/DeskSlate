package com.pocketnt.app;

import android.app.AlertDialog;
import android.content.ActivityNotFoundException;
import android.content.Context;
import android.net.Uri;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.util.Log;
import android.widget.Toast;

import java.io.File;
import java.io.IOException;

/**
 * Scans for viruses with Windows' own Defender, when the user asks for it. It is not in the Windows that Setup makes, but in the
 * image that was made from, and is added once somebody wants it. The scan is Windows' affair (shell/scan.cpp).
 */
final class Defender {
    static final int PICK = 3;  // the request code of the file chooser
    private static final long SIZE = 600_000_000L;  // twice what it takes: Defender copies its list of threats before it reads it
    private static final String PROGRAM = "Program Files/Windows Defender/MpCmdRun.exe";
    private static final String AGENT = "Windows/UUS/uusp.json";  // Defender's service does not start without what is there

    private static volatile boolean working, cancelled;
    private static volatile Process process;
    private static volatile int percent;

    private Defender() { }

    static void show(MainActivity a) {
        Kernel k = a.session.kernel;
        if (new File(k.root(), PROGRAM).isFile() && new File(k.root(), AGENT).isFile()) {
            String[] where = {"C:\\Users\\user", "C:\\"};
            CharSequence[] names = {MainActivity.twoLines(a.getString(R.string.scan_mine), where[0]),
                    MainActivity.twoLines(a.getString(R.string.scan_all), a.getString(R.string.scan_all_about))};
            new AlertDialog.Builder(a).setTitle(R.string.bar_scan).setItems(names, (d, i) -> a.launch("pntshell.exe\tscan\t" + where[i]))
                    .setNegativeButton(R.string.cancel, null).show();
            return;
        }
        if (working) {
            new AlertDialog.Builder(a).setTitle(R.string.bar_scan).setMessage(a.getString(R.string.add32_working, percent))
                    .setPositiveButton(R.string.next, null)
                    .setNegativeButton(R.string.add32_stop, (d, w) -> cancel()).show();
            return;
        }
        WindowsImage image = Programs32.installed(a);
        Uri here = image == null ? null : image.here(a);
        AlertDialog.Builder b = new AlertDialog.Builder(a).setTitle(R.string.bar_scan).setNegativeButton(R.string.later, null);
        if (here != null) b.setMessage(a.getString(R.string.scan_add, Programs32.gb(SIZE))).setPositiveButton(R.string.add32_add, (d, w) -> begin(a, here));
        else b.setMessage(a.getString(R.string.scan_pick, Programs32.gb(SIZE))).setPositiveButton(R.string.get_own_button, (d, w) -> pick(a));
        b.show();
    }

    /** Android shows an app only the files in Download that it has put there itself: not a copy from a computer. */
    private static void pick(MainActivity a) {
        try {
            a.startActivityForResult(Setup.chooser(), PICK);
        } catch (ActivityNotFoundException e) {
            Toast.makeText(a, R.string.error_no_chooser, Toast.LENGTH_LONG).show();
        }
    }

    /** The file the user chose. Whether it is of the Windows that is installed, `pntsetup` looks. */
    static void picked(MainActivity a, Uri file) {
        long size = WindowsImage.sizeOf(a, file);
        if (WindowsImage.ofSize(size) != null) begin(a, file);
        else Toast.makeText(a, size < 0 ? a.getString(R.string.error_open) : a.getString(R.string.error_other_file, WindowsImage.VERSION), Toast.LENGTH_LONG).show();
    }

    private static void cancel() {
        cancelled = true;
        Process p = process;
        if (p != null) p.destroy();
    }

    private static void begin(MainActivity a, Uri image) {
        Kernel k = a.session.kernel;
        Context ctx = a.getApplicationContext();
        long free = k.root().getUsableSpace();
        if (free < SIZE) {
            Toast.makeText(ctx, ctx.getString(R.string.error_space, Programs32.gb(SIZE), Programs32.gb(free)), Toast.LENGTH_LONG).show();
            return;
        }
        if (working) return;
        working = true;
        cancelled = false;
        percent = 0;
        Toast.makeText(ctx, R.string.scan_begins, Toast.LENGTH_LONG).show();
        new Thread(() -> {
            String said = null;
            try {
                add(ctx, k, image);
                said = ctx.getString(R.string.scan_added);
            } catch (InterruptedException e) {
                Log.i(Kernel.TAG, "Defender: stopped");
            } catch (IOException | RuntimeException e) {
                Log.i(Kernel.TAG, "Defender", e);
                said = ctx.getString(R.string.scan_failed, e.getMessage());
            }
            process = null;
            working = false;
            String s = said;
            if (s != null) new Handler(Looper.getMainLooper()).post(() -> Toast.makeText(ctx, s, Toast.LENGTH_LONG).show());
        }, "pocketnt-defender").start();
    }

    private static void add(Context ctx, Kernel k, Uri image) throws IOException, InterruptedException {
        File made = new File(ctx.getFilesDir(), "defender.new");  // what an earlier try left there is used
        if (!made.isDirectory() && !made.mkdirs()) throw new IOException("mkdir " + made);
        File program = new File(made, PROGRAM), aside = new File(made, "MpCmdRun.exe");
        try (ParcelFileDescriptor f = ctx.getContentResolver().openFileDescriptor(image, "r")) {
            if (f == null) throw new IOException(ctx.getString(R.string.error_open));
            String edition = Programs32.edition(Unpacker.run(ctx, f, Defender::wanted, null, "list", "-"));
            if (edition == null) throw new IOException(ctx.getString(R.string.program_broken));
            long[] total = {0};
            Unpacker.run(ctx, f, Defender::wanted, line -> {
                if (line.startsWith("total ")) total[0] = Long.parseLong(line.substring(6));
                else if (line.startsWith("done ") && total[0] > 0) percent = (int) (Long.parseLong(line.substring(5)) * 100 / total[0]);
            }, "add", "-", edition, made.getAbsolutePath(), "defender", k.root().getAbsolutePath());
        }
        if (!program.renameTo(aside)) throw new IOException("rename " + program);
        for (String top : new String[] {"Windows", "ProgramData", "Program Files"}) Programs32.move(new File(made, top), new File(k.root(), top));
        if (!aside.renameTo(new File(k.root(), PROGRAM))) throw new IOException("rename " + aside);  // now it counts
        Kernel.deleteTree(made);
    }

    private static boolean wanted(Process p) {
        process = p;
        return !cancelled;
    }
}
