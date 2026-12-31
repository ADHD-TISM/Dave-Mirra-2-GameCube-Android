package dm2gc.app;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.RectF;
import android.util.SparseArray;
import android.view.MotionEvent;
import android.view.View;

/** On-screen GameCube controls (after the PS2 port's TouchPad): a stick on the left (also the
 *  d-pad), the big A with B, X and Y around it on the right, L and R in the top corners, Z
 *  under R, and Select and Start (both together: the app's menu). They hide while a real pad is used; a touch brings them back. */
final class TouchPad extends View {
    interface Sink { void touch(int buttons, float sx, float sy); }
    private static final int STICK = -1;
    private static final class Btn {
        final int bit; final String label; final boolean round; final int color; final RectF r = new RectF();
        Btn(int bit, String label, boolean round, int color) { this.bit = bit; this.label = label; this.round = round; this.color = color; }
    }
    private final Btn[] btns = {
        new Btn(GameActivity.B_A, "A", true, 0xff2fb36a), new Btn(GameActivity.B_B, "B", true, 0xffe0484a),
        new Btn(GameActivity.B_X, "X", true, 0xffd0d0d0), new Btn(GameActivity.B_Y, "Y", true, 0xffd0d0d0),
        new Btn(GameActivity.B_L, "L", false, 0), new Btn(GameActivity.B_R, "R", false, 0),
        new Btn(GameActivity.B_Z, "Z", false, 0xff8a6ad8), new Btn(GameActivity.B_START, "START", false, 0),
        new Btn(GameActivity.B_SELECT, "SELECT", false, 0),
    };
    private final Sink sink;
    private final SparseArray<Integer> owner = new SparseArray<>();   // pointer id -> button bit, or STICK
    private int stickId = -1, held;
    private float sx, sy, kx, ky, hx, hy, unit;   // stick centre, knob, home (the locked place)
    private boolean hidden;
    boolean locked;   // the stick stays at home instead of following the thumb
    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG), line = new Paint(Paint.ANTI_ALIAS_FLAG), text = new Paint(Paint.ANTI_ALIAS_FLAG);

    TouchPad(Context c, Sink sink) {
        super(c);
        this.sink = sink;
        fill.setStyle(Paint.Style.FILL);
        line.setStyle(Paint.Style.STROKE);
        text.setTextAlign(Paint.Align.CENTER);
        text.setFakeBoldText(true);
    }

    /** A real pad was used: hide (and let go of everything). */
    void padUsed() {
        if (hidden) return;
        hidden = true;
        release();
    }

    void setLocked(boolean l) {
        locked = l;
        if (stickId < 0) { sx = kx = hx; sy = ky = hy; invalidate(); }   // show it at home at once
    }

    /** Lets go of everything, fingers still down included. */
    void release() {
        held = 0; stickId = -1; owner.clear(); kx = sx; ky = sy;
        sink.touch(0, 0, 0);
        invalidate();
    }

    @Override protected void onSizeChanged(int w, int h, int ow, int oh) {
        unit = Math.min(w, h) / 10f;
        float u = unit, ax = w - 2.6f * u, ay = h - 2.6f * u;
        circle(0, ax, ay, 0.95f * u);                    // A
        circle(1, ax - 1.6f * u, ay + 0.9f * u, 0.55f * u); // B: lower left of A
        circle(2, ax + 1.55f * u, ay - 0.35f * u, 0.55f * u); // X: right of A
        circle(3, ax - 0.25f * u, ay - 1.55f * u, 0.55f * u); // Y: above A
        rect(4, 1.4f * u, 0.8f * u, 1.0f * u, 0.45f * u);  // L
        rect(5, w - 1.4f * u, 0.8f * u, 1.0f * u, 0.45f * u); // R
        rect(6, w - 1.4f * u, 2.0f * u, 0.7f * u, 0.38f * u); // Z
        rect(7, w / 2f + u, h - 0.7f * u, 0.9f * u, 0.38f * u);  // START
        rect(8, w / 2f - u, h - 0.7f * u, 0.9f * u, 0.38f * u);  // SELECT
        sx = kx = hx = 2.4f * u; sy = ky = hy = h - 2.6f * u;
        line.setStrokeWidth(Math.max(2, u / 20));
    }
    private void circle(int i, float x, float y, float r) { btns[i].r.set(x - r, y - r, x + r, y + r); }
    private void rect(int i, float x, float y, float hw, float hh) { btns[i].r.set(x - hw, y - hh, x + hw, y + hh); }

    private int hit(float x, float y) {
        float slack = unit * 0.25f;
        for (Btn b : btns) if (x >= b.r.left - slack && x <= b.r.right + slack && y >= b.r.top - slack && y <= b.r.bottom + slack) return b.bit;
        return 0;
    }

    @Override public boolean onTouchEvent(MotionEvent e) {
        if (hidden) { hidden = false; invalidate(); }
        int a = e.getActionMasked();
        if (a == MotionEvent.ACTION_DOWN || a == MotionEvent.ACTION_POINTER_DOWN) {
            int i = e.getActionIndex(), id = e.getPointerId(i);
            float x = e.getX(i), y = e.getY(i);
            int b = hit(x, y);
            if (b != 0) owner.put(id, b);
            else if (locked && stickId < 0 && Math.hypot(x - hx, y - hy) < 2.2f * unit) {   // locked: a touch on or near the stick
                stickId = id; owner.put(id, STICK); sx = hx; sy = hy; kx = x; ky = y;
            } else if (!locked && x < getWidth() / 2f && y > getHeight() * 0.3f && stickId < 0) {   // the stick starts where the thumb lands
                stickId = id; owner.put(id, STICK); sx = kx = x; sy = ky = y;
            }
        } else if (a == MotionEvent.ACTION_MOVE) {
            for (int i = 0; i < e.getPointerCount(); i++) {
                Integer o = owner.get(e.getPointerId(i));
                if (o == null) continue;
                if (o == STICK) { kx = e.getX(i); ky = e.getY(i); }
                else { int b = hit(e.getX(i), e.getY(i)); if (b != 0) owner.put(e.getPointerId(i), b); }   // slide between buttons
            }
        } else if (a == MotionEvent.ACTION_UP || a == MotionEvent.ACTION_POINTER_UP || a == MotionEvent.ACTION_CANCEL) {
            if (a == MotionEvent.ACTION_CANCEL) { owner.clear(); stickId = -1; }
            else {
                int id = e.getPointerId(e.getActionIndex());
                if (id == stickId) stickId = -1;
                owner.remove(id);
            }
        }
        held = 0;
        for (int i = 0; i < owner.size(); i++) { int b = owner.valueAt(i); if (b != STICK) held |= b; }
        if (stickId < 0) { kx = sx; ky = sy; }
        float r = 1.4f * unit, dx = r > 0 ? (kx - sx) / r : 0, dy = r > 0 ? (ky - sy) / r : 0;
        float m = (float) Math.hypot(dx, dy);
        if (m > 1) { dx /= m; dy /= m; }
        int dpad = (dx < -0.55f ? GameActivity.B_LEFT : dx > 0.55f ? GameActivity.B_RIGHT : 0)
                 | (dy < -0.55f ? GameActivity.B_UP : dy > 0.55f ? GameActivity.B_DOWN : 0);
        sink.touch(held | dpad, dx, dy);
        invalidate();
        return true;
    }

    @Override protected void onDraw(Canvas c) {
        if (hidden) return;
        fill.setColor(0x30ffffff); line.setColor(0x60ffffff);
        c.drawCircle(sx, sy, 1.4f * unit, fill); c.drawCircle(sx, sy, 1.4f * unit, line);
        float dx = kx - sx, dy = ky - sy, m = (float) Math.hypot(dx, dy), lim = 1.4f * unit;
        if (m > lim) { dx *= lim / m; dy *= lim / m; }
        fill.setColor(stickId >= 0 ? 0x90ffffff : 0x60ffffff);
        c.drawCircle(sx + dx, sy + dy, 0.65f * unit, fill);
        for (Btn b : btns) {
            boolean on = (held & b.bit) != 0;
            int col = b.color != 0 ? b.color : 0xffffffff;
            fill.setColor((col & 0x00ffffff) | (on ? 0xa0000000 : 0x40000000));
            if (b.round) { c.drawOval(b.r, fill); c.drawOval(b.r, line); }
            else { float rr = unit * 0.25f; c.drawRoundRect(b.r, rr, rr, fill); c.drawRoundRect(b.r, rr, rr, line); }
            float ts = b.label.length() > 2 ? 0.34f * unit : b.bit == GameActivity.B_A ? 0.8f * unit : 0.5f * unit;
            text.setTextSize(ts);
            text.setColor(0xddffffff);
            c.drawText(b.label, b.r.centerX(), b.r.centerY() + ts * 0.36f, text);
        }
    }
}
