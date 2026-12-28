package dev.portquarry.android;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.DownloadManager;
import android.content.ActivityNotFoundException;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.IntentFilter;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.res.ColorStateList;
import android.database.Cursor;
import android.graphics.Bitmap;
import android.graphics.Color;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.InsetDrawable;
import android.graphics.drawable.RippleDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.ParcelFileDescriptor;
import android.os.SystemClock;
import android.provider.OpenableColumns;
import android.provider.DocumentsContract;
import android.text.InputType;
import android.util.Log;
import android.view.Gravity;
import android.view.ContextThemeWrapper;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.UUID;
import java.util.zip.GZIPInputStream;
import java.util.zip.GZIPOutputStream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

import app.retrobox.InstallProgressBar;

/**
 * The iOS 6 guest engine host (vendored PortQuarry Android host), hosted
 * inside RetroBox's own guest window: ScreenActivity extends this class,
 * so the iOS guest runs in the same window, with the same chin key bar,
 * as an Android guest. There is no separate iOS activity or interface.
 * Android-guest mode delegates lifecycle to the subclass hooks below and
 * never starts the iOS engine.
 */
public abstract class IosGuestHost extends Activity {
    /** Intent extra naming the guest, as ScreenActivity.EXTRA_ID; "ios6" selects this host. */
    public static final String EXTRA_GUEST = "guest";
    public static final String IOS_GUEST_ID = "ios6";

    /** Chin key actions the guest window wires to its own key bar. */
    public interface IosKeyActions {
        void home();
        void power();
        void hostMenu();
        void leave();
    }

    /** The guest window builds its chin key bar (same bar as Android guests). */
    protected abstract View createGuestKeyBar(IosKeyActions actions);

    /** Busy/ready state for the window to enable or dim its home and host-menu keys. */
    protected abstract void onIosControlsChanged(boolean busy, boolean ready);

    /** Android-guest mode lifecycle, delegated when this window shows an Android guest. */
    protected abstract void onCreateAndroidGuest(Bundle state);
    protected abstract void onActivityResultAndroidGuest(int request, int result, Intent data);

    /** Whether the iOS guest is running, for the system list card (same shape as Android guests). */
    public static volatile boolean guestRunning;
    private static volatile IosGuestHost activeInstance;

    /** Power off from the system list: close the guest and its window. */
    public static void stopGuest() {
        IosGuestHost host = activeInstance;
        guestRunning = false;
        if (host == null) return;
        host.worker.post(host::closeGuest);
        host.runOnUiThread(() -> {
            host.running = false;
            host.booting = false;
            host.bootRevealing = false;
            host.bootView.hideBoot();
            host.screen.clear();
            host.updateControls("");
            host.finish();
        });
    }

    /** Progress for native-image export on the settings page; pct null = indeterminate. */
    public interface TransferProgress {
        void update(String label, Integer pct);
    }

    /**
     * Packs the installed iOS root file system back into an IPSW-shaped
     * archive for the guest settings page. The guest must be stopped.
     * Not Apple-signed and not restorable onto real hardware; importing
     * it back here rebuilds the guest.
     */
    public static String exportIpsw(android.content.Context context, Uri destination)
            throws IOException {
        return exportIpsw(context, destination, null);
    }

    public static String exportIpsw(android.content.Context context, Uri destination,
                                    TransferProgress progress) throws IOException {
        if (guestRunning) throw new IOException("guest is running");
        String name = context.getSharedPreferences("portquarry", MODE_PRIVATE)
            .getString(FIRMWARE_KEY, "");
        File root = new File(context.getFilesDir(), name);
        if (!name.matches("firmware-[0-9a-f-]{36}") || !root.isDirectory())
            throw new IOException("no iOS firmware is installed");
        File staged = File.createTempFile("retrobox-ipsw-", ".ipsw", context.getCacheDir());
        try {
            if (progress != null) progress.update("打包映像…", null);
            String summary = NativeRuntime.nativeExportIpsw(
                root.getAbsolutePath(), staged.getAbsolutePath(),
                context.getCacheDir().getAbsolutePath());
            try (InputStream input = new FileInputStream(staged);
                 OutputStream output = context.getContentResolver()
                     .openOutputStream(destination, "wt")) {
                if (output == null) throw new IOException("無法寫入所選檔案");
                copyStream(input, output, staged.length(), progress, "寫入映像檔…");
            }
            return summary;
        } catch (IOException | RuntimeException error) {
            try {
                DocumentsContract.deleteDocument(context.getContentResolver(), destination);
            } catch (Exception ignored) { }
            throw error;
        } finally {
            if (staged.exists() && !staged.delete()) {
                Log.w(TAG, "Unable to remove the temporary IPSW");
            }
        }
    }

    private static final String BACKUP_MARKER = "retrobox-ios-backup.txt";
    private static final String BACKUP_SYSTEM = "system.tar.gz";
    private static final String BACKUP_DATA = "data.tar.gz";

    /** Backs the guest up to a folder, same shape as an Android guest:
     *  plain files in the folder (system.tar.gz, plus data.tar.gz with
     *  records and imported apps when includeData). Guest must be stopped. */
    public static int backupToFolder(Context context, Uri tree, boolean includeData,
                                     TransferProgress progress) throws IOException {
        if (guestRunning) throw new IOException("guest is running");
        File files = context.getFilesDir();
        String name = context.getSharedPreferences("portquarry", MODE_PRIVATE)
            .getString(FIRMWARE_KEY, "");
        File system = new File(files, name);
        if (!name.matches("firmware-[0-9a-f-]{36}") || !system.isDirectory())
            throw new IOException("no iOS firmware is installed");
        List<File[]> dataRoots = new ArrayList<>();
        if (includeData) {
            for (String dir : new String[] {"ios6-data", "Documents"}) {
                File root = new File(files, dir);
                if (root.isDirectory()) dataRoots.add(new File[] {root, root});
            }
        }
        long total = Math.max(1, treeBytes(system) +
            dataRoots.stream().mapToLong(r -> treeBytes(r[0])).sum());
        long[] done = {0};
        int count = 0;
        writeTreeFile(context, tree, BACKUP_SYSTEM, out -> {
            try (GZIPOutputStream gz = new GZIPOutputStream(out)) {
                tarWrite(gz, system, "", total, done, progress, "備份到資料夾…");
                gz.write(new byte[1024]);
            }
        });
        count++;
        if (includeData) {
            writeTreeFile(context, tree, BACKUP_DATA, out -> {
                try (GZIPOutputStream gz = new GZIPOutputStream(out)) {
                    for (File[] root : dataRoots)
                        tarWrite(gz, root[0], root[0].getName(), total, done,
                            progress, "備份到資料夾…");
                    gz.write(new byte[1024]);
                }
            });
            count++;
        }
        String marker = "RetroBox iOS guest backup\nformat=1\nincludeData="
            + includeData + "\n";
        writeTreeFile(context, tree, BACKUP_MARKER,
            out -> out.write(marker.getBytes(StandardCharsets.UTF_8)));
        return count + 1;
    }

    /** Restores a folder backup. Everything is staged and checked first;
     *  a bad folder leaves the current guest untouched. */
    public static void restoreFromFolder(Context context, Uri tree,
                                         TransferProgress progress) throws IOException {
        if (guestRunning) throw new IOException("guest is running");
        Map<String, Uri> entries = treeChildren(context, tree);
        if (!entries.containsKey(BACKUP_MARKER) || !entries.containsKey(BACKUP_SYSTEM))
            throw new IOException("所選資料夾不是 iOS 客體備份");
        File files = context.getFilesDir();
        String stamp = UUID.randomUUID().toString();
        File stagedSystem = new File(files, ".ios-restore-system-" + stamp);
        File stagedData = new File(files, ".ios-restore-data-" + stamp);
        try {
            if (progress != null) progress.update("從資料夾還原…", null);
            extractTreeFile(context, entries.get(BACKUP_SYSTEM), stagedSystem,
                progress, "從資料夾還原…");
            if (!new File(stagedSystem, "System/Library").isDirectory())
                throw new IOException("備份裡沒有 iOS 系統");
            boolean hasData = entries.containsKey(BACKUP_DATA);
            if (hasData) {
                extractTreeFile(context, entries.get(BACKUP_DATA), stagedData,
                    progress, "從資料夾還原…");
                if (!new File(stagedData, "ios6-data").isDirectory()
                        && !new File(stagedData, "Documents").isDirectory())
                    throw new IOException("備份裡沒有客體資料");
            }
            // Checked: swap in. Old trees are removed only after the new
            // system is registered.
            String generation = "firmware-" + UUID.randomUUID();
            File destination = new File(files, generation);
            if (!stagedSystem.renameTo(destination))
                throw new IOException("無法還原 iOS 系統");
            SharedPreferences prefs =
                context.getSharedPreferences("portquarry", MODE_PRIVATE);
            String previous = prefs.getString(FIRMWARE_KEY, "");
            if (!prefs.edit().putString(FIRMWARE_KEY, generation).commit()) {
                deleteTree(destination);
                throw new IOException("無法選用還原的系統");
            }
            if (previous.matches("firmware-[0-9a-f-]{36}"))
                deleteTree(new File(files, previous));
            if (hasData) {
                for (String dir : new String[] {"ios6-data", "Documents"}) {
                    File fresh = new File(stagedData, dir);
                    if (!fresh.isDirectory()) continue;
                    File current = new File(files, dir);
                    File trash = new File(files, ".ios-restore-old-" + dir + "-" + stamp);
                    if (current.exists() && !current.renameTo(trash))
                        throw new IOException("無法還原客體資料");
                    if (!fresh.renameTo(current)) {
                        if (trash.exists()) trash.renameTo(current);
                        throw new IOException("無法還原客體資料");
                    }
                    deleteTree(trash);
                }
            }
        } finally {
            if (stagedSystem.exists()) deleteTree(stagedSystem);
            if (stagedData.exists()) deleteTree(stagedData);
        }
    }

    private interface TreeWriter { void write(OutputStream out) throws IOException; }

    private static Map<String, Uri> treeChildren(Context context, Uri tree)
            throws IOException {
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(
            tree, DocumentsContract.getTreeDocumentId(tree));
        Map<String, Uri> out = new HashMap<>();
        try (Cursor cursor = context.getContentResolver().query(children,
                new String[] {DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                    DocumentsContract.Document.COLUMN_DISPLAY_NAME},
                null, null, null)) {
            if (cursor == null) throw new IOException("無法讀取所選資料夾");
            while (cursor.moveToNext()) {
                out.put(cursor.getString(1), DocumentsContract
                    .buildDocumentUriUsingTree(tree, cursor.getString(0)));
            }
        }
        return out;
    }

    private static void writeTreeFile(Context context, Uri tree, String name,
                                      TreeWriter writer) throws IOException {
        Uri old = treeChildren(context, tree).get(name);
        if (old != null) DocumentsContract.deleteDocument(
            context.getContentResolver(), old);
        Uri parent = DocumentsContract.buildDocumentUriUsingTree(
            tree, DocumentsContract.getTreeDocumentId(tree));
        Uri doc = DocumentsContract.createDocument(context.getContentResolver(),
            parent, "application/octet-stream", name);
        if (doc == null) throw new IOException("無法建立 " + name);
        try (OutputStream out = context.getContentResolver().openOutputStream(doc, "wt")) {
            if (out == null) throw new IOException("無法寫入 " + name);
            writer.write(out);
        } catch (IOException | RuntimeException error) {
            try {
                DocumentsContract.deleteDocument(context.getContentResolver(), doc);
            } catch (Exception ignored) { }
            throw error;
        }
    }

