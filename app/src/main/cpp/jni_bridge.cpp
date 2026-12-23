// JNI bridge between com.ilayer.RuntimeBridge (Kotlin) and the native runtime.
//
// The Kotlin side declares these as `@JvmStatic external fun` inside
// `object RuntimeBridge`, which compiles to static native methods. The
// receiver is therefore a jclass. Names and signatures must stay in sync with
// app/src/main/java/com/ilayer/RuntimeBridge.kt:
//
//   nativeInitialize():       ()Z
//   nativeShutdown():         ()Z
//   nativeGetVersion():       ()Ljava/lang/String;
//   nativeGetStatus():        ()Ljava/lang/String;
//   nativeGetState():         ()I
//   nativeGetArchitecture():  ()Ljava/lang/String;
//   nativeGetLogs():          ()Ljava/lang/String;
//   nativeAnalyze(int, String):  (ILjava/lang/String;)Ljava/lang/String;
//   nativeAnalysisProgress(): ()Ljava/lang/String;
//   nativeCancelAnalysis():   ()V
//   nativeRunLoaderSelfTest(): ()Ljava/lang/String;   (JSON: allPassed, executionAvailable, text)
//
// No C++ exception may cross the JNI boundary, so every entry point catches
// everything and falls back to a safe value.

#include <jni.h>

#include <cstdint>
#include <exception>
#include <string>
#include <vector>

#include "analysis/session.h"
#include "loader/run_archive.h"
#include "ui/ui_host.h"
#include "loader/selftest.h"
#include "logger.h"
#include "runtime.h"

namespace {

constexpr const char* kTag = "jni";

bool isContinuation(const std::string& s, std::size_t i) {
    return i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80;
}

// NewStringUTF expects *modified* UTF-8: no NUL bytes and no 4-byte sequences.
// Diagnostic text is ASCII today, but this keeps the bridge safe for any future
// log content (file names, app names, ...). Valid 1-3 byte sequences pass
// through; everything else becomes '?'.
std::string toModifiedUtf8Safe(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    std::size_t i = 0;
    while (i < in.size()) {
        const auto c = static_cast<unsigned char>(in[i]);
        if (c == 0) {
            out.push_back('?');
            ++i;
        } else if (c < 0x80) {
            out.push_back(static_cast<char>(c));
            ++i;
        } else if (c >= 0xC2 && c <= 0xDF && isContinuation(in, i + 1)) {
            out.append(in, i, 2);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && isContinuation(in, i + 1) && isContinuation(in, i + 2)) {
            const auto c1 = static_cast<unsigned char>(in[i + 1]);
            const bool overlong = (c == 0xE0 && c1 < 0xA0);
            const bool surrogate = (c == 0xED && c1 >= 0xA0);
            if (overlong || surrogate) {
                out.push_back('?');
                ++i;
            } else {
                out.append(in, i, 3);
                i += 3;
            }
        } else {
            out.push_back('?');
            ++i;
        }
    }
    return out;
}

// Returns nullptr (with a Java exception pending only if the JVM raised one,
// e.g. OutOfMemoryError) on failure. The Kotlin side treats null as "".
template <typename Fn>
jstring stringResult(JNIEnv* env, const char* what, Fn&& fn) {
    try {
        const std::string value = toModifiedUtf8Safe(fn());
        return env->NewStringUTF(value.c_str());
    } catch (const std::exception& e) {
        ilayer::logError(kTag, std::string(what) + " threw: " + e.what());
    } catch (...) {
        ilayer::logError(kTag, std::string(what) + " threw an unknown exception");
    }
    return nullptr;
}

}  // namespace

extern "C" {

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* /*vm*/, void* /*reserved*/) {
    ilayer::logInfo(kTag, "libilayer_runtime loaded (runtime " + ilayer::getRuntimeVersion() + ")");
    return JNI_VERSION_1_6;
}

