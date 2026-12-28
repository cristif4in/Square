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
//
// IDs are cached in JNI_OnLoad: it runs on the loading (UI) thread, whose
// class loader sees app classes; the frame thread's attached env does not.
#include <jni.h>

namespace {

JavaVM* g_vm = nullptr;
jclass g_activity = nullptr;   // global ref to SquareNativeActivity
jmethodID g_show = nullptr;
jmethodID g_hide = nullptr;
jfieldID g_instance = nullptr;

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

void call_keyboard_method(jmethodID mid) {
  if (!mid || !g_activity || !g_instance) return;
  ScopedEnv se;
  if (!se) return;
  JNIEnv* env = se.env;
  jobject inst = env->GetStaticObjectField(g_activity, g_instance);
  if (inst) env->CallVoidMethod(inst, mid);
  if (env->ExceptionCheck()) env->ExceptionClear();
  if (inst) env->DeleteLocalRef(inst);
}

} // namespace

extern "C" JNIEXPORT jint JNI_OnLoad(JavaVM* vm, void* /*reserved*/) {
  g_vm = vm;
  JNIEnv* env = nullptr;
  if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || !env)
    return JNI_ERR;
  jclass cls = env->FindClass("org/square/browser/SquareNativeActivity");
  if (!cls) {
    if (env->ExceptionCheck()) env->ExceptionClear();
    return JNI_ERR;
  }
  g_activity = static_cast<jclass>(env->NewGlobalRef(cls));
  g_show = env->GetMethodID(g_activity, "showKeyboard", "()V");
  g_hide = env->GetMethodID(g_activity, "hideKeyboard", "()V");
  g_instance = env->GetStaticFieldID(g_activity, "s_instance",
      "Lorg/square/browser/SquareNativeActivity;");
  env->DeleteLocalRef(cls);
  if (!g_show || !g_hide || !g_instance) return JNI_ERR;
  return JNI_VERSION_1_6;
}

extern "C" void square_android_show_keyboard(void) {
  call_keyboard_method(g_show);
}

extern "C" void square_android_hide_keyboard(void) {
  call_keyboard_method(g_hide);
}