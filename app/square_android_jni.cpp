// JNI bridge for the Android soft keyboard and the address-bar IME text.
// The frame loop in app/browser_android.cpp calls the square_android_* functions
// below; they forward to org.square.browser.SquareNativeActivity (the activity
// class declared in android/app/src/main/AndroidManifest.xml), whose methods
// post the actual work to the UI thread. IDs are cached in JNI_OnLoad: it runs
// on the loading (UI) thread, whose class loader sees app classes; the frame
// thread's attached env does not.
#include <jni.h>

#include <cstring>

namespace {

JavaVM* g_vm = nullptr;
jclass g_activity = nullptr;
jmethodID g_show = nullptr;
jmethodID g_hide = nullptr;
jmethodID g_get_text = nullptr;
jmethodID g_take_enter = nullptr;
jfieldID g_instance = nullptr;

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

jobject activity_instance(JNIEnv* env) {
  if (!g_activity || !g_instance) return nullptr;
  return env->GetStaticObjectField(g_activity, g_instance);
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
  g_show = env->GetMethodID(g_activity, "showKeyboard", "(Ljava/lang/String;)V");
  g_hide = env->GetMethodID(g_activity, "hideKeyboard", "()V");
  g_get_text = env->GetMethodID(g_activity, "getImeText", "()Ljava/lang/String;");
  g_take_enter = env->GetMethodID(g_activity, "takeImeEnter", "()Z");
  g_instance = env->GetStaticFieldID(g_activity, "s_instance",
      "Lorg/square/browser/SquareNativeActivity;");
  env->DeleteLocalRef(cls);
  if (!g_show || !g_hide || !g_get_text || !g_take_enter || !g_instance) return JNI_ERR;
  return JNI_VERSION_1_6;
}

extern "C" void square_android_show_keyboard(const char* seed) {
  ScopedEnv se;
  if (!se) return;
  JNIEnv* env = se.env;
  jobject inst = activity_instance(env);
  if (inst) {
    jstring jseed = env->NewStringUTF(seed ? seed : "");
    if (jseed) {
      env->CallVoidMethod(inst, g_show, jseed);
      env->DeleteLocalRef(jseed);
    }
  }
  if (env->ExceptionCheck()) env->ExceptionClear();
  if (inst) env->DeleteLocalRef(inst);
}

extern "C" void square_android_hide_keyboard(void) {
  ScopedEnv se;
  if (!se) return;
  JNIEnv* env = se.env;
  jobject inst = activity_instance(env);
  if (inst) env->CallVoidMethod(inst, g_hide);
  if (env->ExceptionCheck()) env->ExceptionClear();
  if (inst) env->DeleteLocalRef(inst);
}

extern "C" int square_android_ime_text(char* out, int cap) {
  if (!out || cap <= 0) return 0;
  out[0] = '\0';
  ScopedEnv se;
  if (!se) return 0;
  JNIEnv* env = se.env;
  jobject inst = activity_instance(env);
  if (!inst) return 0;
  jstring text = static_cast<jstring>(env->CallObjectMethod(inst, g_get_text));
  if (env->ExceptionCheck()) {
    env->ExceptionClear();
    env->DeleteLocalRef(inst);
    return 0;
  }
  if (!text) {
    env->DeleteLocalRef(inst);
    return 0;
  }
  const char* utf = env->GetStringUTFChars(text, nullptr);
  if (!utf) {
    env->DeleteLocalRef(text);
    env->DeleteLocalRef(inst);
    return 0;
  }
  int n = static_cast<int>(strlen(utf));
  if (n > cap - 1) n = cap - 1;
  memcpy(out, utf, static_cast<size_t>(n));
  out[n] = '\0';
  env->ReleaseStringUTFChars(text, utf);
  env->DeleteLocalRef(text);
  env->DeleteLocalRef(inst);
  return 1;
}

extern "C" int square_android_ime_enter(void) {
  ScopedEnv se;
  if (!se) return 0;
  JNIEnv* env = se.env;
  jobject inst = activity_instance(env);
  if (!inst) return 0;
  jboolean v = env->CallBooleanMethod(inst, g_take_enter);
  if (env->ExceptionCheck()) env->ExceptionClear();
  env->DeleteLocalRef(inst);
  return v ? 1 : 0;
}