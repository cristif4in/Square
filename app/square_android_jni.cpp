// JNI bridge for the Android soft keyboard. The C frame loop in
// app/browser_android.cpp calls square_android_show_keyboard /
// square_android_hide_keyboard on address-bar focus transitions; this file
// forwards them to the public showKeyboard()/hideKeyboard() methods of
// org.square.browser.SquareNativeActivity (the activity class declared in
// android/app/src/main/AndroidManifest.xml), which must be running on the UI
// thread — the Java side posts the actual work via runOnUiThread.
//
// Symbol contract (verified statically):
//   Java: org.square.browser.SquareNativeActivity
//         public void showKeyboard()   -> JNI descriptor ()V
//         public void hideKeyboard()   -> JNI descriptor ()V
//         public static SquareNativeActivity s_instance
//                                        -> JNI field descriptor
//                                            Lorg/square/browser/SquareNativeActivity;
#include <jni.h>

namespace {

JavaVM* g_vm = nullptr;

// Attach-on-demand JNIEnv for the (non-Java) frame-loop thread.
struct ScopedEnv {
  JNIEnv* env = nullptr;
  bool attached = false;
  ScopedEnv() {
    if (!g_vm) return;
    jint r = g_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (r == JNI_OK) return;
    if (r == JNI_EDETACHED && g_vm->AttachCurrentThread(&env, nullptr) == JNI_OK)
      attached = true;
  }
  ~ScopedEnv() {
    if (attached && env) g_vm->DetachCurrentThread();
  }
  explicit operator bool() const { return env != nullptr; }
};

void call_keyboard_method(const char* name) {
  ScopedEnv se;
  if (!se) return;
  JNIEnv* env = se.env;
  jclass cls = env->FindClass("org/square/browser/SquareNativeActivity");
  if (!cls) {
    env->ExceptionClear();
    return;
  }
  jfieldID fid = env->GetStaticFieldID(cls, "s_instance",
      "Lorg/square/browser/SquareNativeActivity;");
  jobject inst = fid ? env->GetStaticObjectField(cls, fid) : nullptr;
  if (inst) {
    jmethodID mid = env->GetMethodID(cls, name, "()V");
    if (mid) env->CallVoidMethod(inst, mid);
  }
  if (env->ExceptionCheck()) env->ExceptionClear();
  if (inst) env->DeleteLocalRef(inst);
  env->DeleteLocalRef(cls);
}

} // namespace

// NativeActivity loads libsquare_android via System.loadLibrary (lib_name
// metadata) on the UI thread, so this runs before any frame loop call.
extern "C" JNIEXPORT jint JNI_OnLoad(JavaVM* vm, void* /*reserved*/) {
  g_vm = vm;
  return JNI_VERSION_1_6;
}

extern "C" void square_android_show_keyboard(void) {
  call_keyboard_method("showKeyboard");
}

extern "C" void square_android_hide_keyboard(void) {
  call_keyboard_method("hideKeyboard");
}