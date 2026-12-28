package dev.portquarry.android;

import android.animation.Animator;
import android.animation.AnimatorListenerAdapter;
import android.animation.ValueAnimator;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.LinearGradient;
import android.graphics.Matrix;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;
import android.graphics.Shader;
import android.view.View;
import android.view.animation.DecelerateInterpolator;

/**
 * Native iOS 6 boot shape: a silver apple silhouette centered on black,
 * fading in as the guest starts and fading out into the first guest frame
 * (the lock screen). No growth, no progress bar, no host logo — that is
 * how the real iPhone 4 boots. The silhouette is drawn, not bundled.
 */
final class BootView extends View {
    private static final long FADE_IN_MS = 350;
    private static final long REVEAL_MS = 450;
    // The boot logo is roughly a quarter of the 320-point guest width.
    private static final float ARTWORK_WIDTH = 0.24f;

    private final Paint backgroundPaint = new Paint();
    private final Paint logoPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF bounds = new RectF();
    private final Path logo = appleSilhouette();
    private ValueAnimator animator;
    /** 0 = black only, 1 = logo fully shown; reveal runs it back to 0. */
    private float logoAlpha;
    private boolean revealing;

    BootView(Context context) {
        super(context);
        setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO);
        setVisibility(GONE);
    }

    /** Black screen, logo fading in, ready for the guest to start. */
    void showBoot() {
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
        if (bounds.isEmpty() || logoAlpha <= 0f) return;

        float width = bounds.width() * ARTWORK_WIDTH;
        float scale = width / 100f;
        float centerX = bounds.centerX();
        float centerY = bounds.centerY();
        logoPaint.setShader(new LinearGradient(0, -50f * scale, 0, 50f * scale,
            0xfff2f2f4, 0xff9a9aa0, Shader.TileMode.CLAMP));
        logoPaint.setAlpha(Math.round(255f * logoAlpha));
        canvas.save();
        canvas.translate(centerX, centerY);
        canvas.scale(scale, scale);
        canvas.translate(-50f, -50f);
        canvas.drawPath(logo, logoPaint);
        canvas.restore();
    }

    /** Apple-with-bite silhouette in a 100x100 box, leaf included. */
    private static Path appleSilhouette() {
        Path body = new Path();
        body.moveTo(50f, 34f);
        body.cubicTo(43f, 24f, 29f, 20f, 19f, 30f);
        body.cubicTo(7f, 42f, 9f, 64f, 19f, 80f);
        body.cubicTo(27f, 92f, 37f, 96f, 45f, 92f);
        body.cubicTo(48f, 90.5f, 52f, 90.5f, 55f, 92f);
        body.cubicTo(63f, 96f, 73f, 92f, 81f, 80f);
        body.cubicTo(91f, 64f, 93f, 42f, 81f, 30f);
        body.cubicTo(71f, 20f, 57f, 24f, 50f, 34f);
        body.close();
        // The bite.
        Path bite = new Path();
        bite.addCircle(90f, 46f, 13f, Path.Direction.CW);
        body.op(bite, Path.Op.DIFFERENCE);
        // The leaf, tilted.
        Path leaf = new Path();
        leaf.addOval(new RectF(51f, 2f, 65f, 28f), Path.Direction.CW);
        Matrix tilt = new Matrix();
        tilt.setRotate(35f, 58f, 15f);
        leaf.transform(tilt);
        body.addPath(leaf);
        return body;
    }
}
