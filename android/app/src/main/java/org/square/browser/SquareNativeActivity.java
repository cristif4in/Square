/** The Android Browser for Square. Copyright @2026 Square Project by cristif4in. */
package org.square.browser;

import android.app.NativeActivity;
import android.content.Context;
import android.os.Bundle;
import android.text.InputType;
import android.view.KeyEvent;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputMethodManager;
import android.widget.EditText;

public class SquareNativeActivity extends NativeActivity {

    public static SquareNativeActivity s_instance;

    private EditText imeSink;
    private volatile boolean imeSyncPending;
    private volatile boolean imeEnter;

    private EditText ensureImeSink() {
        if (imeSink == null) {
            imeSink = new EditText(this);
            imeSink.setAlpha(0f);
            imeSink.setSingleLine(true);
            imeSink.setInputType(InputType.TYPE_CLASS_TEXT
                    | InputType.TYPE_TEXT_VARIATION_URI
                    | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
            imeSink.setImeOptions(EditorInfo.IME_ACTION_GO | EditorInfo.IME_FLAG_NO_EXTRACT_UI);
            imeSink.setFocusable(true);
            imeSink.setFocusableInTouchMode(true);
            imeSink.setLayoutParams(new ViewGroup.LayoutParams(1, 1));
            imeSink.setOnEditorActionListener(new EditText.OnEditorActionListener() {
                @Override
                public boolean onEditorAction(android.widget.TextView v, int actionId, KeyEvent event) {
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
        ensureImeSink();
    }

    @Override
    protected void onDestroy() {
        if (s_instance == this) s_instance = null;
        super.onDestroy();
    }

    public void showKeyboard(final String seed) {
        imeSyncPending = true;
        runOnUiThread(new Runnable() {
            @Override
            public void run() {
                EditText e = ensureImeSink();
                e.setText(seed == null ? "" : seed);
                e.setSelection(e.length());
                e.requestFocus();
                e.requestFocusFromTouch();
                imeSyncPending = false;
                imeEnter = false;
                final InputMethodManager imm =
                        (InputMethodManager) getSystemService(Context.INPUT_METHOD_SERVICE);
                if (imm == null) return;
                imm.restartInput(e);
                imm.showSoftInput(e, InputMethodManager.SHOW_FORCED);
                e.post(new Runnable() {
                    @Override
                    public void run() {
                        if (e.getWindowToken() == null) return;
                        e.requestFocus();
                        imm.showSoftInput(e, InputMethodManager.SHOW_FORCED);
                    }
                });
            }
        });
    }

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