/** The Android Browser for Square. Copyright @2026 Square Project by cristif4in. */
package org.square.browser;

import android.app.NativeActivity;
import android.content.Context;
import android.os.Bundle;
import android.view.View;
import android.view.WindowManager;
import android.view.inputmethod.InputMethodManager;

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
                // toggle the IME explicitly; STATE_VISIBLE keeps it up across resizes.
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

    /** IMPORTANT Show the soft keyboard (called from native on address-bar focus). */
    public void showKeyboard() {
        runOnUiThread(showRunnable);
    }

    /** IMPORTANT Hide the soft keyboard (called from native on address-bar blur). */
    public void hideKeyboard() {
        runOnUiThread(hideRunnable);
    }
}