JNIEXPORT jboolean JNICALL
Java_com_ilayer_RuntimeBridge_nativeInitialize(JNIEnv* /*env*/, jclass /*clazz*/) {
    return ilayer::initializeRuntime().ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_ilayer_RuntimeBridge_nativeShutdown(JNIEnv* /*env*/, jclass /*clazz*/) {
    return ilayer::shutdownRuntime() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jstring JNICALL
Java_com_ilayer_RuntimeBridge_nativeGetVersion(JNIEnv* env, jclass /*clazz*/) {
    return stringResult(env, "getRuntimeVersion", [] { return ilayer::getRuntimeVersion(); });
}

JNIEXPORT jstring JNICALL
Java_com_ilayer_RuntimeBridge_nativeGetStatus(JNIEnv* env, jclass /*clazz*/) {
    return stringResult(env, "getRuntimeStatus", [] { return ilayer::getRuntimeStatus(); });
}

JNIEXPORT jint JNICALL
Java_com_ilayer_RuntimeBridge_nativeGetState(JNIEnv* /*env*/, jclass /*clazz*/) {
    return static_cast<jint>(ilayer::getRuntimeState());
}

JNIEXPORT jstring JNICALL
Java_com_ilayer_RuntimeBridge_nativeGetArchitecture(JNIEnv* env, jclass /*clazz*/) {
    return stringResult(env, "getArchitecture", [] { return ilayer::getArchitecture(); });
}

JNIEXPORT jstring JNICALL
Java_com_ilayer_RuntimeBridge_nativeGetLogs(JNIEnv* env, jclass /*clazz*/) {
    return stringResult(env, "getRuntimeLogs", [] { return ilayer::getRuntimeLogs(); });
}

// Takes ownership of `fd` (detached from a ParcelFileDescriptor on the Kotlin
// side) and blocks until the analysis is done; call from a worker thread.
// Returns the report as JSON, or null if even building the report failed.
JNIEXPORT jstring JNICALL
Java_com_ilayer_RuntimeBridge_nativeAnalyze(JNIEnv* env, jclass /*clazz*/, jint fd, jstring displayName) {
    std::string name = "file";
    if (displayName != nullptr) {
        const char* chars = env->GetStringUTFChars(displayName, nullptr);
        if (chars != nullptr) {
            name = chars;
            env->ReleaseStringUTFChars(displayName, chars);
        }
    }
    return stringResult(env, "analyze", [fd, &name] { return ilayer::analysis::runAnalysis(fd, name); });
}

JNIEXPORT jstring JNICALL
Java_com_ilayer_RuntimeBridge_nativeAnalysisProgress(JNIEnv* env, jclass /*clazz*/) {
    return stringResult(env, "analysisProgress", [] { return ilayer::analysis::analysisProgress(); });
}

JNIEXPORT void JNICALL
Java_com_ilayer_RuntimeBridge_nativeCancelAnalysis(JNIEnv* /*env*/, jclass /*clazz*/) {
    ilayer::analysis::cancelAnalysis();
}

// Loads (and, on ARM64 devices, runs) the embedded Mach-O test programs.
// Blocking; call from a worker thread.
JNIEXPORT jstring JNICALL
Java_com_ilayer_RuntimeBridge_nativeRunLoaderSelfTest(JNIEnv* env, jclass /*clazz*/) {
    return stringResult(env, "runLoaderSelfTest", [] { return ilayer::loader::runLoaderSelfTest().toJson(); });
}

// Extracts a program from an IPA / IPSW (fd is owned by native code) and runs it.
JNIEXPORT jstring JNICALL
Java_com_ilayer_RuntimeBridge_nativeRunProgram(JNIEnv* env, jclass /*clazz*/, jint fd, jstring kind, jstring path) {
    auto get = [env](jstring s) {
        std::string out;
        if (s != nullptr) {
            const char* chars = env->GetStringUTFChars(s, nullptr);
            if (chars != nullptr) {
                out = chars;
                env->ReleaseStringUTFChars(s, chars);
            }
        }
        return out;
    };
    const std::string k = get(kind), p = get(path);
    return stringResult(env, "runProgram", [fd, &k, &p] { return ilayer::loader::runFromArchive(fd, k, p); });
}

// ---- Stage 6: the screen of a running UIKit program ----

JNIEXPORT void JNICALL
Java_com_ilayer_RuntimeBridge_nativeUiSetScreen(JNIEnv* /*env*/, jclass /*clazz*/, jint widthPx, jint heightPx) {
    ilayer::ui::setScreenPixels(widthPx, heightPx);
}

JNIEXPORT jboolean JNICALL
Java_com_ilayer_RuntimeBridge_nativeUiRunning(JNIEnv* /*env*/, jclass /*clazz*/) {
    return ilayer::ui::isRunning() ? JNI_TRUE : JNI_FALSE;
}

// Returns null when there is no frame newer than afterSeq; otherwise 8 bytes (little endian sequence
// number) followed by the display list.
JNIEXPORT jbyteArray JNICALL
Java_com_ilayer_RuntimeBridge_nativeUiFrame(JNIEnv* env, jclass /*clazz*/, jlong afterSeq) {
    std::vector<uint8_t> frame;
    uint64_t seq = 0;
    if (!ilayer::ui::copyFrame(static_cast<uint64_t>(afterSeq), &frame, &seq)) return nullptr;
    jbyteArray out = env->NewByteArray(static_cast<jsize>(frame.size() + 8));
    if (out == nullptr) return nullptr;
    uint8_t head[8];
    for (int i = 0; i < 8; ++i) head[i] = static_cast<uint8_t>(seq >> (8 * i));
    env->SetByteArrayRegion(out, 0, 8, reinterpret_cast<const jbyte*>(head));
    env->SetByteArrayRegion(out, 8, static_cast<jsize>(frame.size()), reinterpret_cast<const jbyte*>(frame.data()));
    return out;
}

JNIEXPORT void JNICALL
Java_com_ilayer_RuntimeBridge_nativeUiTouch(JNIEnv* /*env*/, jclass /*clazz*/, jint phase, jfloat x, jfloat y) {
    ilayer::ui::postTouch(phase, x, y);
}

JNIEXPORT void JNICALL
Java_com_ilayer_RuntimeBridge_nativeUiQuit(JNIEnv* /*env*/, jclass /*clazz*/) {
    ilayer::ui::postQuit(0);
}

}  // extern "C"
