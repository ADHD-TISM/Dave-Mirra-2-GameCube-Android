package dm2gc.app;

import android.content.Context;
import android.content.res.ColorStateList;
import android.graphics.Canvas;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RadialGradient;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.StateListDrawable;
import android.view.Gravity;
import android.view.View;
import android.widget.TextView;

/** The look of the South Park launcher (launcher/main.cpp there): a night sky, white text, yellow main buttons,
 *  see-through white ones, a light blue ring where the gamepad is. Sizes are in its design units (1280x800). */
final class Look {
    static final int YELLOW = 0xFFFFC93C, INK = 0xFF0C1430, WHITE = 0xFFFFFFFF, SOFT = 0xFFC3D0EC, GREEN = 0xFF58D68D, RING = 0xFF8FD3FF;
    static final Typeface FONT = Typeface.create("sans-serif-medium", Typeface.NORMAL);   // Roboto Medium, as there
    static final float BODY = 22, SMALL = 18, BIG = 36, TITLE = 76;
    static float S = 1;   // pixels per design unit

    static void scale(Context c) {
        android.util.DisplayMetrics m = c.getResources().getDisplayMetrics();
        int w = Math.max(m.widthPixels, m.heightPixels), h = Math.min(m.widthPixels, m.heightPixels);   // the app is landscape
        S = Math.max(0.5f, Math.min(w / 1280f, h / 800f));
    }

    static int px(float units) { return Math.round(units * S); }
    static int alpha(int rgb, int a) { return (a << 24) | (rgb & 0xFFFFFF); }

    static TextView label(Context c, String text, float size, int color) {
        TextView t = new TextView(c);
        t.setText(text);
        t.setTypeface(FONT);
        t.setTextSize(android.util.TypedValue.COMPLEX_UNIT_PX, size * S);
        t.setTextColor(color);
        return t;
    }

    private static GradientDrawable shape(int fill, int stroke, float strokeW, float round) {
        GradientDrawable g = new GradientDrawable();
        g.setColor(fill);
        g.setCornerRadius(round);
        if (strokeW > 0) g.setStroke(Math.max(1, Math.round(strokeW)), stroke);
        return g;
    }

    /** strong: the yellow one. on: a chosen choice (yellow too). */
    static TextView button(Context c, String text, float tall, float size, boolean strong, Runnable click) {
        TextView b = label(c, text, size, WHITE);
        b.setGravity(Gravity.CENTER);
        b.setFocusable(true);
        b.setClickable(true);
        b.setMinHeight(px(tall));
        b.setPadding(px(22), 0, px(22), 0);
        b.setOnClickListener(v -> click.run());
        paint(b, tall, strong);
        return b;
    }

    static void paint(TextView b, float tall, boolean filled) {
        float round = Math.min(tall * 0.32f, 18) * S;
        StateListDrawable s = new StateListDrawable();
        if (filled) {
            s.addState(new int[] {android.R.attr.state_pressed}, shape(0xFFE5AE1F, 0, 0, round));
            s.addState(new int[] {android.R.attr.state_focused}, shape(0xFFFFD766, RING, 3 * S, round));
            s.addState(new int[] {}, shape(YELLOW, 0, 0, round));
            b.setTextColor(INK);
        } else {
            s.addState(new int[] {android.R.attr.state_pressed}, shape(alpha(WHITE, 70), alpha(WHITE, 46), S, round));
            s.addState(new int[] {android.R.attr.state_focused}, shape(alpha(WHITE, 52), RING, 3 * S, round));
            s.addState(new int[] {}, shape(alpha(WHITE, 30), alpha(WHITE, 46), S, round));
            b.setTextColor(WHITE);
        }
        b.setBackground(s);
    }

    /** The settings pages' panel: dark blue, see-through, rounded. */
    static void panel(View v) {
        v.setBackground(shape(alpha(0x081030, 170), 0, 0, 16 * S));
        v.setPadding(px(28), px(24), px(28), px(24));
    }