    private static void extractTreeFile(Context context, Uri doc, File dest,
                                        TransferProgress progress, String label)
            throws IOException {
        long total = -1;
        try (Cursor cursor = context.getContentResolver().query(doc,
                new String[] {OpenableColumns.SIZE}, null, null, null)) {
            if (cursor != null && cursor.moveToFirst() && !cursor.isNull(0))
                total = cursor.getLong(0);
        }
        try (InputStream raw = context.getContentResolver().openInputStream(doc)) {
            if (raw == null) throw new IOException("無法讀取備份檔案");
            long[] read = {0};
            int[] lastPct = {-1};
            final long totalBytes = total;
            InputStream counting = new java.io.FilterInputStream(raw) {
                @Override public int read(byte[] b, int off, int len) throws IOException {
                    int n = super.read(b, off, len);
                    if (n > 0) {
                        read[0] += n;
                        if (progress != null && totalBytes > 0) {
                            int pct = (int) Math.min(100, read[0] * 100 / totalBytes);
                            if (pct != lastPct[0]) {
                                lastPct[0] = pct;
                                progress.update(label + " " + pct + "%", pct);
                            }
                        }
                    }
                    return n;
                }
            };
            try (GZIPInputStream gz = new GZIPInputStream(counting)) {
                tarExtract(gz, dest);
            }
        }
    }

    private static long treeBytes(File root) {
        try {
            android.system.StructStat info =
                android.system.Os.lstat(root.getAbsolutePath());
            if (android.system.OsConstants.S_ISREG(info.st_mode)) return info.st_size;
            if (!android.system.OsConstants.S_ISDIR(info.st_mode)) return 0;
        } catch (Exception e) {
            return 0;
        }
        long total = 0;
        File[] children = root.listFiles();
        if (children != null) for (File child : children) total += treeBytes(child);
        return total;
    }

    /** ustar writer: keeps symlinks and modes, no private format. */
    private static void tarWrite(OutputStream out, File file, String path, long total,
                                 long[] done, TransferProgress progress, String label)
            throws IOException {
        android.system.StructStat info;
        try {
            info = android.system.Os.lstat(file.getAbsolutePath());
        } catch (Exception e) {
            throw new IOException("無法讀取 " + file.getName(), e);
        }
        boolean dir = android.system.OsConstants.S_ISDIR(info.st_mode);
        boolean link = android.system.OsConstants.S_ISLNK(info.st_mode);
        if (!path.isEmpty()) {
            String linkName = "";
            if (link) {
                try {
                    linkName = android.system.Os.readlink(file.getAbsolutePath());
                } catch (Exception e) {
                    throw new IOException("無法讀取連結 " + path, e);
                }
            }
            long size = dir || link ? 0 : info.st_size;
            tarHeader(out, dir ? path + "/" : path, info.st_mode & 07777, size,
                dir ? '5' : link ? '2' : '0', linkName, info.st_mtime);
            if (!dir && !link) {
                try (InputStream in = new FileInputStream(file)) {
                    byte[] buffer = new byte[65536];
                    long copied = 0;
                    for (int n; (n = in.read(buffer)) != -1; ) {
                        out.write(buffer, 0, n);
                        copied += n;
                        done[0] += n;
                        if (progress != null) {
                            int pct = (int) Math.min(100, done[0] * 100 / total);
                            progress.update(label + " " + pct + "%", pct);
                        }
                    }
                    if (copied != size) throw new IOException("備份時檔案變了：" + path);
                }
                long pad = (512 - size % 512) % 512;
                if (pad > 0) out.write(new byte[(int) pad]);
            }
        }
        if (dir) {
            File[] children = file.listFiles();
            if (children != null) {
                java.util.Arrays.sort(children,
                    java.util.Comparator.comparing(File::getName));
                for (File child : children) {
                    tarWrite(out, child,
                        path.isEmpty() ? child.getName() : path + "/" + child.getName(),
                        total, done, progress, label);
                }
            }
        }
    }

    private static void tarHeader(OutputStream out, String path, int mode, long size,
                                  char type, String linkName, long mtime)
            throws IOException {
        byte[] name = path.getBytes(StandardCharsets.UTF_8);
        byte[] link = linkName.getBytes(StandardCharsets.UTF_8);
        if (link.length > 100) throw new IOException("連結路徑太長：" + path);
        String prefix = "";
        if (name.length > 100) {
            int split = -1;
            for (int i = 0; i < path.length(); i++) {
                if (path.charAt(i) != '/') continue;
                String head = path.substring(0, i);
                String tail = path.substring(i + 1);
                if (head.getBytes(StandardCharsets.UTF_8).length <= 155
                        && tail.getBytes(StandardCharsets.UTF_8).length <= 100)
                    split = i;
            }
            if (split < 0) throw new IOException("路徑太長：" + path);
            prefix = path.substring(0, split);
            name = path.substring(split + 1).getBytes(StandardCharsets.UTF_8);
        }
        byte[] header = new byte[512];
        System.arraycopy(name, 0, header, 0, name.length);
        tarOctal(header, 100, 8, mode);
        tarOctal(header, 108, 8, 0);
        tarOctal(header, 116, 8, 0);
        tarOctal(header, 124, 12, size);
        tarOctal(header, 136, 12, mtime);
        java.util.Arrays.fill(header, 148, 156, (byte) ' ');
        header[156] = (byte) type;
        System.arraycopy(link, 0, header, 157, link.length);
        System.arraycopy("ustar\0".getBytes(StandardCharsets.UTF_8), 0, header, 257, 6);
        System.arraycopy("00".getBytes(StandardCharsets.UTF_8), 0, header, 263, 2);
        byte[] pre = prefix.getBytes(StandardCharsets.UTF_8);
        System.arraycopy(pre, 0, header, 345, pre.length);
        long sum = 0;
        for (byte b : header) sum += b & 0xff;
        String check = String.format(Locale.US, "%06o\0 ", sum);
        System.arraycopy(check.getBytes(StandardCharsets.UTF_8), 0, header, 148, 8);
        out.write(header);
    }

    private static void tarOctal(byte[] header, int offset, int length, long value) {
        String text = String.format(Locale.US, "%0" + (length - 1) + "o", value);
        byte[] bytes = text.getBytes(StandardCharsets.UTF_8);
        System.arraycopy(bytes, 0, header, offset, Math.min(bytes.length, length - 1));
    }

    private static void tarExtract(InputStream in, File dest) throws IOException {
        dest.mkdirs();
        String destPath = dest.getCanonicalPath();
        byte[] header = new byte[512];
        while (true) {
            int got = readFully(in, header);
            if (got == 0) return;
            if (got < 512) throw new IOException("備份檔案損壞");
            boolean empty = true;
            for (byte b : header) if (b != 0) { empty = false; break; }
            if (empty) return;
            String name = tarText(header, 0, 100);
            String prefix = tarText(header, 345, 155);
            if (!prefix.isEmpty()) name = prefix + "/" + name;
            long size = tarNumber(header, 124, 12);
            int mode = (int) tarNumber(header, 100, 8);
            char type = (char) header[156];
            String linkName = tarText(header, 157, 100);
            File target = new File(dest, name);
            if (!target.getCanonicalPath().startsWith(destPath + File.separator))
                throw new IOException("備份路徑不安全：" + name);
            if (type == '5') {
                target.mkdirs();
            } else if (type == '2') {
                if (target.getParentFile() != null) target.getParentFile().mkdirs();
                if (target.exists()) deleteTree(target);
                try {
                    android.system.Os.symlink(linkName, target.getAbsolutePath());
                } catch (Exception e) {
                    throw new IOException("無法還原連結 " + name, e);
                }
            } else if (type == '0' || type == 0) {
                if (target.getParentFile() != null) target.getParentFile().mkdirs();
                try (OutputStream out = new FileOutputStream(target)) {
                    byte[] buffer = new byte[65536];
                    long left = size;
                    while (left > 0) {
                        int n = in.read(buffer, 0, (int) Math.min(buffer.length, left));
                        if (n < 0) throw new IOException("備份檔案損壞");
                        out.write(buffer, 0, n);
                        left -= n;
                    }
                }
                try {
                    android.system.Os.chmod(target.getAbsolutePath(),
                        mode == 0 ? 0644 : mode);
                } catch (Exception ignored) { }
            } else {
                throw new IOException("備份含不支援的檔案類型：" + name);
            }
            long pad = (512 - size % 512) % 512;
            if (type != '0' && type != 0) pad = (512 - size % 512) % 512;
            skipFully(in, (type == '0' || type == 0) ? pad : size + pad);
        }
    }

    private static String tarText(byte[] header, int offset, int length) {
        int end = offset;
        while (end < offset + length && header[end] != 0) end++;
        return new String(header, offset, end - offset, StandardCharsets.UTF_8);
    }

    private static long tarNumber(byte[] header, int offset, int length)
            throws IOException {
        String text = new String(header, offset, length, StandardCharsets.UTF_8)
            .trim().replace("\0", "");
        if (text.isEmpty()) return 0;
        try {
            return Long.parseLong(text, 8);
        } catch (NumberFormatException e) {
            throw new IOException("備份檔案損壞", e);
        }
    }

    private static int readFully(InputStream in, byte[] buffer) throws IOException {
        int done = 0;
        while (done < buffer.length) {
            int n = in.read(buffer, done, buffer.length - done);
            if (n < 0) break;
            done += n;
        }
        return done;
    }

    private static void skipFully(InputStream in, long count) throws IOException {
        byte[] buffer = new byte[65536];
        while (count > 0) {
            int n = in.read(buffer, 0, (int) Math.min(buffer.length, count));
            if (n < 0) throw new IOException("備份檔案損壞");
            count -= n;
        }
    }

    protected final boolean iosMode() {
        return IOS_GUEST_ID.equals(getIntent().getStringExtra(EXTRA_GUEST));
    }

    private static final String TAG = "RetroBoxIos";
    private static final int OPEN_ARCHIVE = 1;
    private static final int OPEN_IPA = 2;
    private static final int ADD_IPA = 3;
    private static final int EXPORT_LOG = 4;
    private static final String FIRMWARE_KEY = "firmware";
    private static final int PIXEL_WIDTH = 640;
    private static final int PIXEL_HEIGHT = 960;
    static final int GUEST_WIDTH = 320;
    static final int GUEST_HEIGHT = 480;
    // RetroBox dark palette. applyPalette() sets these before any view uses them.
    private boolean darkAppearance;
    private int BACKGROUND;
    private int SURFACE;
    private int SCREEN;
    private int EDGE;
    private int TEXT;
    private int MUTED;
    private int ACCENT;
    private int ERROR;
    private int RIPPLE;
    private int ICON_RIPPLE;
    private int ICON;
    private int WARNING;
    private static final long FRAME_INTERVAL_NS = 1_000_000_000L / 60;
    // "adb shell setprop log.tag.RetroBoxIosTouch VERBOSE" logs touches and changed frames from the next resume.
    private static final String TOUCH_TAG = "RetroBoxIosTouch";

