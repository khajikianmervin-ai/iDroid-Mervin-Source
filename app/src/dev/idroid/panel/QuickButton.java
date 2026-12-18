// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.Matrix;
import android.graphics.drawable.Drawable;
import android.os.Build;
import android.view.DisplayCutout;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewConfiguration;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.widget.FrameLayout;
import android.widget.ImageButton;

/** Only the button takes touches. The rest of this layer lets them reach the panel. */
final class QuickButton extends FrameLayout {
    static final String ENABLED = "quick-actions-button";
    private static final String RIGHT = "quick-actions-right", HEIGHT = "quick-actions-height";
    private final SharedPreferences prefs;
    private final ImageButton button;
    private final Matrix iconMatrix = new Matrix();
    private final int margin, slop;
    private boolean right, tracking, dragging;
    private float height, downX, downY;
    private int startX, startY, x, y;

    QuickButton(Context context, SharedPreferences prefs, int label, Runnable show, Runnable home) {
        super(context);
        this.prefs = prefs;
        right = prefs.getBoolean(RIGHT, true);
        height = prefs.getFloat(HEIGHT, .55f);
        float density = getResources().getDisplayMetrics().density;
        margin = Math.round(12 * density);
        slop = ViewConfiguration.get(context).getScaledTouchSlop();
        button = new ImageButton(context);
        button.setBackgroundColor(Color.TRANSPARENT);
        button.setPadding(0, 0, 0, 0);
        button.setImageResource(R.drawable.quick_button);
        button.setScaleType(ImageButton.ScaleType.MATRIX);
        button.setContentDescription(context.getString(label));
        button.setOnClickListener(v -> show.run());
        if (home != null) button.setOnLongClickListener(v -> { home.run(); return true; });
        button.setOnTouchListener(this::touch);
        int size = Math.round(48 * density);
        addView(button, size, size);
    }

    void attach(ViewGroup parent) {
        // 和 iPad 缩放按钮一样，第一指所在的视图接收整组手势，防止第二指抢走触摸。
        parent.setMotionEventSplittingEnabled(false);
        setMotionEventSplittingEnabled(false);
        int fill = ViewGroup.LayoutParams.MATCH_PARENT;
        parent.addView(this, fill, fill);
    }

    @SuppressWarnings("deprecation")
    @Override public WindowInsets onApplyWindowInsets(WindowInsets insets) {
        int l = insets.getStableInsetLeft(), t = insets.getStableInsetTop();
        int r = insets.getStableInsetRight(), b = insets.getStableInsetBottom();
        DisplayCutout cut = Build.VERSION.SDK_INT >= 28 ? insets.getDisplayCutout() : null;
        if (cut != null) {
            l = Math.max(l, cut.getSafeInsetLeft());
            t = Math.max(t, cut.getSafeInsetTop());
            r = Math.max(r, cut.getSafeInsetRight());
            b = Math.max(b, cut.getSafeInsetBottom());
        }
        // Keep clear of cutouts and side navigation bars, but don't add another
        // gutter on top of the safe edge. Android still owns its back gesture.
        setPadding(l, t + margin, r, b + margin);
        return insets;
    }

    private int travelX() { return Math.max(0, getWidth() - getPaddingLeft() - getPaddingRight() - button.getMeasuredWidth()); }
    private int travelY() { return Math.max(0, getHeight() - getPaddingTop() - getPaddingBottom() - button.getMeasuredHeight()); }

    @Override protected void onLayout(boolean changed, int l, int t, int r, int b) {
        int left = getPaddingLeft() + (dragging ? Math.min(x, travelX()) : right ? travelX() : 0);
        int top = getPaddingTop() + (dragging ? Math.min(y, travelY()) : Math.round(height * travelY()));
        button.layout(left, top, left + button.getMeasuredWidth(), top + button.getMeasuredHeight());
        // The icon is smaller than the 48 dp touch target. Align the icon to the
        // docked edge as well; keep the target full-sized and center it when dragging.
        Drawable icon = button.getDrawable();
        if (icon != null) {
            float spareX = Math.max(0, button.getMeasuredWidth() - icon.getIntrinsicWidth());
            float spareY = Math.max(0, button.getMeasuredHeight() - icon.getIntrinsicHeight());
            iconMatrix.setTranslate(dragging ? spareX / 2f : right ? spareX : 0f, spareY / 2f);
            button.setImageMatrix(iconMatrix);
        }
    }

    @Override public void onVisibilityAggregated(boolean visible) {
        super.onVisibilityAggregated(visible);
        if (visible) requestApplyInsets();
        else {
            button.removeCallbacks(hold);
            tracking = dragging = false;
        }
    }

    private final Runnable hold = this::holdForHome;

    private void holdForHome() {
        if (!tracking || dragging || !isShown()) return;
        tracking = false;  // consume the release, even if the finger moves after the hold
        button.performLongClick();
    }

    @Override protected void onDetachedFromWindow() {
        button.removeCallbacks(hold);
        super.onDetachedFromWindow();
    }

    private boolean touch(View v, MotionEvent event) {
        int action = event.getActionMasked();
        if (action == MotionEvent.ACTION_DOWN) {
            v.removeCallbacks(hold);
            if (v.isLongClickable()) v.postDelayed(hold, ViewConfiguration.getLongPressTimeout());
            tracking = true;
            dragging = false;
            downX = event.getRawX();
            downY = event.getRawY();
            startX = v.getLeft() - getPaddingLeft();
            startY = v.getTop() - getPaddingTop();
            return true;
        }
        if (!tracking) return true;
        if (action != MotionEvent.ACTION_MOVE) v.removeCallbacks(hold);
        if (action != MotionEvent.ACTION_MOVE && action != MotionEvent.ACTION_UP) {
            // A second finger or Android cancelling the gesture restores the last dock.
            tracking = dragging = false;
            requestLayout();
            return true;
        }
        float dx = event.getRawX() - downX, dy = event.getRawY() - downY;
        if (!dragging && dx * dx + dy * dy > slop * slop) {
            dragging = true;
            v.removeCallbacks(hold);
        }
        if (action == MotionEvent.ACTION_UP) tracking = false;
        if (!dragging) {
            if (!tracking) v.performClick();
            return true;
        }
        x = Math.max(0, Math.min(travelX(), startX + Math.round(dx)));
        y = Math.max(0, Math.min(travelY(), startY + Math.round(dy)));
        if (!tracking) {
            // 只保存停靠侧和相对高度，旋转屏幕或改变分屏大小时重新定位。
            dragging = false;
            if (travelX() > 0) right = x >= travelX() / 2f;
            if (travelY() > 0) height = (float)y / travelY();
            prefs.edit().putBoolean(RIGHT, right).putFloat(HEIGHT, height).apply();
        }
        requestLayout();
        return true;
    }
}
