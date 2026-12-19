package com.ilayer

import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock

/**
 * Owns the UI-visible copy of the native runtime state. All native calls run
 * on a background dispatcher, and every UI update is a fresh snapshot read from
 * the native side, so the UI reflects what the runtime really reports.
 */
class RuntimeViewModel : ViewModel() {

    private val _info = MutableStateFlow(RuntimeInfo())
    val info: StateFlow<RuntimeInfo> = _info.asStateFlow()

    private val _logs = MutableStateFlow("")
    val logs: StateFlow<String> = _logs.asStateFlow()

    // Serializes initialize / shutdown / refresh requests from the UI.
    private val operationLock = Mutex()

    init {
        refresh()
    }

    fun initializeRuntime() = execute(markBusy = true) { RuntimeBridge.initialize() }

    fun shutdownRuntime() = execute(markBusy = true) { RuntimeBridge.shutdown() }

    /** Re-reads state and logs from the native runtime. */
    fun refresh() = execute(markBusy = false) { }

    private fun execute(markBusy: Boolean, action: () -> Unit) {
        viewModelScope.launch(Dispatchers.Default) {
            operationLock.withLock {
                if (markBusy) _info.update { it.copy(busy = true) }
                try {
                    action()
                } finally {
                    publishSnapshot()
                }
            }
        }
    }

    private fun publishSnapshot() {
        val state = RuntimeBridge.state()
        val snapshot = RuntimeInfo(
            state = state,
            statusText = RuntimeBridge.status(),
            runtimeVersion = RuntimeBridge.version(),
            architecture = RuntimeBridge.architecture(),
            busy = false,
            bridgeError = RuntimeBridge.lastError,
        )
        _info.value = snapshot
        _logs.value = RuntimeBridge.logs()
    }
}
