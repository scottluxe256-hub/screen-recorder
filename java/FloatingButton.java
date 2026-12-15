package com.ishaq.recorder;

import android.content.Context;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Handler;
import android.os.Looper;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewConfiguration;
import android.view.WindowManager;
import android.widget.TextView;

public class FloatingButton {
    public interface Listener {
        void onButtonTapped();
        void onCountdownFinished();
    }

    private final Context context;
    private final WindowManager windowManager;
    private final WindowManager.LayoutParams params;
    private final TextView buttonView;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final Listener listener;

    private boolean isAdded = false;
    private boolean isBusy = false;
    private Runnable countdownRunnable;

    public FloatingButton(Context context, Listener listener) {
        this.context = context;
        this.listener = listener;
        this.windowManager = (WindowManager) context.getSystemService(Context.WINDOW_SERVICE);

        int sizePx = dpToPx(54);

        buttonView = new TextView(context);
        buttonView.setGravity(Gravity.CENTER);
        buttonView.setText("REC");
        buttonView.setTextColor(Color.parseColor("#FF453A"));
        buttonView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        buttonView.setTypeface(Typeface.DEFAULT_BOLD);
        buttonView.setHapticFeedbackEnabled(false);

        GradientDrawable bg = new GradientDrawable();
        bg.setShape(GradientDrawable.OVAL);
        bg.setColor(Color.parseColor("#E6121212"));
        bg.setStroke(dpToPx(2), Color.parseColor("#66FF453A"));
        buttonView.setBackground(bg);

        params = new WindowManager.LayoutParams(
                sizePx,
                sizePx,
                WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS,
                PixelFormat.TRANSLUCENT
        );
        params.gravity = Gravity.TOP | Gravity.START;
        params.x = dpToPx(24);
        params.y = dpToPx(140);

        setupDragAndTap();
    }

    private void setupDragAndTap() {
        final int touchSlop = ViewConfiguration.get(context).getScaledTouchSlop();
        buttonView.setOnTouchListener(new View.OnTouchListener() {
            private int initialX;
            private int initialY;
            private float initialTouchX;
            private float initialTouchY;
            private boolean moved;

            @Override
            public boolean onTouch(View v, MotionEvent event) {
                if (isBusy) return true;

                switch (event.getActionMasked()) {
                    case MotionEvent.ACTION_DOWN:
                        initialX = params.x;
                        initialY = params.y;
                        initialTouchX = event.getRawX();
                        initialTouchY = event.getRawY();
                        moved = false;
                        return true;

                    case MotionEvent.ACTION_MOVE:
                        int dx = (int) (event.getRawX() - initialTouchX);
                        int dy = (int) (event.getRawY() - initialTouchY);
                        if (Math.abs(dx) > touchSlop || Math.abs(dy) > touchSlop) {
                            moved = true;
                        }
                        if (moved && isAdded) {
                            params.x = initialX + dx;
                            params.y = initialY + dy;
                            windowManager.updateViewLayout(buttonView, params);
                        }
                        return true;

                    case MotionEvent.ACTION_UP:
                        if (!moved) {
                            isBusy = true;
                            if (listener != null) {
                                listener.onButtonTapped();
                            }
                        }
                        return true;
                }
                return false;
            }
        });
    }

    public void show() {
        mainHandler.post(() -> {
            resetVisual();
            if (!isAdded) {
                windowManager.addView(buttonView, params);
                isAdded = true;
            } else {
                buttonView.setVisibility(View.VISIBLE);
            }
        });
    }

    public void resetVisual() {
        isBusy = false;
        buttonView.setText("REC");
        buttonView.setTextColor(Color.parseColor("#FF453A"));
        buttonView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
    }

    public void startCountdown() {
        mainHandler.post(() -> {
            isBusy = true;
            final int[] count = {3};

            countdownRunnable = new Runnable() {
                @Override
                public void run() {
                    if (count[0] > 0) {
                        buttonView.setText(String.valueOf(count[0]));
                        buttonView.setTextColor(Color.WHITE);
                        buttonView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 20);
                        count[0]--;
                        mainHandler.postDelayed(this, 1000L);
                    } else {
                        buttonView.setVisibility(View.GONE);
                        isBusy = false;
                        mainHandler.postDelayed(() -> {
                            if (listener != null) {
                                listener.onCountdownFinished();
                            }
                        }, 60L);
                    }
                }
            };
            mainHandler.post(countdownRunnable);
        });
    }

    public void destroy() {
        mainHandler.post(() -> {
            if (countdownRunnable != null) {
                mainHandler.removeCallbacks(countdownRunnable);
            }
            if (isAdded) {
                windowManager.removeView(buttonView);
                isAdded = false;
            }
        });
    }

    private int dpToPx(int dp) {
        return Math.round(dp * context.getResources().getDisplayMetrics().density);
    }
}
