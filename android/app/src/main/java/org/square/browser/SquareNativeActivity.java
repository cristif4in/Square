/** The Android Browser for Square. Copyright @2026 Square Project by cristif4in. */
package org.square.browser;

import android.app.NativeActivity;
import android.content.Context;
import android.os.Bundle;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.view.inputmethod.InputMethodManager;
import android.widget.EditText;

public class SquareNativeActivity extends NativeActivity {

    /** Set in onCreate so native code can find the activity via JNI. */
    public static SquareNativeActivity s_instance;

    private EditText imeSink;
    private volatile boolean imeSyncPending;
    private volatile boolean imeEnter;

    private EditText ensureImeSink() {
        if (imeSink == null) {
            imeSink = new EditText(this);
            imeSink.setAlpha(0f);
            imeSink.setLayoutParams(new ViewGroup.LayoutParams(1, 1));
            imeSink.setOnEditorActionListener(new EditText.OnEditorActionListener() {
                @Override
                public boolean onEditorAction(android.widget.TextView v, int actionId,
                        android.view.KeyEvent event) {
                    imeEnter = true;
                    return true;
                }
            });
            ((ViewGroup) getWindow().getDecorView()).addView(imeSink);
        }
        return imeSink;
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        s_instance = this;
        super.onCreate(savedInstanceState);
        getWindow().setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE);
    }

    @Override
    protected void onDestroy() {
        if (s_instance == this) s_instance = null;
        super.onDestroy();
    }

    /** IMPORTANT Show the soft keyboard (called from native on address-bar focus). */
    public void showKeyboard(final String seed) {
        imeSyncPending = true;
        runOnUiThread(new Runnable() {
            @Override
            public void run() {
                EditText e = ensureImeSink();
                e.setText(seed == null ? "" : seed);
                e.requestFocus();
                imeSyncPending = false;
                imeEnter = false;
                InputMethodManager imm =
                        (InputMethodManager) getSystemService(Context.INPUT_METHOD_SERVICE);
                if (imm != null) imm.showSoftInput(e, 0);
            }
        });
    }

    /** IMPORTANT Hide the soft keyboard (called from native on address-bar blur). */
    public void hideKeyboard() {
        runOnUiThread(new Runnable() {
            @Override
            public void run() {
                if (imeSink == null) return;
                InputMethodManager imm =
                        (InputMethodManager) getSystemService(Context.INPUT_METHOD_SERVICE);
                if (imm != null) imm.hideSoftInputFromWindow(imeSink.getWindowToken(), 0);
                imeSink.clearFocus();
            }
        });
    }

    /** Null until the seed text landed, so native never clobbers the field with stale text. */
    public String getImeText() {
        if (imeSyncPending || imeSink == null) return null;
        return imeSink.getText().toString();
    }

    public boolean takeImeEnter() {
        boolean v = imeEnter;
        imeEnter = false;
        return v;
    }
}