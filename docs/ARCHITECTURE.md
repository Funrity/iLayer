# Architecture

iLayer is split into three layers with strict, one-directional dependencies:

```
+-----------------------------------------------+
| Frontend (Kotlin, Jetpack Compose)            |
|   MainActivity, ILayerApp, screens,           |
|   RuntimeViewModel, RuntimeInfo               |
+----------------------+------------------------+
                       | Kotlin calls
+----------------------v------------------------+
| JNI bridge                                    |
|   RuntimeBridge.kt  <->  jni_bridge.cpp       |
+----------------------+------------------------+
                       | plain C++ calls
+----------------------v------------------------+
| Native runtime (C++20, libilayer_runtime.so)  |
|   runtime.{h,cpp}, logger.{h,cpp}             |
+-----------------------------------------------+
```

## Frontend

`RuntimeViewModel` holds the UI state. Every action (initialize, shutdown,
refresh) runs on `Dispatchers.Default`, is serialized by a mutex, and ends by
reading a fresh snapshot from the native side (state, status text, version,
architecture, logs). The UI therefore shows what the runtime reports, not what
the UI assumes. State is also re-read when the app resumes.

## JNI bridge

`RuntimeBridge` (a Kotlin `object`) loads `libilayer_runtime.so` and declares
the native methods as `@JvmStatic external`, i.e. static natives. Every public
function catches `Throwable` and returns a safe default, recording the problem
in `lastError`, so a missing library or a signature mismatch cannot crash the
app.

On the C++ side each entry point catches all exceptions, so none can cross the
JNI boundary. Strings are sanitized to valid modified UTF-8 before
`NewStringUTF`.

| Kotlin | JNI symbol | Signature |
|---|---|---|
| `nativeInitialize` | `Java_com_ilayer_RuntimeBridge_nativeInitialize` | `()Z` |
| `nativeShutdown` | `Java_com_ilayer_RuntimeBridge_nativeShutdown` | `()Z` |
| `nativeGetVersion` | `Java_com_ilayer_RuntimeBridge_nativeGetVersion` | `()Ljava/lang/String;` |
| `nativeGetStatus` | `Java_com_ilayer_RuntimeBridge_nativeGetStatus` | `()Ljava/lang/String;` |
| `nativeGetState` | `Java_com_ilayer_RuntimeBridge_nativeGetState` | `()I` |
| `nativeGetArchitecture` | `Java_com_ilayer_RuntimeBridge_nativeGetArchitecture` | `()Ljava/lang/String;` |
| `nativeGetLogs` | `Java_com_ilayer_RuntimeBridge_nativeGetLogs` | `()Ljava/lang/String;` |

## Native runtime

- `runtime.h/.cpp`: `initializeRuntime`, `shutdownRuntime`, `getRuntimeVersion`,
  `getRuntimeStatus`, `getArchitecture`, `getRuntimeLogs`. State machine:
  `NotInitialized -> Initializing -> Ready -> ShuttingDown -> NotInitialized`,
  with `Failed` reachable from `Initializing` and retryable. Transitions are
  serialized by a mutex; state reads are atomic and never block.
- `logger.h/.cpp`: thread-safe ring buffer (1000 entries) that also forwards to
  logcat (tag `iLayer`).

The runtime has no JNI or Android UI dependency, which is why it can be unit
tested on a development machine (`app/src/test/cpp`).

## Build layout

- `app/src/main/cpp/CMakeLists.txt` is the file Gradle builds. It defines
  `ilayer_core` (object library, platform independent) and `ilayer_runtime`
  (shared library = `jni_bridge.cpp` + core).
- The top-level `CMakeLists.txt` is only for host builds and tests.

Future modules (`runtime/loader`, `runtime/linker`, `runtime/objc`,
`runtime/frameworks`) will be added as separate CMake libraries linked into
`ilayer_runtime`, once they contain real code. They are intentionally absent
from Stage 0.

## Constraints that shape the design

- iOS binaries are Mach-O, not ELF; Android's linker cannot load them.
- Matching ARM64 instructions does not mean a matching ABI.
- iOS uses Darwin/XNU interfaces, Android uses Linux/Bionic.
- Objective-C runtime and Apple frameworks need compatibility implementations;
  UIKit cannot be replaced by Android Views without implementing its APIs.
- Page size may be 4 KB or 16 KB; the runtime reads it at run time and the
  library is linked with 16 KB alignment.

None of these are addressed in Stage 0.
