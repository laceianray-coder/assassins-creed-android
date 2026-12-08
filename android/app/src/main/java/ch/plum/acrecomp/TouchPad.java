package ch.plum.acrecomp;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.view.HapticFeedbackConstants;
import android.view.MotionEvent;
import android.view.View;

/**
 * On-screen Xbox-style gamepad for devices without a controller (phones, tablets), laid out for
 * the game's controls:
 *   - left: a floating analog stick (move), wherever the thumb lands in the lower-left area
 *   - right: dragging on free screen turns the camera (right stick, proportional to the drag)
 *   - A B X Y face buttons (legs, empty hand, weapon hand, head), LT held (target lock),
 *     RT as a latch ("HOCH": high profile stays on until tapped again), LB / RB
 *   - a small D-pad (weapons) and BACK (map) / START (menu)
 * It reports a complete XInput state through {@link Listener}.
 */
public class TouchPad extends View {
    public interface Listener { void onPad(int buttons, int lt, int rt, int lx, int ly, int rx, int ry); }
    public interface TapListener { void onTap(float nx, float ny); }

    static final int DUP = 0x0001, DDOWN = 0x0002, DLEFT = 0x0004, DRIGHT = 0x0008, START = 0x0010, BACK = 0x0020,
            LB = 0x0100, RB = 0x0200, A = 0x1000, B = 0x2000, X = 0x4000, Y = 0x8000;
    static final int LT = -1, RT = -2;

    /** A round button: centre and radius as fractions of the view height; x from the right edge when right=true. */
    static final class Btn {
        String label; final int bit; final boolean right; final float fx, fy, fr; final int color;
        float cx, cy, r; int pointer = -1;
        Btn(String label, int bit, boolean right, float fx, float fy, float fr, int color) {
            this.label = label; this.bit = bit; this.right = right; this.fx = fx; this.fy = fy; this.fr = fr; this.color = color;
        }
    }
    private static final int GREEN = Color.rgb(96, 186, 70), RED = Color.rgb(214, 64, 52), BLUE = Color.rgb(64, 128, 222),
            YELLOW = Color.rgb(232, 190, 40), GREY = Color.rgb(200, 204, 212);
    private final Btn[] btns = {
            new Btn("A", A, true, 0.30f, 0.80f, 0.075f, GREEN),
            new Btn("B", B, true, 0.15f, 0.65f, 0.075f, RED),
            new Btn("X", X, true, 0.45f, 0.65f, 0.075f, BLUE),
            new Btn("Y", Y, true, 0.30f, 0.50f, 0.075f, YELLOW),
            new Btn(S.t(R.string.touch_high), RT, true, 0.13f, 0.30f, 0.085f, GREY),
            new Btn(S.t(R.string.touch_lock), LT, true, 0.36f, 0.27f, 0.07f, GREY),
            new Btn("RB", RB, true, 0.13f, 0.11f, 0.055f, GREY),
            new Btn("LB", LB, true, 0.36f, 0.09f, 0.055f, GREY),
            new Btn("☰", START, true, 0.62f, 0.07f, 0.045f, GREY),
            new Btn("◫", BACK, false, 0.62f, 0.07f, 0.045f, GREY),
            new Btn("▲", DUP, false, 0.22f, 0.11f, 0.045f, GREY),
            new Btn("▼", DDOWN, false, 0.22f, 0.31f, 0.045f, GREY),
            new Btn("◀", DLEFT, false, 0.12f, 0.21f, 0.045f, GREY),
            new Btn("▶", DRIGHT, false, 0.32f, 0.21f, 0.045f, GREY),
    };

