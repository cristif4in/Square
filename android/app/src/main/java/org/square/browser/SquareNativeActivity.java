package org.square.browser;

import android.app.NativeActivity;
import android.content.Context;
import android.os.Bundle;
import android.view.View;
import android.view.WindowManager;
import android.view.inputmethod.InputMethodManager;

/**
 * NativeActivity subclass that gives the native side control of the soft
 * keyboard. NativeActivity exposes no C API for the IME, so the frame loop in
 * app/browser_android.cpp calls square_android_show_keyboard /
 * square_android_hide_keyboard (app/square_android_jni.cpp), which invoke the
 * two public methods below on the current instance. Both post to the UI
 * thread; the actual work is idempotent and cheap.
 */
public class SquareNativeActivity extends NativeActivity {

    /** Set in onCreate so native code can find the activity via JNI. */
    public static SquareNativeActivity s_instance;

    private final Runnable showRunnable = new Runnable() {
        @Override
        public void run() {
            getWindow().setSoftInputMode(
                    WindowManager.LayoutParams.SOFT_INPUT_STATE_VISIBLE
                            | WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE);
            View decor = getWindow().getDecorView();
            decor.requestFocus();
            InputMethodManager imm =
                    (InputMethodManager) getSystemService(Context.INPUT_METHOD_SERVICE);
            if (imm != null) {
                // A NativeActivity window has no focused text view, so toggle
                // the IME explicitly; STATE_VISIBLE keeps it up across resizes.
                imm.toggleSoftInput(InputMethodManager.SHOW_FORCED, 0);
            }
        }
    };

    private final Runnable hideRunnable = new Runnable() {
        @Override
        public void run() {
            getWindow().setSoftInputMode(
                    WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_HIDDEN
                            | WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE);
            View decor = getWindow().getDecorView();
            InputMethodManager imm =
                    (InputMethodManager) getSystemService(Context.INPUT_METHOD_SERVICE);
            if (imm != null) {
                imm.hideSoftInputFromWindow(decor.getWindowToken(), 0);
            }
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        s_instance = this;
        super.onCreate(savedInstanceState);
    }

    @Override
    protected void onDestroy() {
        if (s_instance == this) s_instance = null;
        super.onDestroy();
    }

    /** Show the soft keyboard (called from native on address-bar focus). */
    public void showKeyboard() {
        runOnUiThread(showRunnable);
    }

    /** Hide the soft keyboard (called from native on address-bar blur). */
    public void hideKeyboard() {
        runOnUiThread(hideRunnable);
    }
}