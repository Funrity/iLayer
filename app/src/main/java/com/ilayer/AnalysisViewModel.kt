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

sealed interface RunUiState {
    data object Idle : RunUiState

    data class Running(val title: String) : RunUiState

    data class Done(val title: String, val ok: Boolean, val text: String) : RunUiState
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
    private var currentUri: Uri? = null
    private var currentKind: String = ""

    private val _run = MutableStateFlow<RunUiState>(RunUiState.Idle)
    val run: StateFlow<RunUiState> = _run.asStateFlow()

    private val _uiActive = MutableStateFlow(false)

    /** True while the running program shows a UIKit screen. */
    val uiActive: StateFlow<Boolean> = _uiActive.asStateFlow()

    /** Tries to load and run a program found by the analysis (the file is reopened from its Uri). */
    fun runCandidate(candidate: Candidate, screenWidthPx: Int, screenHeightPx: Int) {
        val uri = currentUri
        if (uri == null || _run.value is RunUiState.Running) return
        _run.value = RunUiState.Running(candidate.title)
        RuntimeBridge.uiSetScreen(screenWidthPx, screenHeightPx)
        viewModelScope.launch {
            // Show the screen as soon as the program enters UIApplicationMain.
            launch {
                while (isActive && _run.value is RunUiState.Running) {
                    _uiActive.value = RuntimeBridge.uiRunning()
                    delay(100)
                }
                _uiActive.value = false
            }
            val resolver = getApplication<Application>().contentResolver
            val fd = withContext(Dispatchers.IO) {
                try {
                    resolver.openFileDescriptor(uri, "r")?.detachFd()
                } catch (e: Exception) {
                    null
                }
            }
            if (fd == null) {
                _run.value = RunUiState.Done(candidate.title, false, "Cannot reopen the selected file.")
                return@launch
            }
            val json = withContext(Dispatchers.Default) { RuntimeBridge.runProgram(fd, currentKind, candidate.path) }
            _run.value = if (json.isEmpty()) {
                RunUiState.Done(candidate.title, false, RuntimeBridge.lastError ?: "The native run did not return a result.")
            } else {
                try {
                    val o = org.json.JSONObject(json)
                    RunUiState.Done(candidate.title, o.optBoolean("ok"), o.optString("text"))
                } catch (e: Exception) {
                    RunUiState.Done(candidate.title, false, "Unreadable result: ${e.message}")
                }
            }
        }
    }

    fun dismissRun() {
        if (_run.value !is RunUiState.Running) _run.value = RunUiState.Idle
    }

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
                    val report = ReportParser.parse(json)
                    currentUri = uri
                    currentKind = report.kind
                    AnalysisUiState.Done(name, report)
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
