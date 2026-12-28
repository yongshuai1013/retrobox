package dev.portquarry.android;

import android.animation.Animator;
import android.animation.AnimatorListenerAdapter;
import android.animation.ValueAnimator;
import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.view.View;
import android.view.animation.DecelerateInterpolator;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.zip.Inflater;

/**
 * The firmware's own boot screen: black, with the Apple logo image taken
 * from the imported firmware itself — extracted from the IPSW's applelogo
 * image at import time, or read from the root file system's ProgressUI
 * artwork for firmware imported before that extraction existed. Drawn at
 * the size and offset the firmware specifies for the 640x960 panel,
 * fading in as the guest starts and out into the first guest frame.
 * Nothing here is redrawn or bundled; without the firmware image the
 * screen stays black, as it does before the logo loads on hardware.
 */
final class BootView extends View {
    private static final long FADE_IN_MS = 350;
    private static final long REVEAL_MS = 450;
    private static final int PANEL_WIDTH = 640;
    private static final int PANEL_HEIGHT = 960;
    private static final String[] LOGO_PATHS = {
        "System/Library/PrivateFrameworks/ProgressUI.framework/apple-logo@2x~iphone.png",
        "System/Library/PrivateFrameworks/ProgressUI.framework/apple-logo@2x.png",
        "System/Library/CoreServices/SpringBoard.app/apple-logo@2x~iphone.png",
        "System/Library/CoreServices/SpringBoard.app/apple-logo@2x.png",
    };

    private final Paint backgroundPaint = new Paint();
    private final Paint logoPaint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
    private final RectF bounds = new RectF();
    private final RectF logoBounds = new RectF();
    private Bitmap logo;
    private int logoOffsetX;
    private int logoOffsetY;
    private String logoRoot;
    private ValueAnimator animator;
    /** 0 = black only, 1 = logo fully shown; reveal runs it back to 0. */
    private float logoAlpha;
    private boolean revealing;