    void refreshLabels() {
        for (Btn b : btns) {
            if (b.bit == RT) b.label = S.t(R.string.touch_high);
            else if (b.bit == LT) b.label = S.t(R.string.touch_lock);
        }
        invalidate();
    }
    private final Listener listener;
    private TapListener tapListener;
    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG), ring = new Paint(Paint.ANTI_ALIAS_FLAG), text = new Paint(Paint.ANTI_ALIAS_FLAG);
    private int stickPointer = -1, camPointer = -1;
    private float stickX0, stickY0, stickX, stickY, camX0, camY0, camX, camY;
    private float camDx, camDy;                 // smoothed drag speed -> right stick
    private boolean highProfile, stickMoved, camMoved;
    private long camLast, stickDownAt, camDownAt;
    private int lastButtons, lastLt, lastRt, lastLx, lastLy, lastRx, lastRy;

    public TouchPad(Context c, Listener l) {
        super(c);
        listener = l;
        ring.setStyle(Paint.Style.STROKE);
        text.setTextAlign(Paint.Align.CENTER);
        text.setTypeface(Typeface.create(Typeface.DEFAULT_BOLD, Typeface.BOLD));
        setHapticFeedbackEnabled(true);
    }

    public void setTapListener(TapListener tl) { tapListener = tl; }

    private float stickRadius() { return getHeight() * 0.13f; }
    private boolean inStickZone(float x, float y) { return x < getWidth() * 0.40f && y > getHeight() * 0.42f; }
    private boolean inCameraZone(float x, float y) { return x > getWidth() * 0.40f; }

    @Override protected void onSizeChanged(int w, int h, int ow, int oh) {
        for (Btn b : btns) { b.r = b.fr * h; b.cx = b.right ? w - b.fx * h : b.fx * h; b.cy = b.fy * h; }
        ring.setStrokeWidth(Math.max(2f, h * 0.004f));
    }

    private Btn hit(float x, float y) {
        for (Btn b : btns) { float dx = x - b.cx, dy = y - b.cy, rr = b.r * 1.2f; if (dx * dx + dy * dy <= rr * rr) return b; }
        return null;
    }

    @Override public boolean onTouchEvent(MotionEvent e) {
        int act = e.getActionMasked(), idx = e.getActionIndex(), id = e.getPointerId(idx);
        switch (act) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN: {
                float x = e.getX(idx), y = e.getY(idx);
                Btn b = hit(x, y);
                if (b != null && b.pointer < 0) {
                    b.pointer = id;
                    if (b.bit == RT) highProfile = !highProfile;
                    performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
                } else if (b == null && stickPointer < 0 && inStickZone(x, y)) {
                    stickPointer = id; stickX0 = stickX = x; stickY0 = stickY = y;
                    stickMoved = false; stickDownAt = e.getEventTime();
                } else if (b == null && camPointer < 0 && inCameraZone(x, y)) {
                    camPointer = id; camX0 = camX = x; camY0 = camY = y; camDx = camDy = 0;
                    camMoved = false; camDownAt = camLast = e.getEventTime();
                } else if (act == MotionEvent.ACTION_DOWN) return false;
                break;
            }
            case MotionEvent.ACTION_MOVE: {
                float tapSlop = Math.max(18f, getHeight() * 0.02f);
                for (int i = 0; i < e.getPointerCount(); i++) {
                    int pid = e.getPointerId(i);
                    if (pid == stickPointer) {
                        stickX = e.getX(i); stickY = e.getY(i);
                        if (Math.hypot(stickX - stickX0, stickY - stickY0) > tapSlop) stickMoved = true;
                    } else if (pid == camPointer) {
                        float nx = e.getX(i), ny = e.getY(i);
                        if (Math.hypot(nx - camX0, ny - camY0) > tapSlop) camMoved = true;
                        float dt = Math.max(8f, e.getEventTime() - camLast);
                        float vx = (nx - camX) / dt, vy = (ny - camY) / dt;   // px per ms
                        camDx = camDx * 0.5f + vx * 0.5f; camDy = camDy * 0.5f + vy * 0.5f;
                        camX = nx; camY = ny; camLast = e.getEventTime();
                    }
                }
                break;
            }
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP:
            case MotionEvent.ACTION_CANCEL:
                if (act == MotionEvent.ACTION_CANCEL) { reset(); break; }
                if (id == stickPointer) {
                    if (!stickMoved && e.getEventTime() - stickDownAt < 280 && tapListener != null && getWidth() > 0 && getHeight() > 0)
                        tapListener.onTap(stickX0 / getWidth(), stickY0 / getHeight());
                    stickPointer = -1;
                }
                if (id == camPointer) {
                    if (!camMoved && e.getEventTime() - camDownAt < 280 && tapListener != null && getWidth() > 0 && getHeight() > 0)
                        tapListener.onTap(camX0 / getWidth(), camY0 / getHeight());
                    camPointer = -1; camDx = camDy = 0;
                }
                for (Btn b : btns) if (b.pointer == id) b.pointer = -1;
                break;
        }
        report();
        invalidate();
        return true;
    }

    void reset() {
        stickPointer = camPointer = -1; camDx = camDy = 0; highProfile = false;
        for (Btn b : btns) b.pointer = -1;
        report();
        invalidate();
    }

    private static int clamp(float v) { return Math.max(-32767, Math.min(32767, Math.round(v))); }

    private void report() {
        int buttons = 0, lt = 0, rt = highProfile ? 255 : 0, lx = 0, ly = 0, rx = 0, ry = 0;
        for (Btn b : btns) {
            if (b.pointer < 0) continue;
            if (b.bit == LT) lt = 255; else if (b.bit != RT) buttons |= b.bit;
        }
        if (stickPointer >= 0) {
            float r = stickRadius(), dx = (stickX - stickX0) / r, dy = (stickY - stickY0) / r;
            float len = (float) Math.hypot(dx, dy);
            if (len > 1f) { dx /= len; dy /= len; }
            lx = clamp(dx * 32767f); ly = clamp(-dy * 32767f);
        }
        if (camPointer >= 0) {   // ~1.2 px/ms of drag = full deflection
            rx = clamp(camDx / 1.2f * 32767f); ry = clamp(-camDy / 1.2f * 32767f);
        }
        if (buttons != lastButtons || lt != lastLt || rt != lastRt || lx != lastLx || ly != lastLy || rx != lastRx || ry != lastRy) {
            lastButtons = buttons; lastLt = lt; lastRt = rt; lastLx = lx; lastLy = ly; lastRx = rx; lastRy = ry;
            listener.onPad(buttons, lt, rt, lx, ly, rx, ry);
        }
        // a camera drag that stops moving must stop turning: decay while the finger rests
        if (camPointer >= 0 && (camDx != 0 || camDy != 0)) {
            removeCallbacks(decay); postDelayed(decay, 40);
        }
    }
    private final Runnable decay = () -> {
        if (camPointer < 0) return;
        camDx *= 0.6f; camDy *= 0.6f;
        if (Math.abs(camDx) < 0.02f && Math.abs(camDy) < 0.02f) { camDx = camDy = 0; }
        report();
    };

    @Override protected void onDraw(Canvas c) {
        float h = getHeight();
        text.setTextSize(h * 0.035f);
        for (Btn b : btns) {
            boolean on = b.pointer >= 0 || (b.bit == RT && highProfile);
            fill.setColor(on ? Color.argb(150, Color.red(b.color), Color.green(b.color), Color.blue(b.color)) : Color.argb(46, 255, 255, 255));
            c.drawCircle(b.cx, b.cy, b.r, fill);
            ring.setColor(Color.argb(on ? 230 : 120, Color.red(b.color), Color.green(b.color), Color.blue(b.color)));
            c.drawCircle(b.cx, b.cy, b.r, ring);
            text.setColor(Color.argb(on ? 255 : 200, 255, 255, 255));
            text.setTextSize(h * (b.label.length() > 2 ? 0.026f : 0.04f));
            c.drawText(b.label, b.cx, b.cy + text.getTextSize() * 0.36f, text);
        }
        if (stickPointer >= 0) {
            float r = stickRadius();
            fill.setColor(Color.argb(40, 255, 255, 255)); c.drawCircle(stickX0, stickY0, r, fill);
            ring.setColor(Color.argb(140, 255, 255, 255)); c.drawCircle(stickX0, stickY0, r, ring);
            float dx = stickX - stickX0, dy = stickY - stickY0, len = (float) Math.hypot(dx, dy);
            if (len > r) { dx = dx / len * r; dy = dy / len * r; }
            fill.setColor(Color.argb(140, 255, 255, 255)); c.drawCircle(stickX0 + dx, stickY0 + dy, r * 0.42f, fill);
        } else {
            ring.setColor(Color.argb(60, 255, 255, 255));
            float r = stickRadius();
            c.drawCircle(getWidth() * 0.16f, h * 0.74f, r, ring);
        }
    }
}
