/** The Android Browser for Square. Copyright @2026 Square Project by cristif4in. */
package org.square.browser;

import android.app.NativeActivity;
import android.content.Context;
import android.graphics.Color;
import android.text.Editable;
import android.text.TextWatcher;
import android.view.Gravity;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputMethodManager;
import android.widget.EditText;
import android.widget.FrameLayout;

public final class SquareActivity extends NativeActivity {
    private EditText addressEditor;
    private boolean settingEditorText;

    private static native void onAddressEdit(String inserted, int deleted);
    private static native void onAddressSubmit();

    @Override public void onCreate(android.os.Bundle state) {
        super.onCreate(state);
        addressEditor = new EditText(this);
        addressEditor.setSingleLine(true);
        addressEditor.setTextColor(Color.TRANSPARENT);
        addressEditor.setHintTextColor(Color.TRANSPARENT);
        addressEditor.setBackgroundColor(Color.TRANSPARENT);
        addressEditor.setPadding(0, 0, 0, 0);
        addressEditor.setGravity(Gravity.TOP | Gravity.START);
        addressEditor.setInputType(android.text.InputType.TYPE_CLASS_TEXT
                | android.text.InputType.TYPE_TEXT_VARIATION_URI
                | android.text.InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        addressEditor.setImeOptions(EditorInfo.IME_ACTION_GO | EditorInfo.IME_FLAG_NO_EXTRACT_UI);
        addressEditor.setAlpha(0f);
        addressEditor.setFocusable(true);
        addressEditor.setFocusableInTouchMode(true);
        addContentView(addressEditor, new FrameLayout.LayoutParams(1, 1, Gravity.TOP | Gravity.START));
        addressEditor.addTextChangedListener(new TextWatcher() {
            @Override public void beforeTextChanged(CharSequence s, int start, int count, int after) {}
            @Override public void onTextChanged(CharSequence s, int start, int before, int count) {
                if (!settingEditorText) onAddressEdit(s.subSequence(start, start + count).toString(), before);
            }
            @Override public void afterTextChanged(Editable s) {}
        });
        addressEditor.setOnEditorActionListener((view, action, event) -> {
            if (action == EditorInfo.IME_ACTION_GO || action == EditorInfo.IME_ACTION_DONE
                    || (event != null && event.getKeyCode() == android.view.KeyEvent.KEYCODE_ENTER)) {
                onAddressSubmit();
                return true;
            }
            return false;
        });
    }

    public void showAddressKeyboard(String currentText) {
        runOnUiThread(() -> {
            if (addressEditor == null) return;
            settingEditorText = true;
            addressEditor.setText(currentText);
            addressEditor.setSelection(0, addressEditor.length());
            settingEditorText = false;
            addressEditor.requestFocus();
            InputMethodManager imm = (InputMethodManager) getSystemService(Context.INPUT_METHOD_SERVICE);
            if (imm != null) imm.showSoftInput(addressEditor, InputMethodManager.SHOW_IMPLICIT);
        });
    }

    public void hideAddressKeyboard() {
        runOnUiThread(() -> {
            if (addressEditor == null) return;
            InputMethodManager imm = (InputMethodManager) getSystemService(Context.INPUT_METHOD_SERVICE);
            if (imm != null) imm.hideSoftInputFromWindow(addressEditor.getWindowToken(), 0);
            addressEditor.clearFocus();
        });
    }
}
