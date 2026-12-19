# iLayer

**Version 0.1.0 — Stage 0: Project Bootstrap**

iLayer is an experimental native compatibility layer that aims to eventually run
simple iOS applications (`.ipa`) directly on Android ARM64. It is conceptually
inspired by Wine, but for iOS. It is **not** a conventional iPhone emulator and
not a virtual machine.

> **Current status:** Stage 0 only builds the foundation (app shell, JNI bridge,
> native runtime lifecycle and diagnostics). iLayer **cannot open, parse or run
> any iOS application yet.**

## Goals

Long term:

- IPA parsing and extraction
- Mach-O ARM64 parsing and loading
- Dynamic linking compatibility
- Objective-C runtime compatibility
- Basic Foundation and UIKit APIs
- Android graphics integration

Stage 0 deliberately implements none of these. It provides a reliable,
verifiable base to build them on.

## Architecture

```
Kotlin / Jetpack Compose UI  ->  RuntimeBridge (JNI)  ->  C++20 runtime (ilayer_runtime)
```

- **Frontend** (`app/src/main/java/com/ilayer`): Compose UI and a ViewModel; all
  native calls run off the main thread.
- **JNI bridge** (`RuntimeBridge.kt`, `jni_bridge.cpp`): thin, exception-safe.
- **Native runtime** (`app/src/main/cpp`): `runtime.*` (lifecycle, diagnostics)
  and `logger.*` (thread-safe ring-buffer logger that also writes to logcat).
  It has no dependency on JNI or the UI.

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for details.

## Technology stack

Kotlin 2.2.20, Jetpack Compose (Material 3), C++20, Android NDK r28 (28.2.13676358),
CMake 3.22.1, Gradle 8.14.3 (Kotlin DSL), Android Gradle Plugin 8.13.0,
compileSdk/targetSdk 36, minSdk 26, ABI `arm64-v8a` only.

## Build

Short version (see [docs/BUILDING.md](docs/BUILDING.md) for full instructions):

```sh
gradle assembleDebug        # or ./gradlew after generating the wrapper
# -> app/build/outputs/apk/debug/app-debug.apk
```

Native unit tests on a development machine (no Android SDK needed):

```sh
cmake -S . -B build-host -G Ninja
cmake --build build-host
ctest --test-dir build-host --output-on-failure
```

A debug APK is also built by GitHub Actions on every push and pull request and
is available as the `ilayer-debug-apk` artifact of the workflow run.

## Install

```sh
adb install -r app/build/outputs/apk/debug/app-debug.apk
```

The app requires an ARM64 device (primary test target: Google Pixel 7).

## Current limitations

- No IPA, Mach-O, Objective-C or UIKit functionality.
- `arm64-v8a` only: x86_64 emulators are not supported.
- No Gradle wrapper is committed yet (see BUILDING.md).
- Unit tests cover the native runtime and the Kotlin state model; there are no
  instrumented (on-device) tests yet.

## Roadmap

Stage 0 Project Bootstrap · Stage 1 IPA Parser · Stage 2 Mach-O Analysis ·
Stage 3 Mach-O Loader · Stage 4 Objective-C Runtime · Stage 5 Foundation
Compatibility · Stage 6 Basic UIKit · Stage 7 First Test IPA.
Details in [docs/ROADMAP.md](docs/ROADMAP.md).

## License

MIT, see [LICENSE](LICENSE).
