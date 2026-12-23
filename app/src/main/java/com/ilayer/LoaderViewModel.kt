package com.ilayer

import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.json.JSONObject

sealed interface LoaderUiState {
    data object Idle : LoaderUiState

    data object Running : LoaderUiState

    data class Done(val allPassed: Boolean, val executed: Boolean, val text: String) : LoaderUiState

    data class Failed(val message: String) : LoaderUiState
}

/** Runs the Stage 3 loader self-test (see loader/selftest.cpp). */
class LoaderViewModel : ViewModel() {
    private val _state = MutableStateFlow<LoaderUiState>(LoaderUiState.Idle)
    val state: StateFlow<LoaderUiState> = _state.asStateFlow()

    private val _uiActive = MutableStateFlow(false)

    /** True while the demo app shows its UIKit screen. */
    val uiActive: StateFlow<Boolean> = _uiActive.asStateFlow()
    private var demoRunning = false

    /** Runs the built-in UIKit demo app so its screen can be seen and touched. */
    fun runDemo(screenWidthPx: Int, screenHeightPx: Int) {
        if (demoRunning) return
        demoRunning = true
        RuntimeBridge.uiSetScreen(screenWidthPx, screenHeightPx)
        viewModelScope.launch {
            val poll = launch {
                while (true) {
                    _uiActive.value = RuntimeBridge.uiRunning()
                    delay(100)
                }
            }
            val json = withContext(Dispatchers.Default) { RuntimeBridge.runProgram(-1, "demo", "demo") }
            poll.cancel()
            _uiActive.value = false
            demoRunning = false
            _demoResult.value = json
        }
    }

    private val _demoResult = MutableStateFlow("")

    /** JSON result of the last demo run ({ok, started, text}) or empty. */
    val demoResult: StateFlow<String> = _demoResult.asStateFlow()

    fun run() {
        if (_state.value is LoaderUiState.Running) return
        _state.value = LoaderUiState.Running
        viewModelScope.launch {
            val json = withContext(Dispatchers.Default) { RuntimeBridge.runLoaderSelfTest() }
            _state.value = parse(json)
        }
    }

    companion object {
        fun parse(json: String): LoaderUiState {
            if (json.isEmpty()) {
                return LoaderUiState.Failed(RuntimeBridge.lastError ?: "The native self-test did not return a result.")
            }
            return try {
                val o = JSONObject(json)
                LoaderUiState.Done(
                    allPassed = o.optBoolean("allPassed"),
                    executed = o.optBoolean("executionAvailable"),
                    text = o.optString("text"),
                )
            } catch (e: Exception) {
                LoaderUiState.Failed("Unreadable self-test result: ${e.message}")
            }
        }
    }
}