    private final HandlerThread guestThread = new HandlerThread("RetroBox guest");
    private final Runnable tick = this::renderNext;
    private final Runnable checkDownload = this::checkFirmwareDownload;
    private final Handler main = new Handler(android.os.Looper.getMainLooper());
    private final Object frameLock = new Object();
    private int[] renderPixels = new int[PIXEL_WIDTH * PIXEL_HEIGHT];
    private int[] presentPixels = new int[PIXEL_WIDTH * PIXEL_HEIGHT];
    private boolean framePending;
    private boolean firstFramePending;
    private long frameDeadline;
    private Handler worker;
    private CameraFeed camera;
    private MotionFeed motion;
    /** Passes the battery to the guest's status bar. The first report arrives on registering. */
    private final BroadcastReceiver battery = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            int level = intent.getIntExtra(android.os.BatteryManager.EXTRA_LEVEL, -1);
            int scale = intent.getIntExtra(android.os.BatteryManager.EXTRA_SCALE, -1);
            int status = intent.getIntExtra(android.os.BatteryManager.EXTRA_STATUS, -1);
            int plugged = intent.getIntExtra(android.os.BatteryManager.EXTRA_PLUGGED, 0);
            if (level < 0 || scale <= 0) return;
            // 0 unplugged, 1 charging, 2 full on external power, as iOS 6's status bar has them.
            int state = plugged == 0 ? 0 : status == android.os.BatteryManager.BATTERY_STATUS_FULL ? 2 : 1;
            NativeRuntime.nativeBattery(Math.round(level * 100f / scale), state);
        }
    };
    private SharedPreferences preferences;
    private FirmwareDownload firmwareDownload;
    private ScreenView screen;
    private BootView bootView;
    /** The logo replaces the placeholder while the VM starts. */
    private boolean booting;
    /** The boot logo is fading into the first frame. */
    private boolean bootRevealing;
    private LinearLayout placeholder;
    private TextView placeholderTitle;
    private TextView placeholderDetails;
    private Button placeholderAction;
    private LinearLayout firmwareChoices;
    private Button cancelDownload;
    private ProgressBar progress;
    private View sleepCover;
    private boolean sleeping;
    private boolean foreground;
    private boolean guestOpen;
    /** Worker thread. The blocked network attempts seen so far, and whether the user was told, once per launch. */
    private static long blockedNetworkAttempts;
    private static boolean toldAboutNetwork;
    /** Whether the open guest is the Home screen; read and written on the guest thread. */
    private boolean homeRunning;
    private boolean busy;
    /** Unified install/import progress bar above the chin bar (same as Android guests). */
    private InstallProgressBar installBar;
    private volatile boolean installCancelled;
    private volatile boolean installingApp;
    private boolean waitingForDownload;
    private boolean destroyed;
    private boolean running;
    /** Whether the iOS 6 app in front turned off its idle timer; read and written on the guest thread. */
    private boolean guestWantsScreenOn;
    /** Why the screen stays on, read and written on the UI thread. */
    private boolean screenOnForDownload;
    private boolean screenOnForGuest;

    @Override
    public void onCreate(Bundle state) {
        if (!iosMode()) {
            super.onCreate(state);
            onCreateAndroidGuest(state);
            return;
        }
        preferences = getSharedPreferences("portquarry", MODE_PRIVATE);
        applyPalette(true);
        setTheme(themeFor(true));
        super.onCreate(state);
        NativeRuntime.nativeSetWindowServer(true);
        File crashReport = DiagnosticLog.startCrashRecord(this, diagnosticDetails());
        if (preferences.getBoolean(DiagnosticLog.ENABLED_KEY, false)) DiagnosticLog.start(this, diagnosticDetails());
        if (crashReport != null) offerCrashReport();
        // For checking the crash record on a device: --es pq_crash_test panic, or signal.
        String crashTest = getIntent().getStringExtra("pq_crash_test");
        if (crashTest != null) {
            new Handler(getMainLooper()).postDelayed(() -> NativeRuntime.nativeCrashTest(crashTest), 10_000);
        }
        activeInstance = this;
        firmwareDownload = new FirmwareDownload(this, preferences);
        guestThread.start();
        worker = new Handler(guestThread.getLooper());
        camera = new CameraFeed(this, worker);
        motion = new MotionFeed(this, worker);
        if (Build.VERSION.SDK_INT >= 33) {
            registerReceiver(battery, new IntentFilter(Intent.ACTION_BATTERY_CHANGED), null, worker,
                    Context.RECEIVER_NOT_EXPORTED);
        } else {
            registerReceiver(battery, new IntentFilter(Intent.ACTION_BATTERY_CHANGED), null, worker);
        }
        buildMainLayout();
        updateControls("");
        worker.post(this::pruneUnusedFirmware);
        // RetroBox import: an .ipsw chosen in the guest list arrives as intent data.
        android.net.Uri importUri = getIntent() != null ? getIntent().getData() : null;
        if (importUri != null) {
            setIntent(new Intent());
            lookUpRootKey(importUri, false);
        } else if (firmwareDownload.active()) checkFirmwareDownload();
        else if (firmwareRoot() != null) openHome();
    }

    /**
     * Builds the guest screen in the same shape as an Android guest in
     * RetroBox: the display fills the screen on black, with the chin key
     * bar underneath. No phone frame, no gear, no round Home button.
     * Also used after changing the appearance.
     */
    private void buildMainLayout() {
        LinearLayout layout = new LinearLayout(this);
        layout.setOrientation(LinearLayout.VERTICAL);
        layout.setBackgroundColor(Color.BLACK);
        if (Build.VERSION.SDK_INT >= 30) {
            layout.setOnApplyWindowInsetsListener((view, windowInsets) -> {
                android.graphics.Insets bars = windowInsets.getInsets(WindowInsets.Type.systemBars()
                    | WindowInsets.Type.displayCutout());
                view.setPadding(bars.left, bars.top, bars.right, bars.bottom);
                return windowInsets;
            });
        } else {
            getWindow().addFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN);
        }
        FrameLayout stage = new FrameLayout(this);
        stage.setBackgroundColor(Color.BLACK);
        screen = new ScreenView();
        stage.addView(screen, new FrameLayout.LayoutParams(-1, -1));
        stage.addView(makePlaceholder(), new FrameLayout.LayoutParams(-1, -1));
        bootView = new BootView(this);
        stage.addView(bootView, new FrameLayout.LayoutParams(-1, -1));
        sleepCover = new View(this);
        sleepCover.setBackgroundColor(Color.BLACK);
        sleepCover.setVisibility(View.GONE);
        stage.addView(sleepCover, new FrameLayout.LayoutParams(-1, -1));
        layout.addView(stage, new LinearLayout.LayoutParams(-1, 0, 1));
        installBar = new InstallProgressBar(this);
        installBar.setBackgroundColor(Color.BLACK);
        layout.addView(installBar, new LinearLayout.LayoutParams(-1, -2));
        layout.addView(createGuestKeyBar(new IosKeyActions() {
            @Override public void home() { returnHome(); }
            @Override public void power() { toggleSleep(); }
            @Override public void hostMenu() { showHostMenu(); }
            @Override public void leave() { leaveToList(); }
        }), new LinearLayout.LayoutParams(-1, dp(52)));
        setContentView(layout);
        if (Build.VERSION.SDK_INT >= 30 && getWindow().getInsetsController() != null) {
            getWindow().getInsetsController().hide(WindowInsets.Type.statusBars());
        }
    }

    /** Unified progress: real percent when a total is known, indeterminate otherwise. */
    private void showInstall(String text, Integer pct, boolean cancellable) {
        if (installBar != null) installBar.show(text, pct, cancellable,
            () -> installCancelled = true);
    }

    private void finishInstall(boolean ok, String message) {
        if (installBar != null && installBar.getShowing()) installBar.finish(ok, message);
    }

    private long uriSize(Uri uri) {
        try (Cursor cursor = getContentResolver().query(uri,
                new String[] {OpenableColumns.SIZE}, null, null, null)) {
            if (cursor != null && cursor.moveToFirst() && !cursor.isNull(0))
                return cursor.getLong(0);
        } catch (RuntimeException ignored) { }
        return -1;
    }

    /** Copies with the unified bar advancing by real bytes, mapped into [fromPct, toPct]. */
    private void copyWithProgress(InputStream source, File archive, String label,
                                  long total, int fromPct, int toPct, boolean cancellable)
            throws IOException {
        if (source == null) throw new IOException("無法讀取所選檔案");
        long done = 0;
        int lastPct = -1;
        try (InputStream input = source; FileOutputStream output = new FileOutputStream(archive)) {
            byte[] buffer = new byte[65536];
            for (int length; (length = input.read(buffer)) != -1; ) {
                if (cancellable && installCancelled)
                    throw new IOException("已取消，沒有安裝");
                output.write(buffer, 0, length);
                done += length;
                int pct = total > 0 ? (int) (done * 100 / total) : -1;
                if (pct != lastPct) {
                    lastPct = pct;
                    if (pct >= 0) showInstall(label + " " + pct + "%",
                        fromPct + pct * (toPct - fromPct) / 100, cancellable);
                    else showInstall(label + " " + (done / 1048576.0) + " MB",
                        null, cancellable);
                }
            }
        }
    }


    /**
     * Power key, as on the phone: pressing it while unlocked locks the guest
     * (SpringBoard hears the lock button and puts its lock screen up) and
     * blanks the display; pressing it again wakes the guest to that lock
     * screen, and sliding unlocks back to the desktop. The black cover is
     * only the blanked display, never the lock itself.
     */
    private void toggleSleep() {
        if (!running || busy) return;
        sleeping = !sleeping;
        sleepCover.setVisibility(sleeping ? View.VISIBLE : View.GONE);
        DiagnosticLog.write(sleeping ? "Lock button: locking guest" : "Lock button: waking guest");
        if (sleeping) {
            screen.cancelTouch();
            worker.post(() -> {
                if (guestOpen) {
                    NativeRuntime.nativePressLockButton();
                    NativeRuntime.nativeSetSound(false);
                    // SpringBoard is never an app in the background on a
                    // phone: the lock press itself drives its lock screen.
                    // Telling it it backgrounded (nativeSetForeground(false))
                    // left it suspended with a black frame and the wake
                    // press went nowhere -- the screen stayed stuck black.
                    // The cover plus stopping the tick below is the sleep.
                    // Let the guest take the lock press and draw its lock
                    // screen under the cover, then stop advancing it until
                    // the next press wakes it.
                    scheduleFrame(0);
                    worker.postDelayed(() -> {
                        if (sleeping) worker.removeCallbacks(tick);
                    }, 800);
                }
            });
        } else {
            worker.post(() -> {
                if (guestOpen) {
                    NativeRuntime.nativePressLockButton();
                    NativeRuntime.nativeSetSound(true);
                    scheduleFrame(0);
                }
            });
        }
    }

    private LinearLayout makePlaceholder() {
        placeholder = new LinearLayout(this);
        placeholder.setOrientation(LinearLayout.VERTICAL);
        placeholder.setGravity(Gravity.CENTER);
        placeholder.setBackgroundColor(SCREEN);
        placeholder.setPadding(dp(24), dp(10), dp(24), dp(10));
        placeholderTitle = text(22, TEXT, true);
        placeholderTitle.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams titlePosition = new LinearLayout.LayoutParams(-1, -2);
        titlePosition.topMargin = dp(12);
        placeholder.addView(placeholderTitle, titlePosition);

        placeholderDetails = text(14, MUTED, false);
        placeholderDetails.setGravity(Gravity.CENTER);
        placeholderDetails.setLineSpacing(dp(3), 1f);
        placeholderDetails.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
        LinearLayout.LayoutParams detailsPosition = new LinearLayout.LayoutParams(-1, -2);
        detailsPosition.topMargin = dp(6);
        placeholder.addView(placeholderDetails, detailsPosition);

        firmwareChoices = new LinearLayout(this);
        firmwareChoices.setOrientation(LinearLayout.VERTICAL);
        firmwareChoices.setGravity(Gravity.CENTER_HORIZONTAL);
        addAction(firmwareChoices, "下載 iOS 6.0", null, view -> downloadFirmware());
        addAction(firmwareChoices, "選擇檔案", QuarryIcon.Shape.FOLDER, view -> pickArchive());
        addAction(firmwareChoices, "複製連結", null, view -> copyLink("iOS 6 韌體", FirmwareDownload.SOURCE));
        addAction(firmwareChoices, "在瀏覽器開啟", null, view -> openLink(FirmwareDownload.SOURCE));
        placeholder.addView(firmwareChoices, new LinearLayout.LayoutParams(-1, -2));

        placeholderAction = action("開啟 iOS 6", null, view -> openHome());
        placeholderAction.setPadding(dp(20), 0, dp(20), 0);
        LinearLayout.LayoutParams buttonPosition = new LinearLayout.LayoutParams(-2, dp(48));
        buttonPosition.topMargin = dp(18);
        placeholder.addView(placeholderAction, buttonPosition);

        progress = new ProgressBar(this);
        progress.setIndeterminateTintList(ColorStateList.valueOf(ACCENT));
        LinearLayout.LayoutParams progressPosition = new LinearLayout.LayoutParams(dp(30), dp(30));
        progressPosition.topMargin = dp(15);
        placeholder.addView(progress, progressPosition);
        cancelDownload = addAction(placeholder, "取消下載", null, view -> {
            if (installBar != null) installBar.hide();
            main.removeCallbacks(checkDownload);
            keepScreenOnForDownload(false);
            firmwareDownload.clear();
            waitingForDownload = false;
            busy = false;
            updateControls("");
        });
        return placeholder;
    }

    private TextView text(float size, int color, boolean medium) {
        TextView view = new TextView(this);
        view.setTextSize(size);
        view.setTextColor(color);
        view.setFontFeatureSettings("kern");
        if (medium) view.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        return view;
    }

    private Button action(String title, QuarryIcon.Shape shape, View.OnClickListener click) {
        Button button = new Button(this);
        button.setText(title);
        button.setAllCaps(false);
        button.setTextSize(14);
        button.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        button.setGravity(Gravity.CENTER);
        button.setMinWidth(0);
        button.setMinimumWidth(0);
        button.setMinHeight(0);
        button.setMinimumHeight(0);
        button.setPadding(dp(12), 0, dp(12), 0);
        button.setStateListAnimator(null);
        button.setTextColor(TEXT);
        button.setBackground(new RippleDrawable(ColorStateList.valueOf(RIPPLE), surface(SURFACE, 10, EDGE), null));
        if (shape != null) {
            button.setCompoundDrawablePadding(dp(8));
            button.setCompoundDrawablesRelative(icon(shape, ACCENT, 16), null, null, null);
        }
        button.setOnClickListener(click);
        return button;
    }

    private QuarryIcon icon(QuarryIcon.Shape shape, int color, int size) {
        QuarryIcon icon = new QuarryIcon(shape, color);
        icon.setBounds(0, 0, dp(size), dp(size));
        return icon;
    }

    private GradientDrawable surface(int fill, int radius, int stroke) {
        GradientDrawable drawable = new GradientDrawable();
        drawable.setColor(fill);
        drawable.setCornerRadius(dp(radius));
        if (stroke != 0) drawable.setStroke(dp(1), stroke);
        return drawable;
    }

    /** Host menu, same shape as an Android guest's: simulated SMS, install APP, import file. */
    private void showHostMenu() {
        if (busy || sleeping) return;
        screen.cancelTouch();
        String[] items = {"\u6a21\u64ec\u6536\u5230\u7c21\u8a0a", "\u5b89\u88dd APP",
            "\u532f\u5165\u6a94\u6848"};
        dialogBuilder()
            .setTitle("\u9078\u55ae")
            .setItems(items, (dialog, which) -> {
                if (which == 0) showSmsDialog();
                else if (which == 1) pickArchive(ADD_IPA);
                else new GuestFiles("/data", false);
            })
            .show();
    }

    /** Simulated incoming SMS, same dialog as an Android guest's. */
    private void showSmsDialog() {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(16), dp(8), dp(16), 0);
        EditText from = new EditText(themedContext());
        from.setHint("\u5bc4\u4ef6\u865f\u78bc");
        from.setText("10086");
        EditText text = new EditText(themedContext());
        text.setHint("\u7c21\u8a0a\u5167\u5bb9");
        text.setText("\u9019\u662f\u4e00\u5c01\u6a21\u64ec\u7c21\u8a0a");
        box.addView(from);
        box.addView(text);
        dialogBuilder()
            .setTitle("\u6a21\u64ec\u6536\u5230\u7c21\u8a0a")
            .setView(box)
            .setPositiveButton("\u9001\u5230\u5ba2\u9ad4", (dialog, which) -> {
                String sender = from.getText().toString();
                String body = text.getText().toString();
                // Write sms.db first, then tell the guest, so anything that
                // refreshes on the notification already sees the row.
                worker.post(() -> {
                    try {
                        GuestSms.inject(this, sender, body);
                        NativeRuntime.nativeInjectSms(sender, body);
                        runOnUiThread(() -> Toast.makeText(this,
                            "\u5df2\u9001\u51fa\uff0c\u770b\u5ba2\u9ad4\u7c21\u8a0a\u901a\u77e5",
                            Toast.LENGTH_SHORT).show());
                    } catch (Exception error) {
                        runOnUiThread(() -> Toast.makeText(this,
                            "\u7c21\u8a0a\u6a21\u64ec\u5931\u6557\uff1a" + error.getMessage(),
                            Toast.LENGTH_LONG).show());
                    }
                });
            })
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    /** Leave key: back to the system list, guest stays (like an Android guest). */
    private void leaveToList() {
        Intent list = new Intent().setClassName(this, getPackageName() + ".MainActivity");
        list.addFlags(Intent.FLAG_ACTIVITY_REORDER_TO_FRONT);
        startActivity(list);
    }




    private int themeFor(boolean dark) {
        return dark ? android.R.style.Theme_Material_NoActionBar
            : android.R.style.Theme_Material_Light_NoActionBar;
    }

    /** A context for dialogs and themed widgets in the RetroBox dark shape. */
    private Context themedContext() {
        return new ContextThemeWrapper(this, themeFor(darkAppearance));
    }

    private AlertDialog.Builder dialogBuilder() {
        return new AlertDialog.Builder(themedContext());
    }


    /** Sets every colour the hand-built UI draws. Views are rebuilt by buildMainLayout(). */
    private void applyPalette(boolean dark) {
        darkAppearance = dark;
        if (dark) {
            BACKGROUND = 0xff08090c;
            SURFACE = 0xff1c1f25;
            SCREEN = 0xff07080a;
            EDGE = 0xff41454e;
            TEXT = 0xffeff4fb;
            MUTED = 0xffa6b5c7;
            ACCENT = 0xffb1cbff;
            ERROR = 0xffffb7b0;
            RIPPLE = 0x3fb4c8e7;
            ICON_RIPPLE = 0x448d99ae;
            ICON = 0xffd1d5dd;
            WARNING = 0xffffa726;
        } else {
            BACKGROUND = 0xfff1f2f5;
            SURFACE = 0xffffffff;
            SCREEN = 0xfff8f8fa;
            EDGE = 0xffcdd2dc;
            TEXT = 0xff181b21;
            MUTED = 0xff5d6878;
            ACCENT = 0xff1e5fcf;
            ERROR = 0xffc0392b;
            RIPPLE = 0x332f6edb;
            ICON_RIPPLE = 0x334f5d70;
            ICON = 0xff4d5563;
            WARNING = 0xffa95400;
        }
    }



    private Button addAction(LinearLayout panel, String label, QuarryIcon.Shape shape, View.OnClickListener click) {
        Button button = action(label, shape, click);
        LinearLayout.LayoutParams position = new LinearLayout.LayoutParams(-1, dp(44));
        position.topMargin = dp(6);
        panel.addView(button, position);
        return button;
    }


    private void copyLink(String label, Uri link) {
        getSystemService(ClipboardManager.class).setPrimaryClip(ClipData.newPlainText(label, link.toString()));
        if (Build.VERSION.SDK_INT < 33) Toast.makeText(this, "連結已複製", Toast.LENGTH_SHORT).show();
    }

    private void openLink(Uri link) {
        try {
            startActivity(new Intent(Intent.ACTION_VIEW, link));
        } catch (ActivityNotFoundException error) {
            copyLink("連結", link);
        }
    }

    private void openLink(String link) {
        openLink(Uri.parse(link));
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (!iosMode()) return;
        DiagnosticLog.write("Foreground");
        screen.logsTouches = Log.isLoggable(TOUCH_TAG, Log.VERBOSE);
        if (firmwareDownload.active() && (!busy || waitingForDownload)) checkFirmwareDownload();
        worker.post(() -> {
            foreground = true;
            if (guestOpen && !sleeping) {
                NativeRuntime.nativeSetForeground(true);
                NativeRuntime.nativeSetSound(true);
                scheduleFrame(0);
            } else if (guestOpen) {
                // Back in front while the guest sleeps: undo onPause's
                // backgrounding so the wake press reaches SpringBoard,
                // but stay asleep (no tick, no sound) until it is pressed.
                NativeRuntime.nativeSetForeground(true);
            }
        });
    }

    @Override
    protected void onPause() {
        if (!iosMode()) {
            super.onPause();
            return;
        }
        main.removeCallbacks(checkDownload);
        keepScreenOnForDownload(false);
        keepScreenOnForGuest(false);
        screen.cancelTouch();
        worker.post(() -> {
            foreground = false;
            guestWantsScreenOn = false;
            frameDeadline = 0;
            worker.removeCallbacks(tick);
            camera.stop();
            motion.stop();
            if (guestOpen) {
                NativeRuntime.nativeSetSound(false);
                NativeRuntime.nativeSetForeground(false);
            }
        });
        DiagnosticLog.write("Background");
        super.onPause();
    }

    @Override
    public void onTrimMemory(int level) {
        super.onTrimMemory(level);
        if (!iosMode()) return;
        DiagnosticLog.write("Memory warning, trim level " + level);
        if (level == TRIM_MEMORY_RUNNING_CRITICAL || level >= TRIM_MEMORY_MODERATE) {
            worker.post(() -> {
                if (guestOpen) NativeRuntime.nativeReleaseSuspended();
            });
        }
    }

    @Override
    protected void onDestroy() {
        if (!iosMode()) {
            super.onDestroy();
            return;
        }
        destroyed = true;
        guestRunning = false;
        if (activeInstance == this) activeInstance = null;
        main.removeCallbacks(checkDownload);
        unregisterReceiver(battery);
        worker.post(() -> {
            closeGuest();
            guestThread.quitSafely();
        });
        super.onDestroy();
    }

    private void pickArchive() {
        pickArchive(OPEN_ARCHIVE);
    }

    private void pickArchive(int request) {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        startActivityForResult(intent, request);
    }

    /** Downloads iOS 6.0 from Apple again and installs it over the current copy, as Replace Firmware does. */
    private void confirmReinstall() {
        dialogBuilder()
            .setTitle("重新安裝 iOS 6.0？")
            .setMessage("重新從 Apple 下載 iOS 6.0（930 MB，建議用 Wi-Fi）並就地安裝，取代"
                + "目前這份。你的 iOS 6 資料、設定與加入的 App 都保留。安裝期間 iOS 6 會停止，"
                + "完成後重新啟動；下載或安裝失敗時，目前這份照常可用。")
            .setNegativeButton(android.R.string.cancel, null)
            .setPositiveButton("重新安裝", (ignored, which) -> downloadFirmware())
            .show();
    }

    private void downloadFirmware() {
        try {
            if (!firmwareDownload.active() && getFilesDir().getUsableSpace() < FirmwareDownload.REQUIRED_SPACE) {
                throw new IOException("下載安裝 iOS 6 前，先清出約 3.2 GB 空間。");
            }
            firmwareDownload.start(this);
            checkFirmwareDownload();
        } catch (IOException | IllegalArgumentException | IllegalStateException error) {
            keepScreenOnForDownload(false);
            fail("韌體下載", false, error);
        }
    }

    private void keepScreenOnForDownload(boolean downloading) {
        screenOnForDownload = downloading;
        updateKeepScreenOn();
    }

    /** Keeps the screen on while the iOS 6 app in front has its idle timer off, as games do. */
    private void keepScreenOnForGuest(boolean wanted) {
        screenOnForGuest = wanted;
        updateKeepScreenOn();
    }

    private void updateKeepScreenOn() {
        int flag = WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON;
        int desired = screenOnForDownload || screenOnForGuest ? flag : 0;
        if ((getWindow().getAttributes().flags & flag) != desired) {
            getWindow().setFlags(desired, flag);
        }
    }

    private void checkFirmwareDownload() {
        main.removeCallbacks(checkDownload);
        try {
            FirmwareDownload.Status status = firmwareDownload.status();
            keepScreenOnForDownload(status.code == DownloadManager.STATUS_RUNNING);
            if (status.packageUri != null) {
                waitingForDownload = false;
                lookUpRootKey(status.packageUri, true);
                return;
            }
            waitingForDownload = true;
            busy = true;
            String message = status.code == DownloadManager.STATUS_PAUSED
                ? "等待 Apple 下載繼續"
                : "從 Apple 下載中";
            updateControls(message + " · " + status.bytes / 1_000_000 + " of 930 MB");
            showInstall(message + " · " + status.bytes / 1_000_000 + " of 930 MB",
                (int) Math.min(100, status.bytes * 100 / 930_000_000L), false);
            main.postDelayed(checkDownload, 750);
        } catch (IOException | SecurityException error) {
            keepScreenOnForDownload(false);
            waitingForDownload = false;
            firmwareDownload.clear();
            fail("韌體下載", false, error);
        }
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        if (!iosMode()) {
            onActivityResultAndroidGuest(request, result, data);
            return;
        }
        super.onActivityResult(request, result, data);
        if (request == IMPORT_FILE || request == EXPORT_FILE || request == IMPORT_ZIP || request == IMPORT_TREE) {
            GuestFiles owner = picker;
            picker = null;
            if (owner != null && result == RESULT_OK && data != null && data.getData() != null)
                owner.selected(request, data.getData());
            return;
        }
        if (request == EXPORT_LOG && result == RESULT_OK && data != null && data.getData() != null) {
            exportLog(data.getData());
            return;
        }
        if (request == ADD_IPA && result == RESULT_OK && data != null && data.getData() != null) {
            addApplication(data.getData());
            return;
        }
        if (request == OPEN_IPA && result == RESULT_OK && data != null && data.getData() != null) {
            openApplication(data.getData());
            return;
        }
        if (request != OPEN_ARCHIVE || result != RESULT_OK || data == null || data.getData() == null) return;
        Uri uri = data.getData();
        try (Cursor details = getContentResolver().query(uri, new String[] {OpenableColumns.DISPLAY_NAME},
                null, null, null)) {
            String name = details != null && details.moveToFirst() ? details.getString(0) : uri.getLastPathSegment();
            if (name != null && name.toLowerCase(Locale.ROOT).endsWith(".ipsw")) {
                // A RetroBox-packed IPSW needs no key lookup: its marker
                // entry is written first, so peek at the first entries.
                if (isRetroBoxIpsw(uri)) {
                    importArchive(uri, new String[] {
                        "000000000000000000000000000000000000"
                            + "000000000000000000000000000000000000", null, null}, false);
                } else {
                    lookUpRootKey(uri, false);
                }
                return;
            }
        } catch (SecurityException error) {
            fail("韌體匯入", false, error);
            return;
        }
        importArchive(uri, null, false);
    }

    private boolean isRetroBoxIpsw(Uri uri) {
        try (InputStream input = getContentResolver().openInputStream(uri)) {
            if (input == null) return false;
            ZipInputStream zip = new ZipInputStream(input);
            ZipEntry entry;
            for (int i = 0; i < 8 && (entry = zip.getNextEntry()) != null; i++) {
                if ("RetroBoxIPSW.plist".equals(entry.getName())) return true;
            }
        } catch (IOException | SecurityException ignored) { }
        return false;
    }

    private void lookUpRootKey(Uri uri, boolean downloaded) {
        busy = true;
        updateControls("查詢韌體金鑰中…");
        showInstall("查詢韌體金鑰中…", null, false);
        new Thread(() -> {
            try {
                String[] keys = FirmwareDownload.keys();
                onUi(() -> importArchive(uri, keys, downloaded));
            } catch (IOException error) {
                onUi(() -> requestRootKey(uri, downloaded, error.getMessage()));
            }
        }, "RetroBox firmware key").start();
    }

    private void requestRootKey(Uri uri, boolean downloaded, String reason) {
        EditText key = new EditText(themedContext());
        key.setSingleLine(true);
        key.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        AlertDialog dialog = dialogBuilder()
            .setTitle("iOS 6 根檔案系統金鑰")
            .setMessage(reason + "\n\n輸入 iPhone3,1 build 10A403 的 72 字元根檔案系統金鑰。")
            .setView(key)
            .setNegativeButton(android.R.string.cancel, null)
            .setPositiveButton("安裝", null)
            .create();
        dialog.setOnDismissListener(ignored -> {
            busy = false;
            if (installBar != null) installBar.hide();
            updateControls("");
        });
        dialog.setOnShowListener(ignored -> dialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(view -> {
            String value = key.getText().toString().trim();
            if (!FirmwareDownload.isRootKey(value)) {
                key.setError("輸入完整的 72 個十六進位字元。");
                return;
            }
            dialog.setOnDismissListener(null);
            dialog.dismiss();
            importArchive(uri, new String[] {value, null, null}, downloaded);
        }));
        dialog.show();
    }

    private void importArchive(Uri uri, String[] keys, boolean downloaded) {
        busy = true;
        updateControls("匯入並驗證韌體中…");
        showInstall("匯入並驗證韌體中…", null, false);
        worker.post(() -> {
            String generation = "firmware-" + UUID.randomUUID();
            File destination = new File(getFilesDir(), generation);
            File previous = firmwareRoot();
            try (ParcelFileDescriptor archive = getContentResolver().openFileDescriptor(uri, "r")) {
                if (archive == null) throw new IOException("無法開啟所選韌體");
                if (keys == null) {
                    NativeRuntime.nativeImport(archive.getFd(), destination.getAbsolutePath());
                } else {
                    NativeRuntime.nativeInstallIpsw(archive.getFd(), keys[0], keys[1], keys[2],
                        destination.getAbsolutePath(),
                        getCacheDir().getAbsolutePath(), (stage, fraction) -> {
                            String label = stage == 0 ? "驗證 IPSW 中" : stage == 1 ? "解密磁碟映像中" : "解包 iOS 6 中";
                            // Stage fractions mapped onto one advancing bar.
                            int base = stage == 0 ? 0 : stage == 1 ? 20 : 50;
                            int span = stage == 0 ? 20 : stage == 1 ? 30 : 50;
                            int pct = base + (int) (fraction * span);
                            onUi(() -> {
                                updateControls(label + " " + (int) (fraction * 100) + "%");
                                showInstall(label + " " + (int) (fraction * 100) + "%",
                                    Math.min(100, pct), false);
                            });
                        });
                }
                if (!preferences.edit().putString(FIRMWARE_KEY, generation).commit()) {
                    deleteTree(destination);
                    throw new IOException("無法選用匯入的韌體");
                }
                closeGuest();
                if (downloaded || firmwareDownload.active()) firmwareDownload.clear();
                if (previous != null) deleteTree(previous);
                onUi(() -> {
                    finishInstall(true, "");
                    screen.clear();
                    running = false;
                    busy = false;
                    openHome();
                });
            } catch (IOException | SecurityException error) {
                if (!generation.equals(preferences.getString(FIRMWARE_KEY, ""))) deleteTree(destination);
                if (downloaded) firmwareDownload.clear();
                fail("韌體匯入", false, error);
            }
        });
    }

    private File firmwareRoot() {
        String name = preferences.getString(FIRMWARE_KEY, "");
        if (!name.matches("firmware-[0-9a-f-]{36}")) return null;
        File root = new File(getFilesDir(), name);
        return root.isDirectory() ? root : null;
    }

    private void pruneUnusedFirmware() {
        File selected = firmwareRoot();
        File[] obsolete = getFilesDir().listFiles(file -> selected != null
            && file.getName().matches("firmware-[0-9a-f-]{36}") && !file.getName().equals(selected.getName()));
        if (obsolete != null) for (File generation : obsolete) deleteTree(generation);
        long staleSince = System.currentTimeMillis() - 24 * 60 * 60 * 1000;
        pruneStaging(getFilesDir(), staleSince, "\\.firmware-[A-Za-z0-9]+|\\.portquarry-ipsw-[A-Za-z0-9]+");
        pruneStaging(getCacheDir(), staleSince,
            "portquarry-app-[A-Za-z0-9]+|portquarry-buzzbee-[0-9]+\\.ipa|BuzzBee\\.ipa"
                + "");
    }

    private static void pruneStaging(File root, long staleSince, String names) {
        File[] abandoned = root.listFiles(file -> file.getName().matches(names) && file.lastModified() < staleSince);
        if (abandoned != null) for (File staging : abandoned) deleteTree(staging);
    }

    private static void deleteTree(File root) {
        // Never traverse archive symlinks during generation cleanup.
        try {
            android.system.StructStat info = android.system.Os.lstat(root.getAbsolutePath());
            if (android.system.OsConstants.S_ISDIR(info.st_mode)) {
                File[] children = root.listFiles();
                if (children != null) for (File child : children) deleteTree(child);
            }
            if (!root.delete()) Log.w(TAG, "Unable to remove an unused firmware entry");
        } catch (android.system.ErrnoException error) {
            if (error.errno != android.system.OsConstants.ENOENT) Log.w(TAG, "Firmware cleanup", error);
        }
    }

    private void returnHome() {
        if (busy) return;
        if (sleeping) {
            // Home wakes the phone to its lock screen, as the power key does.
            toggleSleep();
            return;
        }
        if (!running) {
            openHome();
            return;
        }
        worker.post(() -> {
            try {
                if (guestOpen && !NativeRuntime.nativeReturnHome()) onUi(this::openHome);
            } catch (IOException error) {
                closeGuest();
                fail("主畫面", true, error);
            }
        });
    }

    private void openHome() {
        File root = firmwareRoot();
        if (root == null || busy) return;
        boolean network = true;
        startGuest("iOS 6", () -> openHomeGuest(root, network));
    }


    private void openHomeGuest(File root, boolean network) throws IOException {
        java.util.List<String> archives = new java.util.ArrayList<>();
        for (File application : importedApplications()) archives.add(application.getAbsolutePath());
        NativeRuntime.nativeOpenHome(root.getAbsolutePath(), archives.toArray(new String[0]),
            getCacheDir().getAbsolutePath(), deviceDataPath(), documentsDirectory().getAbsolutePath(),
            network);
        homeRunning = true;
    }

    /** Imported apps live here and appear on the Home screen, as in the iOS app's Documents/Apps. */
    private File documentsDirectory() {
        return new File(getFilesDir(), "Documents");
    }

    private File applicationsDirectory() {
        return new File(documentsDirectory(), "Apps");
    }

    /** Settings and apps for the diagnostic log's header, as in the iOS app. */
    private String diagnosticDetails() {
        File root = firmwareRoot();
        StringBuilder apps = new StringBuilder();
        for (File application : importedApplications()) {
            if (apps.length() > 0) apps.append(", ");
            apps.append(application.getName());
        }
        return "韌體：" + (root == null ? "未安裝" : "iOS 6.0 (10A403) " + root.getName())
            + "\nOptions: guest radios follow the guest Settings switches"
            + "\nApps: " + (apps.length() == 0 ? "none" : apps);
    }

    private void chooseLogDestination() {
        Intent intent = new Intent(Intent.ACTION_CREATE_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("text/plain");
        intent.putExtra(Intent.EXTRA_TITLE, "retrobox-ios6-log.txt");
        startActivityForResult(intent, EXPORT_LOG);
    }

    /** Shown at launch when the previous launch crashed. */
    private void offerCrashReport() {
        dialogBuilder()
            .setTitle("iOS 6 客體上次異常結束")
            .setMessage("A crash report was saved on this device. To help us find the cause, save the file and "
                + "send it to us on Discord or Telegram, or attach it to a GitHub issue, with a few words about "
                + "what you were doing. The gear menu has the links. Nothing is sent unless you send it. You can "
                + "also save it later with Export Log in the gear menu.")
            .setPositiveButton("儲存報告…", (dialog, which) -> chooseLogDestination())
            .setNegativeButton("先不用", null)
            .show();
    }

    private void exportLog(Uri destination) {
        worker.post(() -> {
            try (OutputStream output = getContentResolver().openOutputStream(destination, "wt")) {
                if (output == null) throw new IOException("無法寫入所選檔案");
                DiagnosticLog.export(this, output);
                onUi(() -> Toast.makeText(this, "紀錄已匯出", Toast.LENGTH_SHORT).show());
            } catch (IOException | SecurityException error) {
                onUi(() -> Toast.makeText(this, "匯出失敗：" + error.getMessage(), Toast.LENGTH_LONG).show());
            }
        });
    }







    private static void copyStream(InputStream input, OutputStream output) throws IOException {
        copyStream(input, output, -1, null, null);
    }

    private static void copyStream(InputStream input, OutputStream output, long total,
                                   TransferProgress progress, String label) throws IOException {
        if (input == null) throw new IOException("無法讀取所選檔案");
        byte[] buffer = new byte[65536];
        long done = 0;
        int lastPct = -1;
        for (int length; (length = input.read(buffer)) != -1; ) {
            output.write(buffer, 0, length);
            done += length;
            if (progress != null && total > 0) {
                int pct = (int) (done * 100 / total);
                if (pct != lastPct) {
                    lastPct = pct;
                    progress.update(label + " " + pct + "%", pct);
                }
            }
        }
    }



    private java.util.List<File> importedApplications() {
        java.util.List<File> applications = new java.util.ArrayList<>();
        // iOS imports may live directly under Documents or in Documents/Apps.
        for (File directory : new File[] { documentsDirectory(), applicationsDirectory() }) {
            File[] found = directory.listFiles(file -> file.isFile() && !file.isHidden()
                && file.getName().toLowerCase(Locale.ROOT).endsWith(".ipa"));
            if (found != null) applications.addAll(java.util.Arrays.asList(found));
        }
        java.util.Collections.sort(applications);
        return applications;
    }

    /** Copies a picked IPA into the app's folder and shows it on the running Home screen at once.
     *  The unified bar above the chin bar advances with the copy bytes, then the
     *  validate/install stages; the guest stays usable while it runs. */
    private void addApplication(Uri uri) {
        if (installingApp) {
            Toast.makeText(this, "已有安裝進行中，等它完成再裝下一個", Toast.LENGTH_SHORT).show();
            return;
        }
        String name = null;
        long total = -1;
        try (Cursor details = getContentResolver().query(uri,
                new String[] {OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE}, null, null, null)) {
            if (details != null && details.moveToFirst()) {
                name = details.getString(0);
                if (!details.isNull(1)) total = details.getLong(1);
            }
        } catch (SecurityException ignored) {
            // The name only labels the copy.
        }
        if (name == null || name.contains("/") || name.startsWith(".")
                || !name.toLowerCase(Locale.ROOT).endsWith(".ipa")) {
            name = "App-" + System.currentTimeMillis() + ".ipa";
        }
        File target = new File(applicationsDirectory(), name);
        long size = total;
        installingApp = true;
        installCancelled = false;
        showInstall("複製到客體… 0%", 0, true);
        worker.post(() -> {
            try {
                File directory = applicationsDirectory();
                if (!directory.isDirectory() && !directory.mkdirs()) {
                    throw new IOException("無法建立匯入 App 的資料夾");
                }
                File staging = new File(directory, ".adding-" + System.nanoTime());
                try {
                    copyWithProgress(getContentResolver().openInputStream(uri), staging,
                        "複製到客體…", size, 0, 70, true);
                    showInstall("驗證 APP…", 75, false);
                    NativeRuntime.nativeValidateIpa(staging.getAbsolutePath());
                    if (!staging.renameTo(target)) throw new IOException("無法儲存匯入的 App");
                } finally {
                    if (staging.exists() && !staging.delete()) Log.w(TAG, "Unable to remove a partial import");
                }
            } catch (IOException | SecurityException error) {
                installingApp = false;
                fail("安裝 APP", false, error instanceof IOException ? (IOException) error : new IOException(error));
                return;
            }
            if (guestOpen && homeRunning) {
                try {
                    showInstall("安裝 APP…", 90, false);
                    NativeRuntime.nativeInstallApplication(target.getAbsolutePath(),
                        getCacheDir().getAbsolutePath(), documentsDirectory().getAbsolutePath());
                    installingApp = false;
                    finishInstall(true, "");
                    return;
                } catch (IOException error) {
                    // An app with the same identifier is already there, for example: start Home again.
                    Log.w(TAG, "Live install failed; restarting the Home screen", error);
                }
            }
            installingApp = false;
            finishInstall(true, "");
            onUi(() -> {
                if (guestOpen && !homeRunning) {
                    Toast.makeText(this, "已加入主畫面", Toast.LENGTH_SHORT).show();
                } else {
                    openHome();
                }
            });
        });
    }

    private static final int CLEAR_DATA = 2;

    private String appDataStorage() {
        File directory = getExternalFilesDir(null);
        return directory == null ? "" : directory.getAbsolutePath();
    }

    private static final int IMPORT_FILE = 5, EXPORT_FILE = 6, IMPORT_ZIP = 7, IMPORT_TREE = 8;
    private GuestFiles picker;

    private final class GuestFiles {
        private final String id;
        private final boolean snapshots;
        private final LinearLayout panel = new LinearLayout(IosGuestHost.this);
        private final InstallProgressBar fileBar = new InstallProgressBar(IosGuestHost.this);
        private final AlertDialog dialog;
        private String path = "", source, operation, exportPath;

        private final String version;

        GuestFiles(String identifier, boolean backups) { this(identifier, backups, null); }

        GuestFiles(String identifier, boolean backups, String appVersion) {
            version = appVersion;
            id = identifier;
            snapshots = backups;
            panel.setOrientation(LinearLayout.VERTICAL);
            panel.setPadding(dp(20), dp(8), dp(20), dp(6));
            ScrollView scroll = new ScrollView(IosGuestHost.this);
            scroll.addView(panel);
            dialog = dialogBuilder()
                .setTitle(id.equals("/firmware") ? "韌體" : id.equals("/data") ? "客體資料" : version != null ? "相容性" : backups ? "備份" : "App 檔案").setView(scroll)
                .setPositiveButton("完成", null).show();
            read();
        }

        private void read() { run(version != null ? "settings" : snapshots ? "backups" : "list", path, "", null); }

        private String child(String name) { return path.isEmpty() ? name : path + "/" + name; }

        private void prompt(String title, String initial, String action) {
            EditText input = new EditText(themedContext());
            input.setSingleLine(true);
            input.setText(initial);
            input.selectAll();
            dialogBuilder().setTitle(title).setView(input)
                .setNegativeButton(android.R.string.cancel, null).setPositiveButton("儲存", (d, w) -> {
                    String name = input.getText().toString().trim();
                    if (name.isEmpty() || name.contains("/") || name.equals(".") || name.equals("..")) {
                        Toast.makeText(IosGuestHost.this, "名稱無效", Toast.LENGTH_LONG).show();
                        return;
                    }
                    run(action, child(name), source == null ? "" : source, null);
                }).show();
        }

        private void confirm(String title, Runnable task) {
            dialogBuilder().setTitle(title)
                .setMessage("變更會重新啟動 iOS 6。").setNegativeButton(android.R.string.cancel, null)
                .setPositiveButton("繼續", (d, w) -> task.run()).show();
        }

        // A document provider can return arbitrary names or deep hierarchies.
        // Stage the entire selection privately before handing it to the guest.
        private void stageTree(Uri tree, String parentId, File destination, int depth, int[] remaining)
                throws IOException {
            if (depth > 64 || !destination.mkdir()) throw new IOException("無法準備資料夾");
            Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, parentId);
            String[] columns = {DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                DocumentsContract.Document.COLUMN_DISPLAY_NAME, DocumentsContract.Document.COLUMN_MIME_TYPE};
            try (Cursor entries = getContentResolver().query(children, columns, null, null, null)) {
                if (entries == null) throw new IOException("無法讀取資料夾");
                while (entries.moveToNext()) {
                    String childId = entries.getString(0);
                    String name = entries.getString(1);
                    if (--remaining[0] < 0 || !validName(name) || childId == null)
                        throw new IOException("資料夾無效或過大");
                    File child = new File(destination, name);
                    if (DocumentsContract.Document.MIME_TYPE_DIR.equals(entries.getString(2))) {
                        stageTree(tree, childId, child, depth+1, remaining);
                    } else {
                        if (!child.createNewFile()) throw new IOException("檔名重複");
                        Uri doc = DocumentsContract.buildDocumentUriUsingTree(tree, childId);
                        copyArchive(getContentResolver().openInputStream(doc), child);
                    }
                }
                Bundle extras = entries.getExtras();
                if (extras != null && (extras.getBoolean(DocumentsContract.EXTRA_LOADING)
                        || extras.containsKey(DocumentsContract.EXTRA_ERROR)))
                    throw new IOException("檔案提供者還沒載入完資料夾");
            }
        }

        private boolean validName(String name) {
            return name != null && !name.isEmpty() && !name.equals(".") && !name.equals("..")
                && !name.contains("/") && !name.contains("\\") && name.indexOf(0) < 0;
        }

        private void discardStage(File file) {
            File[] children = file.listFiles();
            if (children != null) for (File child : children) discardStage(child);
            file.delete();
        }

        private void pick(int code, String name) {
            Intent intent = new Intent(code == EXPORT_FILE ? Intent.ACTION_CREATE_DOCUMENT : Intent.ACTION_OPEN_DOCUMENT);
            intent.addCategory(Intent.CATEGORY_OPENABLE);
            intent.setType(code == IMPORT_ZIP ? "application/zip" : "*/*");
            if (code == EXPORT_FILE) {
                intent.putExtra(Intent.EXTRA_TITLE, name);
                exportPath = child(name);
            }
            if (code == IMPORT_TREE) intent = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
            picker = this;
            try { startActivityForResult(intent, code); }
            catch (ActivityNotFoundException error) {
                picker = null;
                Toast.makeText(IosGuestHost.this, "沒有可用的檔案選擇器", Toast.LENGTH_LONG).show();
            }
        }

        void selected(int request, Uri uri) {
            if (!dialog.isShowing()) return;
            if (request == EXPORT_FILE) { run("export", exportPath, "", uri); return; }
            String name = null;
            try {
                Uri selected = request == IMPORT_TREE
                    ? DocumentsContract.buildDocumentUriUsingTree(uri, DocumentsContract.getTreeDocumentId(uri)) : uri;
                try (Cursor cursor = getContentResolver().query(selected, new String[]{OpenableColumns.DISPLAY_NAME}, null, null, null)) {
                    if (cursor != null && cursor.moveToFirst()) name = cursor.getString(0);
                }
            } catch (RuntimeException error) {
                Toast.makeText(IosGuestHost.this, "無法讀取所選檔案", Toast.LENGTH_LONG).show();
                return;
            }
            if (!validName(name)) {
                Toast.makeText(IosGuestHost.this, "檔案名稱無效", Toast.LENGTH_LONG).show();
                return;
            }
            String target = request == IMPORT_ZIP ? path : child(name);
            confirm("把 " + name + " 匯入 " + path + "？",
                () -> run(request == IMPORT_ZIP ? "unzip" : "import", target, request == IMPORT_TREE ? "folder" : "", uri));
        }

        private void choices(String title, String[] labels, String[] values, int index, String[] settings) {
            int current = java.util.Arrays.asList(values).indexOf(settings[index]);
            String label = current >= 0 ? labels[current] : settings[index];
            addAction(panel, title + " · " + label, null, v -> dialogBuilder()
                .setTitle(title).setSingleChoiceItems(labels, current, (d, selected) -> {
                    d.dismiss();
                    settings[index] = values[selected];
                    showOptions(settings, null);
                }).setNegativeButton(android.R.string.cancel, null).show());
        }

        private void showOptions(String[] settings, String error) {
            panel.removeAllViews();
            if (error != null) addAppDetail(panel, error);
            if (settings.length != 4) return;
            String[] languages = {"","en","zh-Hans","zh-Hant","ja","ko","fr","de","es","it","pt","ru","nl","pl","tr","sv","ar"};
            String[] names = {"System","English","简体中文","繁體中文","日本語","한국어","Français","Deutsch","Español",
                "Italiano","Português","Русский","Nederlands","Polski","Türkçe","Svenska","العربية"};
            choices("語言", names, languages, 0, settings);
            String[] codes = Locale.getISOCountries();
            String[] regions = new String[codes.length+1];
            String[] labels = new String[regions.length];
            regions[0] = "";
            labels[0] = "跟隨系統";
            for (int i = 0; i < codes.length; i++) {
                regions[i+1] = codes[i];
                labels[i+1] = new Locale("", codes[i]).getDisplayCountry();
            }
            choices("地區", labels, regions, 1, settings);
            choices("幀同步觸控", new String[]{"自動","開","關"}, new String[]{"","on","off"}, 2, settings);
            if (id.equals("com.rovio.angrybirdsrio") && version.equals("2.4.0"))
                choices("Rio 2.4.0 高清材質", new String[]{"開","關"}, new String[]{"","off"}, 3, settings);
            addAppDetail(panel, "跟隨系統指跟隨 iOS 6 設定。Minecraft PE 預設開幀同步觸控。儲存會重新啟動 iOS 6。");
            addAction(panel, "儲存", null, v -> run("configure", "", android.text.TextUtils.join("|", settings), null));
            addAction(panel, "還原預設", null, v -> run("configure", "", "|||", null));
        }

        private void showRows(String[] rows, String message) {
            if (!dialog.isShowing()) return;
            panel.removeAllViews();
            if (version != null) { showOptions(rows, message); return; }
            if (message != null) addAppDetail(panel, message);
            boolean writable = !id.equals("/firmware") && (!id.equals("/data") ||
                path.equals("mobile/Media") || path.startsWith("mobile/Media/") || path.equals("tmp") || path.startsWith("tmp/"));
            if (id.equals("/data") && !writable) addAppDetail(panel, "在 mobile/Media 或 tmp 裡編輯檔案。");
            if (snapshots) {
                addAction(panel, "建立備份", null, v -> prompt("備份名稱", "", "backup"));
            } else if (!path.isEmpty()) {
                addAppDetail(panel, path);
                addAction(panel, "上一層資料夾", null, v -> {
                    path = path.substring(0, Math.max(0, path.lastIndexOf('/')));
                    read();
                });
                if (writable) {
                    addAction(panel, "新增資料夾", null, v -> prompt("資料夾名稱", "", "mkdir"));
                    addAction(panel, "匯入檔案", null, v -> pick(IMPORT_FILE, null));
                    addAction(panel, "匯入資料夾", null, v -> pick(IMPORT_TREE, null));
                    addAction(panel, "在此解壓 ZIP", null, v -> pick(IMPORT_ZIP, null));
                    if (source != null) {
                        addAction(panel, "貼上 " + new File(source).getName(), null,
                            v -> prompt("貼上為", new File(source).getName(), operation));
                        addAction(panel, "取消貼上", null, v -> { source = null; read(); });
                    }
                }
            }
            if (rows.length == 0 && message == null) addAppDetail(panel, snapshots ? "沒有備份" : "空資料夾");
            for (int i = 0; i < rows.length; i += 4) {
                boolean folder = rows[i].equals("d");
                String name = rows[i+1];
                String key = child(name);
                String size = android.text.format.Formatter.formatFileSize(IosGuestHost.this, Long.parseLong(rows[i+2]));
                if (snapshots) {
                    addAction(panel, name + " · " + size, null, v -> confirm("以 " + name + " 取代目前資料？",
                        () -> run("restore", name, "", null)));
                    addAppDetail(panel, java.text.DateFormat.getDateTimeInstance().format(new java.util.Date(Long.parseLong(rows[i+3])*1000L)));
                } else {
                    addAction(panel, folder ? name + "/" : name + " · " + size, null, v -> {
                        if ((path.isEmpty() || !writable) && folder) { path = key; read(); return; }
                        if (!writable) return;
                        String[] options = {folder ? "開啟" : "匯出", "複製", "移動", "刪除"};
                        dialogBuilder().setTitle(name).setItems(options, (d, index) -> {
                            if (index == 0) {
                                if (folder) { path = key; read(); } else pick(EXPORT_FILE, name);
                            } else if (index == 3) {
                                confirm("刪除 " + name + " 與其內容？", () -> run("delete", key, "", null));
                            } else {
                                source = key;
                                operation = index == 1 ? "copy" : "move";
                                read();
                            }
                        }).show();
                    });
                }
            }
        }

        private void run(String op, String item, String other, Uri uri) {
            if (busy) { addAppDetail(panel, "iOS 6 is busy"); return; }
            String current = path;
            boolean writing = !op.equals("settings") && !op.equals("list") && !op.equals("backups") && !op.equals("export");
            panel.removeAllViews();
            addAppDetail(panel, "處理中…");
            panel.addView(fileBar, new LinearLayout.LayoutParams(-1, -2));
            if (uri != null) fileBar.show("匯入檔案…", null, false);
            Runnable task = () -> {
                String error = null;
                File temp = null;
                try {
                    if (uri != null) {
                        temp = new File(getCacheDir(), UUID.randomUUID().toString());
                        if (other.equals("folder")) stageTree(uri, DocumentsContract.getTreeDocumentId(uri), temp, 0, new int[]{50000});
                        else if (!op.equals("export")) {
                            long total = uriSize(uri);
                            long[] done = {0};
                            int[] lastPct = {-1};
                            try (InputStream in = getContentResolver().openInputStream(uri);
                                 FileOutputStream out = new FileOutputStream(temp)) {
                                if (in == null) throw new IOException("無法讀取所選檔案");
                                byte[] buffer = new byte[65536];
                                for (int n; (n = in.read(buffer)) != -1; ) {
                                    out.write(buffer, 0, n);
                                    done[0] += n;
                                    int pct = total > 0 ? (int) (done[0] * 100 / total) : -1;
                                    if (pct != lastPct[0]) {
                                        lastPct[0] = pct;
                                        if (pct >= 0) fileBar.show("匯入檔案… " + pct + "%",
                                            pct * 70 / 100, false);
                                        else fileBar.show("匯入檔案… " + (done[0] / 1048576.0) + " MB",
                                            null, false);
                                    }
                                }
                            }
                            fileBar.show("寫入客體…", 80, false);
                        }
                    }
                    if (writing || uri != null) NativeRuntime.nativeAppFiles(op, deviceDataPath(), appDataStorage(), id,
                        item, temp == null ? other : temp.getAbsolutePath());
                    if (op.equals("export")) {
                        try (InputStream in = new java.io.FileInputStream(temp);
                             OutputStream out = getContentResolver().openOutputStream(uri)) {
                            if (out == null) throw new IOException("無法寫入檔案");
                            copyStream(in, out, temp.length(),
                                (label, pct) -> fileBar.show(label, pct, false), "匯出檔案…");
                        }
                    }
                } catch (IOException | RuntimeException problem) { error = problem.toString(); }
                finally { if (temp != null) discardStage(temp); }
                String failure = error;
                try {
                    String[] rows = NativeRuntime.nativeAppFiles(version != null ? "settings" : snapshots ? "backups" : "list",
                        deviceDataPath(), id.equals("/firmware") ? firmwareRoot().getAbsolutePath() : appDataStorage(), id, current, "");
                    onUi(() -> {
                        if (failure == null && writing) source = null;
                        showRows(rows, failure);
                    });
                } catch (IOException problem) { onUi(() -> showRows(new String[0], problem.getMessage())); }
            };
            File root = firmwareRoot();
            if (writing && running && root != null) {
                boolean network = true;
                startGuest("iOS 6", () -> { task.run(); openHomeGuest(root, network); });
            } else worker.post(() -> { if (writing) closeGuest(); task.run(); });
        }
    }



    private void addAppDetail(LinearLayout panel, String value) {
        TextView line = text(14, TEXT, false);
        line.setText(value);
        line.setTextIsSelectable(true);
        line.setPadding(0, dp(4), 0, dp(4));
        panel.addView(line);
    }




    /** SpringBoard's delete button asks first, as iOS does, then removes the imported app. */
    private void confirmRemoval(File application) {
        confirmRemoval(application, () -> {});
    }

    private void confirmRemoval(File application, Runnable removed) {
        File parent = application.getParentFile();
        try {
            if (parent == null || !application.isFile()
                    || !application.getName().toLowerCase(Locale.ROOT).endsWith(".ipa")) return;
            File directory = parent.getCanonicalFile();
            if (!directory.equals(applicationsDirectory().getCanonicalFile())
                    && !directory.equals(documentsDirectory().getCanonicalFile())) return;
        } catch (IOException error) {
            return;
        }
        String title = application.getName().replaceFirst("(?i)\\.ipa$", "");
        dialogBuilder()
            .setTitle("移除「" + title + "」？")
            .setMessage("這個 App 會從客體刪除。")
            .setNegativeButton(android.R.string.cancel, null)
            .setPositiveButton("移除", (dialog, which) -> worker.post(() -> {
                if (!application.delete() && application.exists()) {
                    fail("移除 App", false, new IOException("無法刪除 " + application.getName()));
                    return;
                }
                onUi(removed);
                if (!guestOpen || !homeRunning) return;
                try {
                    if (NativeRuntime.nativeUninstallApplication(application.getAbsolutePath())) return;
                } catch (IOException error) {
                    Log.w(TAG, "Live removal failed; restarting the Home screen", error);
                }
                onUi(this::openHome);
            }))
            .show();
    }

    private void openApplication(Uri uri) {
        File root = firmwareRoot();
        if (root == null || busy) return;
        boolean network = true;
        startGuest("IPA", () -> {
            try {
                // Local document providers can give Rust direct, seekable access to the ZIP.
                try (ParcelFileDescriptor source = getContentResolver().openFileDescriptor(uri, "r")) {
                    if (source != null && openApplication(root, source, network)) return;
                } catch (FileNotFoundException ignored) {
                    // Some providers expose only an InputStream, or return a pipe.
                }
                File archive = File.createTempFile("portquarry-import-", ".ipa", getCacheDir());
                try {
                    copyWithProgress(getContentResolver().openInputStream(uri), archive,
                        "複製到客體…", uriSize(uri), 0, 70, false);
                    showInstall("開啟 APP…", 85, false);
                    try (ParcelFileDescriptor source = ParcelFileDescriptor.open(
                            archive, ParcelFileDescriptor.MODE_READ_ONLY)) {
                        if (!openApplication(root, source, network)) {
                            throw new IOException("無法定位複製的 IPA");
                        }
                    }
                } finally {
                    if (!archive.delete()) Log.w(TAG, "Unable to remove the temporary IPA");
                }
            } catch (SecurityException error) {
                throw new IOException("無法讀取所選檔案", error);
            }
        });
    }

    private boolean openApplication(File root, ParcelFileDescriptor source, boolean network) throws IOException {
        return NativeRuntime.nativeOpenApplication(root.getAbsolutePath(), source.getFd(),
            getCacheDir().getAbsolutePath(), deviceDataPath(), network);
    }



    private String deviceDataPath() {
        return new File(getFilesDir(), "ios6-data").getAbsolutePath();
    }

    private interface GuestStart {
        void open() throws IOException;
    }

    private void startGuest(String title, GuestStart start) {
        busy = true;
        running = false;
        guestRunning = false;
        booting = true;
        bootRevealing = false;
        screen.clear();
        bootView.showBoot(firmwareRoot());
        updateControls("啟動 " + title + " 中…");
        DiagnosticLog.setState("starting " + title);
        worker.post(() -> {
            closeGuest();
            homeRunning = false;
            try {
                start.open();
                if (!foreground) NativeRuntime.nativeSetSound(false);
                long deadline = SystemClock.uptimeMillis() + 45_000;
                // Game loaders may need several execution slices before they present.
                // A single render call also has a guest instruction budget.
                while (true) {
                    long remaining = deadline - SystemClock.uptimeMillis();
                    if (remaining <= 0) {
                        throw new IOException("等待 iOS 第一幀逾時");
                    }
                    if (NativeRuntime.nativeRender((int) Math.min(remaining, 100), renderPixels)) {
                        break;
                    }
                }
                guestOpen = true;
                DiagnosticLog.setState("running " + title);
                publishFrame(true);
                scheduleFrame(0);
            } catch (IOException error) {
                closeGuest();
                fail(title, true, error);
            }
        });
    }

    private void copyArchive(InputStream source, File archive) throws IOException {
        if (source == null) throw new IOException("無法讀取所選檔案");
        try (InputStream input = source; FileOutputStream output = new FileOutputStream(archive)) {
            byte[] buffer = new byte[8192];
            for (int length; (length = input.read(buffer)) != -1; ) output.write(buffer, 0, length);
        }
    }

    private void renderNext() {
        if (!foreground || !guestOpen) return;
        try {
            boolean rendered = NativeRuntime.nativeRender(20, renderPixels);
            camera.update(NativeRuntime.nativeWantsCamera());
            motion.update(NativeRuntime.nativeAccelerometerInterval(), NativeRuntime.nativeGyroInterval(),
                NativeRuntime.nativeMagnetometerInterval());
            boolean wantsScreenOn = NativeRuntime.nativeGuestWantsScreenOn();
            if (wantsScreenOn != guestWantsScreenOn) {
                guestWantsScreenOn = wantsScreenOn;
                onUi(() -> keepScreenOnForGuest(wantsScreenOn));
            }
            String removal = NativeRuntime.nativeTakeApplicationRemoval();
            if (removal != null) onUi(() -> confirmRemoval(new File(removal)));
            noticeBlockedNetwork();
            if (rendered) {
                DiagnosticLog.frame();
                publishFrame(false);
                // A frame can span several native render calls. Allow short frames
                // to use spare time accumulated while earlier frames were slow.
                long now = SystemClock.elapsedRealtimeNanos();
                frameDeadline = Math.max(frameDeadline + FRAME_INTERVAL_NS, now - 3 * FRAME_INTERVAL_NS);
                scheduleFrame(Math.max(0, (frameDeadline - now + 999_999) / 1_000_000));
            } else {
                scheduleFrame(0);
            }
        } catch (IOException error) {
            closeGuest();
            fail("iOS 6", true, error);
        }
    }

    /** Worker thread. Tells the user once per launch that iOS 6 wanted the network it may not use. */
    private void noticeBlockedNetwork() {
        long blocked = NativeRuntime.nativeBlockedNetworkAttempts();
        if (blocked == blockedNetworkAttempts) return;
        blockedNetworkAttempts = blocked;
        if (toldAboutNetwork) return;
        toldAboutNetwork = true;
        DiagnosticLog.write("iOS 6 tried to use the network while its radios were off");
        onUi(() -> Toast.makeText(this,
            "iOS 6 tried to use the network. Turn on Wi-Fi or cellular data in Settings to allow it.",
            Toast.LENGTH_LONG).show());
    }

    private void publishFrame(boolean first) {
        synchronized (frameLock) {
            int[] previous = presentPixels;
            presentPixels = renderPixels;
            renderPixels = previous;
            firstFramePending |= first;
            if (framePending) return;
            framePending = true;
        }
        onUi(() -> {
            boolean startsGuest;
            synchronized (frameLock) {
                framePending = false;
                startsGuest = firstFramePending;
                firstFramePending = false;
                if (startsGuest || (running && !busy)) screen.show(presentPixels);
            }
            if (startsGuest) {
                busy = false;
                running = true;
                guestRunning = true;
                updateControls("");
                if (booting) {
                    booting = false;
                    bootRevealing = true;
                    bootView.startReveal(() -> bootRevealing = false);
                }
            }
        });
    }

    private void scheduleFrame(long delay) {
        worker.removeCallbacks(tick);
        if (foreground && guestOpen) worker.postDelayed(tick, delay);
    }

    private void closeGuest() {
        worker.removeCallbacks(tick);
        frameDeadline = 0;
        camera.stop();
        motion.stop();
        NativeRuntime.nativeClose();
        guestOpen = false;
        guestWantsScreenOn = false;
        onUi(() -> keepScreenOnForGuest(false));
    }

    private void fail(String operation, boolean guest, Exception error) {
        Log.e(TAG, operation, error);
        DiagnosticLog.write(operation + " failed: " + error);
        if (guest) DiagnosticLog.setState("stopped");
        onUi(() -> {
            busy = false;
            booting = false;
            bootRevealing = false;
            bootView.hideBoot();
            String message = operation + " failed. " + error.getMessage();
            finishInstall(false, message);
            if (guest) {
                running = false;
                guestRunning = false;
                screen.clear();
            } else if (running) {
                dialogBuilder().setTitle(operation).setMessage(error.getMessage())
                    .setPositiveButton("OK", null).show();
            }
            updateControls(message, true);
        });
    }

    private void onUi(Runnable action) {
        runOnUiThread(() -> { if (!destroyed) action.run(); });
    }

    private void updateControls(String message) {
        updateControls(message, false);
    }

    private void updateControls(String message, boolean failed) {
        boolean ready = firmwareRoot() != null;
        onIosControlsChanged(busy, ready);
        placeholder.setVisibility((!running || busy) && !booting && !bootRevealing ? View.VISIBLE : View.GONE);
        placeholderTitle.setText(ready ? "iOS 6" : "設定 iOS 6");
        placeholderDetails.setTextColor(failed ? ERROR : MUTED);
        placeholderDetails.setText(busy || failed ? message
            : ready ? "iPhone 4" : "從 Apple 下載 iOS 6，或選擇裝置上已有的韌體檔案。");
        placeholderAction.setVisibility(!busy && ready ? View.VISIBLE : View.GONE);
        firmwareChoices.setVisibility(!busy && !ready ? View.VISIBLE : View.GONE);
        progress.setVisibility(busy && !booting && !bootRevealing ? View.VISIBLE : View.GONE);
        cancelDownload.setVisibility(waitingForDownload ? View.VISIBLE : View.GONE);
    }

    private int dp(int value) {
        return Math.round(getResources().getDisplayMetrics().density * value);
    }

    private final class ScreenView extends View {
        private final Paint paint = new Paint(Paint.FILTER_BITMAP_FLAG);
        private final RectF bounds = new RectF();
        private Bitmap frame;
        // The fingers on the guest screen, by pointer id. Games such as Minecraft PE walk with one
        // finger and look around with another.
        private final android.util.SparseBooleanArray pointers = new android.util.SparseBooleanArray();
        private float lastX;
        private float lastY;
        private boolean logsTouches;
        private long lastFingerprint;

        ScreenView() {
            super(IosGuestHost.this);
            setContentDescription("iOS guest display");
            setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        }

        void show(int[] pixels) {
            if (frame == null) {
                frame = Bitmap.createBitmap(PIXEL_WIDTH, PIXEL_HEIGHT, Bitmap.Config.ARGB_8888);
                setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_YES);
            }
            frame.setPixels(pixels, 0, PIXEL_WIDTH, 0, 0, PIXEL_WIDTH, PIXEL_HEIGHT);
            invalidate();
            if (logsTouches) logChange(pixels);
        }

        /** Samples the picture below the status bar, whose clock changes by itself. */
        private void logChange(int[] pixels) {
            long hash = 0xcbf29ce484222325L;
            for (int y = PIXEL_HEIGHT / 16; y < PIXEL_HEIGHT; y += 3) {
                for (int x = y % 5; x < PIXEL_WIDTH; x += 5) {
                    hash = (hash ^ pixels[y * PIXEL_WIDTH + x]) * 0x100000001b3L;
                }
            }
            if (hash == lastFingerprint) return;
            lastFingerprint = hash;
            Log.v(TOUCH_TAG, "change " + SystemClock.uptimeMillis());
        }

        void clear() {
            cancelTouch();
            frame = null;
            setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
            invalidate();
        }

        @Override
        protected void onSizeChanged(int width, int height, int previousWidth, int previousHeight) {
            float scale = Math.min((float) width / GUEST_WIDTH, (float) height / GUEST_HEIGHT);
            float left = (width - GUEST_WIDTH * scale) / 2;
            float top = (height - GUEST_HEIGHT * scale) / 2;
            bounds.set(left, top, width - left, height - top);
        }

        @Override
        protected void onDraw(Canvas canvas) {
            super.onDraw(canvas);
            if (frame != null) canvas.drawBitmap(frame, null, bounds, paint);
        }

        @Override
        public boolean onTouchEvent(MotionEvent event) {
            int action = event.getActionMasked();
            int index = event.getActionIndex();
            if (action == MotionEvent.ACTION_DOWN) {
                if (!running || busy || booting || bootRevealing
                        || !bounds.contains(event.getX(), event.getY())) return false;
            } else if (pointers.size() == 0 && action != MotionEvent.ACTION_POINTER_DOWN) {
                return false;
            }
            if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN) {
                int id = event.getPointerId(index);
                if (pointers.size() > 0 || action == MotionEvent.ACTION_DOWN) {
                    if (!bounds.contains(event.getX(index), event.getY(index))) return true;
                    pointers.put(id, true);
                    sendTouch(id, 1, event.getX(index), event.getY(index), event.getEventTime());
                }
            } else if (action == MotionEvent.ACTION_MOVE) {
                for (int i = 0; i < event.getPointerCount(); i++) {
                    int id = event.getPointerId(i);
                    if (pointers.get(id)) sendTouch(id, 2, event.getX(i), event.getY(i), event.getEventTime());
                }
            } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP) {
                int id = event.getPointerId(index);
                if (pointers.get(id)) {
                    sendTouch(id, 6, event.getX(index), event.getY(index), event.getEventTime());
                    pointers.delete(id);
                }
                if (action == MotionEvent.ACTION_UP) performClick();
            } else if (action == MotionEvent.ACTION_CANCEL) {
                cancelTouch();
            }
            return true;
        }

        @Override
        public boolean performClick() {
            return super.performClick();
        }

        /** Ends every finger: the guest cancels all its touches at once. */
        void cancelTouch() {
            if (pointers.size() == 0) return;
            int id = pointers.keyAt(0);
            pointers.clear();
            postTouch(id, 8, lastX, lastY, SystemClock.uptimeMillis());
        }

        private void sendTouch(int finger, int phase, float x, float y, long time) {
            updateTouch(x, y, time);
            postTouch(finger, phase, lastX, lastY, time);
        }

        private void updateTouch(float x, float y, long time) {
            if (logsTouches) Log.v(TOUCH_TAG, "touch " + time);
            lastX = Math.max(0, Math.min(GUEST_WIDTH - 0.001f, (x - bounds.left) * GUEST_WIDTH / bounds.width()));
            lastY = Math.max(0, Math.min(GUEST_HEIGHT - 0.001f, (y - bounds.top) * GUEST_HEIGHT / bounds.height()));
        }

        private void postTouch(int finger, int phase, float x, float y, long time) {
            // The guest takes this while it runs. Its worker thread may be in the middle of a frame.
            NativeRuntime.nativeTouch(finger, phase, x, y, Math.max(0, SystemClock.uptimeMillis() - time));
        }
    }
}
