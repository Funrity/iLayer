package com.ilayer

/** Lifecycle state of the native runtime, mirroring `ilayer::RuntimeState`. */
enum class RuntimeState(val code: Int, val label: String) {
    NOT_INITIALIZED(0, "Not initialized"),
    INITIALIZING(1, "Initializing"),
    READY(2, "Ready"),
    SHUTTING_DOWN(3, "Shutting down"),
    FAILED(4, "Failed"),

    /** The native library could not be loaded or a bridge call failed. */
    UNAVAILABLE(-1, "Native library unavailable");

    companion object {
        fun fromCode(code: Int): RuntimeState =
            entries.firstOrNull { it.code == code } ?: UNAVAILABLE
    }
}

/** Immutable snapshot of what the native runtime reported. */
data class RuntimeInfo(
    val state: RuntimeState = RuntimeState.NOT_INITIALIZED,
    val statusText: String = RuntimeState.NOT_INITIALIZED.label,
    val runtimeVersion: String = "",
    val architecture: String = "",
    /** True while an initialize/shutdown request is running. */
    val busy: Boolean = false,
    /** Set when the bridge itself failed (library missing, native call threw). */
    val bridgeError: String? = null,
) {
    val canInitialize: Boolean
        get() = !busy && (state == RuntimeState.NOT_INITIALIZED || state == RuntimeState.FAILED)

    val canShutdown: Boolean
        get() = !busy && (state == RuntimeState.READY || state == RuntimeState.FAILED)
}