    BootView(Context context) {
        super(context);
        setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO);
        setVisibility(GONE);
    }

    /** Black screen, the firmware logo fading in, ready for the guest to start. */
    void showBoot(File firmwareRoot) {
        loadLogo(firmwareRoot);
        cancelAnimator();
        revealing = false;
        logoAlpha = 0f;
        setVisibility(VISIBLE);
        invalidate();
        ValueAnimator fade = ValueAnimator.ofFloat(0f, 1f);
        fade.setDuration(FADE_IN_MS);
        fade.setInterpolator(new DecelerateInterpolator());
        fade.addUpdateListener(value -> {
            logoAlpha = (float) value.getAnimatedValue();
            invalidate();
        });
        animator = fade;
        fade.start();
    }

    /** Fades the boot screen out into the first guest frame, then calls `finished`. */
    void startReveal(Runnable finished) {
        cancelAnimator();
        revealing = true;
        ValueAnimator fade = ValueAnimator.ofFloat(1f, 0f);
        fade.setDuration(REVEAL_MS);
        fade.setInterpolator(new DecelerateInterpolator());
        fade.addUpdateListener(value -> {
            logoAlpha = (float) value.getAnimatedValue();
            invalidate();
        });
        fade.addListener(new AnimatorListenerAdapter() {
            @Override
            public void onAnimationEnd(Animator animation) {
                if (animator != animation) return;
                animator = null;
                revealing = false;
                logoAlpha = 0f;
                setVisibility(GONE);
                if (finished != null) finished.run();
            }
        });
        animator = fade;
        fade.start();
    }

    /** Stops an appearance or navigation change from leaving a half-faded logo. */
    void hideBoot() {
        cancelAnimator();
        revealing = false;
        logoAlpha = 0f;
        setVisibility(GONE);
    }

    private void cancelAnimator() {
        ValueAnimator running = animator;
        animator = null;
        if (running != null) running.cancel();
    }

    private void loadLogo(File firmwareRoot) {
        String root = firmwareRoot == null ? null : firmwareRoot.getAbsolutePath();
        // Only a successful load is cached: firmware imported before the
        // extraction existed has no .retrobox-boot-logo, and a failed
        // fallback must not stick for the life of the window.
        if (root != null && root.equals(logoRoot) && logo != null) return;
        logoRoot = root;
        logo = null;
        if (firmwareRoot == null) return;
        try {
            File extracted = new File(firmwareRoot, ".retrobox-boot-logo");
            if (extracted.isFile() && loadExtracted(extracted)) {
                DiagnosticLog.write("Boot logo: firmware applelogo image");
                return;
            }
            for (String path : LOGO_PATHS) {
                File artwork = new File(firmwareRoot, path);
                if (artwork.isFile() && loadPng(artwork)) {
                    DiagnosticLog.write("Boot logo: " + path);
                    return;
                }
            }
            // Older imports: the artwork's exact home varies by build, so
            // look for the firmware's own apple-logo file rather than
            // trusting the paths above.
            File found = findLogoArtwork(new File(firmwareRoot, "System/Library"), 4);
            if (found != null && loadPng(found)) {
                DiagnosticLog.write("Boot logo: " + found.getAbsolutePath()
                    .substring(firmwareRoot.getAbsolutePath().length() + 1));
                return;
            }
            DiagnosticLog.write("Boot logo: none found in firmware, black boot screen");
        } catch (IOException | RuntimeException error) {
            logo = null;
            DiagnosticLog.write("Boot logo: load failed: " + error);
        }
    }

    /** Finds an apple-logo PNG under `dir`, preferring the @2x iPhone artwork. */
    private static File findLogoArtwork(File dir, int depth) {
        File[] children = dir.listFiles();
        if (children == null) return null;
        File fallback = null;
        for (File child : children) {
            String name = child.getName().toLowerCase(java.util.Locale.ROOT);
            if (child.isFile() && name.contains("apple-logo") && name.endsWith(".png")) {
                if (name.contains("@2x") && name.contains("iphone")) return child;
                if (fallback == null) fallback = child;
            }
        }
        if (depth <= 0) return fallback;
        for (File child : children) {
            if (child.isDirectory()) {
                File found = findLogoArtwork(child, depth - 1);
                if (found != null && found.getName().toLowerCase(java.util.Locale.ROOT)
                        .contains("@2x")) return found;
                if (fallback == null) fallback = found;
            }
        }
        return fallback;
    }

    /** The applelogo image extracted from the IPSW at import time. */
    private boolean loadExtracted(File file) throws IOException {
        byte[] data = readAll(file);
        if (data.length < 12 || data[0] != 'R' || data[1] != 'B' || data[2] != 'L' || data[3] != '1') {
            return false;
        }
        int width = u16(data, 4);
        int height = u16(data, 6);
        if (width == 0 || height == 0 || data.length < 12 + width * height * 4) return false;
        int[] pixels = new int[width * height];
        for (int index = 0; index < pixels.length; index++) {
            int at = 12 + index * 4;
            pixels[index] = (data[at] & 0xff) | (data[at + 1] & 0xff) << 8
                | (data[at + 2] & 0xff) << 16 | (data[at + 3] & 0xff) << 24;
        }
        logo = Bitmap.createBitmap(pixels, width, height, Bitmap.Config.ARGB_8888);
        logoOffsetX = i16(data, 8);
        logoOffsetY = i16(data, 10);
        return true;
    }

    /** The same artwork inside the root file system, for older imports. */
    private boolean loadPng(File file) throws IOException {
        byte[] data = readAll(file);
        Bitmap decoded = decodeCgbi(data);
        if (decoded == null) decoded = BitmapFactory.decodeByteArray(data, 0, data.length);
        if (decoded == null) return false;
        logo = decoded;
        // The stock 132x164 artwork sits where the boot image puts it.
        boolean stock = decoded.getWidth() == 132 && decoded.getHeight() == 164;
        logoOffsetX = stock ? 1 : 0;
        logoOffsetY = stock ? -72 : 0;
        return true;
    }

    /**
     * Apple's CgBI PNG variant: raw-deflate IDAT, BGRA premultiplied
     * pixels. Returns null for ordinary PNGs, which BitmapFactory reads.
     */
    private static Bitmap decodeCgbi(byte[] data) {
        if (data.length < 8) return null;
        int width = 0;
        int height = 0;
        int colorType = -1;
        boolean cgbi = false;
        ByteArrayOutputStream idat = new ByteArrayOutputStream();
        for (int at = 8; at + 12 <= data.length; ) {
            int length = (int) u32(data, at);
            if (length < 0 || at + 12 + length > data.length) return null;
            String type = new String(data, at + 4, 4, java.nio.charset.StandardCharsets.US_ASCII);
            if (type.equals("CgBI")) cgbi = true;
            if (type.equals("IHDR") && length >= 10) {
                width = (int) u32(data, at + 8);
                height = (int) u32(data, at + 12);
                if (data[at + 16] != 8) return null;
                colorType = data[at + 17] & 0xff;
            }
            if (type.equals("IDAT")) idat.write(data, at + 8, length);
            at += 12 + length;
        }
        if (!cgbi || width <= 0 || height <= 0 || (colorType != 6 && colorType != 2)) return null;
        int channels = colorType == 6 ? 4 : 3;
        int stride = width * channels;
        byte[] raw = new byte[(stride + 1) * height];
        // CgBI IDAT is raw deflate; try that first, then plain zlib, so a
        // build that wraps it the other way still shows its own logo.
        boolean inflated = false;
        for (boolean nowrap : new boolean[] {true, false}) {
            Inflater inflater = new Inflater(nowrap);
            inflater.setInput(idat.toByteArray());
            try {
                int done = 0;
                while (done < raw.length) {
                    int count = inflater.inflate(raw, done, raw.length - done);
                    if (count == 0) break;
                    done += count;
                }
                inflated = done == raw.length;
            } catch (java.util.zip.DataFormatException ignored) {
                inflated = false;
            } finally {
                inflater.end();
            }
            if (inflated) break;
        }
        if (!inflated) return null;
        int[] pixels = new int[width * height];
        byte[] previous = new byte[stride];
        for (int y = 0; y < height; y++) {
            int rowAt = y * (stride + 1);
            int filter = raw[rowAt] & 0xff;
            byte[] row = new byte[stride];
            for (int x = 0; x < stride; x++) {
                int value = raw[rowAt + 1 + x] & 0xff;
                int left = x >= channels ? row[x - channels] & 0xff : 0;
                int up = previous[x] & 0xff;
                int upLeft = x >= channels ? previous[x - channels] & 0xff : 0;
                switch (filter) {
                    case 0: break;
                    case 1: value += left; break;
                    case 2: value += up; break;
                    case 3: value += (left + up) / 2; break;
                    case 4: value += paeth(left, up, upLeft); break;
                    default: return null;
                }
                row[x] = (byte) value;
            }
            previous = row;
            for (int x = 0; x < width; x++) {
                int at = x * channels;
                int blue = row[at] & 0xff;
                int green = row[at + 1] & 0xff;
                int red = row[at + 2] & 0xff;
                int alpha = channels == 4 ? row[at + 3] & 0xff : 255;
                if (alpha > 0 && alpha < 255) {
                    red = Math.min(255, red * 255 / alpha);
                    green = Math.min(255, green * 255 / alpha);
                    blue = Math.min(255, blue * 255 / alpha);
                }
                pixels[y * width + x] = alpha << 24 | red << 16 | green << 8 | blue;
            }
        }
        return Bitmap.createBitmap(pixels, width, height, Bitmap.Config.ARGB_8888);
    }

    private static int paeth(int left, int up, int upLeft) {
        int estimate = left + up - upLeft;
        int leftDistance = Math.abs(estimate - left);
        int upDistance = Math.abs(estimate - up);
        int upLeftDistance = Math.abs(estimate - upLeft);
        if (leftDistance <= upDistance && leftDistance <= upLeftDistance) return left;
        return upDistance <= upLeftDistance ? up : upLeft;
    }

    private static byte[] readAll(File file) throws IOException {
        try (InputStream input = new FileInputStream(file);
             ByteArrayOutputStream output = new ByteArrayOutputStream()) {
            byte[] buffer = new byte[8192];
            for (int count; (count = input.read(buffer)) != -1; ) output.write(buffer, 0, count);
            return output.toByteArray();
        }
    }

    private static int u16(byte[] data, int at) {
        return (data[at] & 0xff) | (data[at + 1] & 0xff) << 8;
    }

    private static int i16(byte[] data, int at) {
        return (short) u16(data, at);
    }

    private static long u32(byte[] data, int at) {
        return (data[at] & 0xffL) << 24 | (data[at + 1] & 0xffL) << 16
            | (data[at + 2] & 0xffL) << 8 | data[at + 3] & 0xffL;
    }

    @Override
    protected void onSizeChanged(int width, int height, int previousWidth, int previousHeight) {
        super.onSizeChanged(width, height, previousWidth, previousHeight);
        float scale = Math.min((float) width / IosGuestHost.GUEST_WIDTH,
            (float) height / IosGuestHost.GUEST_HEIGHT);
        float left = (width - IosGuestHost.GUEST_WIDTH * scale) / 2f;
        float top = (height - IosGuestHost.GUEST_HEIGHT * scale) / 2f;
        bounds.set(left, top, width - left, height - top);
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        // The whole host screen goes black, letterbox included, like real boot.
        backgroundPaint.setColor(Color.BLACK);
        backgroundPaint.setAlpha(revealing ? Math.round(255f * logoAlpha) : 255);
        canvas.drawRect(0, 0, getWidth(), getHeight(), backgroundPaint);
        if (bounds.isEmpty() || logo == null || logoAlpha <= 0f) return;

        // Original size and position on the 640x960 panel, scaled with
        // the guest screen and nothing else.
        float scaleX = bounds.width() / PANEL_WIDTH;
        float scaleY = bounds.height() / PANEL_HEIGHT;
        float left = bounds.left + ((PANEL_WIDTH - logo.getWidth()) / 2f + logoOffsetX) * scaleX;
        float top = bounds.top + ((PANEL_HEIGHT - logo.getHeight()) / 2f + logoOffsetY) * scaleY;
        logoBounds.set(left, top, left + logo.getWidth() * scaleX, top + logo.getHeight() * scaleY);
        logoPaint.setAlpha(Math.round(255f * logoAlpha));
        canvas.drawBitmap(logo, null, logoBounds, logoPaint);
    }
}