    static void tint(android.widget.SeekBar s) {
        s.setProgressTintList(ColorStateList.valueOf(YELLOW));
        s.setThumbTintList(ColorStateList.valueOf(YELLOW));
        s.setProgressBackgroundTintList(ColorStateList.valueOf(alpha(WHITE, 90)));
        StateListDrawable ring = new StateListDrawable();   // the gamepad ring, not the system's focus box
        ring.addState(new int[] {android.R.attr.state_focused}, shape(0, RING, 3 * S, 12 * S));
        ring.addState(new int[] {}, shape(0, 0, 0, 0));
        s.setBackground(ring);
    }

    /** A bar: part done in yellow, or a moving piece when the size is not known (part < 0). */
    static final class Bar extends View {
        float part = -1;
        private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
        Bar(Context c) { super(c); }
        @Override protected void onDraw(Canvas cv) {
            float w = getWidth(), h = getHeight(), r = h / 2, from = 0, to = part;
            p.setColor(alpha(WHITE, 40));
            cv.drawRoundRect(0, 0, w, h, r, r, p);
            if (part < 0) { from = 0.75f * (0.5f + 0.5f * (float) Math.sin(System.currentTimeMillis() / 500.0)); to = from + 0.25f; postInvalidateOnAnimation(); }
            p.setColor(YELLOW);
            cv.drawRoundRect(w * from, 0, w * Math.min(1, to), h, r, r, p);
        }
    }

    /** The night sky behind every page: a gradient, twinkling stars, a moon and two rows of hills. */
    static final class Sky extends View {
        private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Path path = new Path();
        Sky(Context c) { super(c); }
        private static float noise(int i) { double v = Math.sin(i * 127.1) * 43758.547; return (float) (v - Math.floor(v)); }

        @Override protected void onDraw(Canvas cv) {
            float w = getWidth(), h = getHeight(), t = (System.currentTimeMillis() % 100000) / 1000f;
            p.setShader(new LinearGradient(0, 0, w * 0.3f, h, 0xFF0B1334, 0xFF4A78BE, Shader.TileMode.CLAMP));
            cv.drawRect(0, 0, w, h, p);
            p.setShader(null);
            for (int i = 0; i < 70; i++) {
                p.setColor(alpha(WHITE, 60 + (int) (60 * (1 + Math.sin(t * 1.3 + i)))));
                cv.drawCircle(noise(i) * w, noise(i + 500) * h * 0.5f, (0.7f + noise(i + 900)) * S, p);
            }
            float mx = w * 0.80f, my = h * 0.20f;
            p.setShader(new RadialGradient(mx, my, 164 * S, 0x40FFE9A8, 0x00FFE9A8, Shader.TileMode.CLAMP));
            cv.drawCircle(mx, my, 164 * S, p);
            p.setShader(null);
            p.setColor(0xFFFFEFC2);
            cv.drawCircle(mx, my, 44 * S, p);
            hill(cv, w, h, 0.78f, 26, 0.6f, 0xFF2C4F8E);
            hill(cv, w, h, 0.88f, 18, 3.4f, 0xFF1C3A6E);
            // darker on the left, where the text is
            p.setShader(new LinearGradient(0, 0, w * 0.72f, 0, alpha(0x081030, 240), alpha(0x081030, 0), Shader.TileMode.CLAMP));
            cv.drawRect(0, 0, w * 0.72f, h, p);
            p.setShader(null);
            postInvalidateDelayed(66);   // the stars: 15 pictures a second is plenty
        }

        private void hill(Canvas cv, float w, float h, float base, float swing, float phase, int color) {
            path.reset();
            path.moveTo(0, h);
            for (int i = 0; i <= 48; i++) path.lineTo(w * i / 48, h * base + (float) Math.sin(i * 6.5 / 48 + phase) * swing * S);
            path.lineTo(w, h);
            path.close();
            p.setColor(color);
            cv.drawPath(path, p);
        }
    }

    private Look() {}
}
