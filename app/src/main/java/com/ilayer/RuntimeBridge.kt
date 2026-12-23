package com.ilayer

import android.util.Log

/**
 * Kotlin side of the JNI bridge to `libilayer_runtime.so`.
 *
 * The `native*` declarations must match jni_bridge.cpp exactly. They are
 * `@JvmStatic external` in an `object`, which compiles to static native methods
 * (hence `jclass` on the C++ side).
 *
 * Every public function is safe to call from any thread and never throws: if
 * the library is missing or a native call fails, a safe default is returned
 * and [lastError] describes the problem. These calls are cheap, but callers
 * should still invoke them off the main thread.
 */
object RuntimeBridge {
    private const val TAG = "RuntimeBridge"
    private const val LIBRARY = "ilayer_runtime"

    private val loadFailure: Throwable? =
        try {
            System.loadLibrary(LIBRARY)
            null
        } catch (t: Throwable) { // UnsatisfiedLinkError, SecurityException, ...
            Log.e(TAG, "Failed to load lib$LIBRARY.so", t)
            t
        }

    val isLoaded: Boolean get() = loadFailure == null

    @Volatile
    var lastError: String? = loadFailure?.let { "Failed to load lib$LIBRARY.so: ${it.message}" }
        private set

    fun initialize(): Boolean = guarded(false) { nativeInitialize() }

    fun shutdown(): Boolean = guarded(false) { nativeShutdown() }

    fun version(): String = guarded("") { nativeGetVersion().orEmpty() }

    fun status(): String =
        guarded(RuntimeState.UNAVAILABLE.label) { nativeGetStatus().orEmpty() }

    fun state(): RuntimeState =
        guarded(RuntimeState.UNAVAILABLE) { RuntimeState.fromCode(nativeGetState()) }

    fun architecture(): String = guarded("") { nativeGetArchitecture().orEmpty() }

    fun logs(): String = guarded("") { nativeGetLogs().orEmpty() }

    /**
     * Analyzes an IPA/IPSW. Takes ownership of [fd] (a detached, seekable file
     * descriptor) and blocks until the report is ready, so call it from a
     * background thread. Returns the report as JSON, or "" if the native
     * library is unavailable or the call failed.
     */
    fun analyze(fd: Int, displayName: String): String = guarded("") { nativeAnalyze(fd, displayName).orEmpty() }

    /** "<fraction 0..1>|<stage>" of the running analysis, "1|Idle" if none. */
    fun analysisProgress(): String = guarded("1|Idle") { nativeAnalysisProgress().orEmpty() }

    fun cancelAnalysis() = guarded(Unit) { nativeCancelAnalysis() }

    /**
     * Stage 3: loads (and on ARM64 devices runs) the embedded Mach-O test
     * programs. Blocking: call from a background thread. Returns JSON with
     * allPassed, executionAvailable and text, or "" on failure.
     */
    fun runLoaderSelfTest(): String = guarded("") { nativeRunLoaderSelfTest().orEmpty() }

    /**
     * Extracts a program from an IPA/IPSW (native code owns and closes [fd]), loads it and
     * runs main(). Blocking. Returns JSON {ok, started, text}, or "" on failure.
     */
    fun runProgram(fd: Int, kind: String, path: String): String = guarded("") { nativeRunProgram(fd, kind, path).orEmpty() }

    /** Stage 6: real screen size in pixels, set before a program starts. */
    fun uiSetScreen(widthPx: Int, heightPx: Int) = guarded(Unit) { nativeUiSetScreen(widthPx, heightPx) }

    /** True while a program is inside UIApplicationMain. */
    fun uiRunning(): Boolean = guarded(false) { nativeUiRunning() }

    /** The latest frame newer than [afterSeq]: 8 bytes little endian sequence number + display list; null if none. */
    fun uiFrame(afterSeq: Long): ByteArray? = guarded(null) { nativeUiFrame(afterSeq) }

    /** phase: 0 began, 1 moved, 2 ended, 3 cancelled; coordinates in points. */
    fun uiTouch(phase: Int, x: Float, y: Float) = guarded(Unit) { nativeUiTouch(phase, x, y) }

    /** Asks the running UIKit program to exit. */
    fun uiQuit() = guarded(Unit) { nativeUiQuit() }

    private inline fun <T> guarded(fallback: T, block: () -> T): T {
        if (!isLoaded) return fallback
        return try {
            block()
        } catch (t: Throwable) { // e.g. UnsatisfiedLinkError on a signature mismatch
            Log.e(TAG, "Native call failed", t)
            lastError = "Native call failed: ${t.message}"
            fallback
        }
    }

    @JvmStatic private external fun nativeInitialize(): Boolean

    @JvmStatic private external fun nativeShutdown(): Boolean

    @JvmStatic private external fun nativeGetVersion(): String?

    @JvmStatic private external fun nativeGetStatus(): String?

    @JvmStatic private external fun nativeGetState(): Int

    @JvmStatic private external fun nativeGetArchitecture(): String?

    @JvmStatic private external fun nativeGetLogs(): String?

    @JvmStatic private external fun nativeAnalyze(fd: Int, displayName: String): String?

    @JvmStatic private external fun nativeAnalysisProgress(): String?

    @JvmStatic private external fun nativeCancelAnalysis()

    @JvmStatic private external fun nativeRunLoaderSelfTest(): String?

    @JvmStatic private external fun nativeRunProgram(fd: Int, kind: String, path: String): String?

    @JvmStatic private external fun nativeUiSetScreen(widthPx: Int, heightPx: Int)

    @JvmStatic private external fun nativeUiRunning(): Boolean

    @JvmStatic private external fun nativeUiFrame(afterSeq: Long): ByteArray?

    @JvmStatic private external fun nativeUiTouch(phase: Int, x: Float, y: Float)

    @JvmStatic private external fun nativeUiQuit()
}
