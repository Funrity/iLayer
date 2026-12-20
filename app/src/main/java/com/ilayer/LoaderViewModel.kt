package com.ilayer

import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import kotlinx.coroutines.Dispatchers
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
