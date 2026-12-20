package com.ilayer

import android.app.Application
import android.net.Uri
import android.provider.OpenableColumns
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.viewModelScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

sealed interface AnalysisUiState {
    data object Idle : AnalysisUiState

    data class Running(
        val fileName: String,
        val fraction: Float,
        val stage: String,
        val cancelling: Boolean = false,
    ) : AnalysisUiState

    data class Done(val fileName: String, val report: AnalysisReport) : AnalysisUiState

    data class Failed(val message: String) : AnalysisUiState
}

/**
 * Runs the native IPA/IPSW analysis. The file is handed to native code as a
 * detached file descriptor (native code closes it), so multi-gigabyte
 * firmware files are never copied or loaded into the Java heap.
 */
class AnalysisViewModel(application: Application) : AndroidViewModel(application) {

    private val _state = MutableStateFlow<AnalysisUiState>(AnalysisUiState.Idle)
    val state: StateFlow<AnalysisUiState> = _state.asStateFlow()

    private var job: Job? = null

    fun start(uri: Uri) {
        if (_state.value is AnalysisUiState.Running) return
        job = viewModelScope.launch {
            val resolver = getApplication<Application>().contentResolver
            val name = withContext(Dispatchers.IO) { displayName(uri) }
            _state.value = AnalysisUiState.Running(name, 0f, "Opening the file")

            if (!RuntimeBridge.isLoaded) {
                _state.value = AnalysisUiState.Failed(RuntimeBridge.lastError ?: "The native library is not available.")
                return@launch
            }
            val fd = withContext(Dispatchers.IO) {
                try {
                    resolver.openFileDescriptor(uri, "r")?.detachFd()
                } catch (e: Exception) {
                    null
                }
            }
            if (fd == null) {
                _state.value = AnalysisUiState.Failed(
                    "Cannot open the selected file. Pick a file stored on this device " +
                        "(not one that is only available online).",
                )
                return@launch
            }

            // Poll native progress while the blocking analysis runs.
            val poller = launch {
                while (isActive) {
                    val p = ReportParser.parseProgress(RuntimeBridge.analysisProgress())
                    _state.value.let { current ->
                        if (current is AnalysisUiState.Running) {
                            _state.value = current.copy(fraction = p.fraction, stage = p.stage)
                        }
                    }
                    delay(150)
                }
            }
            val json = withContext(Dispatchers.IO) { RuntimeBridge.analyze(fd, name) }
            poller.cancel()

            _state.value = if (json.isEmpty()) {
                // The native side owns (and has closed) the descriptor; never close it here.
                AnalysisUiState.Failed(RuntimeBridge.lastError ?: "The analysis did not return a result.")
            } else {
                try {
                    AnalysisUiState.Done(name, ReportParser.parse(json))
                } catch (e: Exception) {
                    AnalysisUiState.Failed("The analysis result could not be read: ${e.message}")
                }
            }
        }
    }

    fun cancel() {
        val current = _state.value
        if (current is AnalysisUiState.Running && !current.cancelling) {
            _state.value = current.copy(cancelling = true, stage = "Cancelling")
            RuntimeBridge.cancelAnalysis()
        }
    }

    fun reset() {
        if (_state.value !is AnalysisUiState.Running) _state.value = AnalysisUiState.Idle
    }

    private fun displayName(uri: Uri): String {
        val resolver = getApplication<Application>().contentResolver
        var name: String? = null
        try {
            resolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { cursor ->
                if (cursor.moveToFirst()) name = cursor.getString(0)
            }
        } catch (e: Exception) {
            // Fall back to the last path segment below.
        }
        return name ?: uri.lastPathSegment ?: "file"
    }
}
