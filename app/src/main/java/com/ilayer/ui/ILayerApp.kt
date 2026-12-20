package com.ilayer.ui

import androidx.compose.runtime.Composable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.compose.LifecycleEventEffect
import androidx.lifecycle.viewmodel.compose.viewModel
import androidx.navigation.compose.NavHost
import androidx.navigation.compose.composable
import androidx.navigation.compose.rememberNavController
import com.ilayer.AnalysisViewModel
import com.ilayer.LoaderViewModel
import com.ilayer.RuntimeViewModel

private object Routes {
    const val MAIN = "main"
    const val CONSOLE = "console"
    const val ABOUT = "about"
    const val ANALYZE = "analyze"
    const val LOADER = "loader"
}

@Composable
fun ILayerApp(
    viewModel: RuntimeViewModel = viewModel(),
    analysisViewModel: AnalysisViewModel = viewModel(),
    loaderViewModel: LoaderViewModel = viewModel(),
) {
    val navController = rememberNavController()
    val info by viewModel.info.collectAsState()
    val logs by viewModel.logs.collectAsState()

    // Always re-read the native state when the app returns to the foreground.
    LifecycleEventEffect(Lifecycle.Event.ON_RESUME) { viewModel.refresh() }

    NavHost(navController = navController, startDestination = Routes.MAIN) {
        composable(Routes.MAIN) {
            MainScreen(
                info = info,
                onInitialize = viewModel::initializeRuntime,
                onShutdown = viewModel::shutdownRuntime,
                onOpenAnalyze = { navController.navigate(Routes.ANALYZE) },
                onOpenLoader = { navController.navigate(Routes.LOADER) },
                onOpenConsole = { navController.navigate(Routes.CONSOLE) },
                onOpenAbout = { navController.navigate(Routes.ABOUT) },
            )
        }
        composable(Routes.ANALYZE) {
            AnalyzeScreen(
                viewModel = analysisViewModel,
                onBack = { navController.popBackStack() },
            )
        }
        composable(Routes.LOADER) {
            LoaderScreen(
                viewModel = loaderViewModel,
                onBack = { navController.popBackStack() },
            )
        }
        composable(Routes.CONSOLE) {
            RuntimeScreen(
                info = info,
                logs = logs,
                onRefresh = viewModel::refresh,
                onBack = { navController.popBackStack() },
            )
        }
        composable(Routes.ABOUT) {
            AboutScreen(
                runtimeVersion = info.runtimeVersion,
                onBack = { navController.popBackStack() },
            )
        }
    }
}
