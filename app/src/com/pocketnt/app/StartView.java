package com.pocketnt.app;

import android.animation.ValueAnimator;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.PorterDuff;
import android.graphics.PorterDuffXfermode;
import android.graphics.Shader;
import android.graphics.drawable.Drawable;
import android.os.SystemClock;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;

/**
 * What is seen while the app starts: the picture of the app's icon comes up, and a light goes over it. It goes when what is
 * behind it is ready; a touch sends it away. The picture is a function of the time alone.
 */
final class StartView extends View {
    /** When the picture is in its place and the light has gone over it, and how often the light comes again. */
    private static final float UP = .55f, LIT = 1.5f, AGAIN = 3;
    /** Until when it stays at least: Explorer first draws the desktop white, and this is over that. */
    private static final float STAYS = 2.7f, FADE = .3f;

    private final Drawable picture;
    private final Paint back = new Paint(), light = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final boolean moves = ValueAnimator.areAnimatorsEnabled();
    private long since;        // when the first picture was drawn
    private boolean ready;
    private float leaving = -1;  // since when, in seconds

    StartView(Context c) {
        super(c);
        setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO);
        picture = c.getDrawable(R.drawable.ic_launcher_foreground);
        // Only where the picture is.
        light.setXfermode(new PorterDuffXfermode(PorterDuff.Mode.SRC_ATOP));
    }

    /** What is behind this can be seen; from any thread. */
    void ready() {
        post(() -> ready = true);
    }

    /** How far t is from a to b, 0 to 1. */
    private static float part(float t, float a, float b) {
        return Math.max(0, Math.min(1, (t - a) / (b - a)));
    }

    @Override
    protected void onSizeChanged(int w, int h, int ow, int oh) {
        Context c = getContext();
        back.setShader(new LinearGradient(0, 0, w * .6f, h, c.getColor(R.color.start), c.getColor(R.color.start_end), Shader.TileMode.CLAMP));
        // The icon's subject takes about six tenths of its picture.
        int side = Math.round(Math.min(h * .6f, w * .85f));
        picture.setBounds(-side / 2, -side / 2, side / 2, side / 2);
        float wide = side * .16f;
        light.setShader(new LinearGradient(-wide, 0, wide, wide * .5f, new int[] {0x00FFFFFF, 0x80FFFFFF, 0x00FFFFFF}, null, Shader.TileMode.CLAMP));
    }

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        if (e.getAction() == MotionEvent.ACTION_DOWN && leaving < 0) leaving = seconds();
        invalidate();
        return true;
    }

    private float seconds() {
        return since == 0 ? 0 : (SystemClock.uptimeMillis() - since) / 1000f;
    }

    @Override
    protected void onDraw(Canvas canvas) {
        if (since == 0) since = SystemClock.uptimeMillis();
        float now = seconds();
        if (leaving < 0 && ready && (now >= STAYS || !moves)) leaving = now;
        if (leaving >= 0) {
            setAlpha(1 - part(now, leaving, leaving + FADE));
            if (now >= leaving + FADE) {
                post(() -> {
                    if (getParent() instanceof ViewGroup) ((ViewGroup) getParent()).removeView(this);
                });
                return;
            }
        }
        canvas.drawPaint(back);
        canvas.save();
        canvas.translate(getWidth() / 2f, getHeight() / 2f);
        if (moves) {
            // Windows may take its time: then the light comes again now and then.
            draw(canvas, part(now, 0, UP), part(UP + Math.max(0, now - UP) % AGAIN, UP + .15f, LIT));
        } else {
            picture.draw(canvas);
        }
        canvas.restore();
        postInvalidateOnAnimation();
    }

    /** The picture, so far on its way up, with the light so far on its way over it. */
    private void draw(Canvas c, float up, float over) {
        float left = up - 1, rest = -(2.7f * left * left * left + 1.7f * left * left);  // it goes a little too far, and back
        int side = picture.getBounds().width();
        c.translate(0, (getHeight() + side) / 2f * rest);
        int layer = c.saveLayer(-side / 2f, -side / 2f, side / 2f, side / 2f, null);
        picture.draw(c);
        if (over > 0 && over < 1) {
            c.translate(side * (over - .5f) * 1.4f, 0);
            c.drawRect(-side, -side, side, side, light);
        }
        c.restoreToCount(layer);
    }
}
