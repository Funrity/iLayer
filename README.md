# iLayer

**Version 0.9.5 — navigation roots, UIEvent touches, real libc functions (memcpy, strcpy, usleep…)**

iLayer is an experimental native compatibility layer that aims to eventually run
simple iOS applications (`.ipa`) directly on Android ARM64. It is conceptually
inspired by Wine, but for iOS. It is **not** a conventional iPhone emulator and
not a virtual machine.

> **Current status:** iLayer can **analyze** `.ipa` and `.ipsw` files and tell you
> what is inside and which programs a future stage could run. It **cannot run
> any iOS program yet** (no Mach-O loader, no Objective-C runtime, no UIKit).

## What Stage 1 does

Open the app, tap **Analyze IPA / IPSW** and pick a file. The file is read in
place (never copied) by native code:

- **IPA**: reads `Info.plist`, finds the main executable, reads its Mach-O
  header (architectures, FairPlay encryption, platform, linked libraries) and
  reports what it would take to run the app.
- **IPSW**: reads the build manifest, opens the root filesystem disk image
  (UDIF DMG with zlib / LZFSE / raw chunks, GPT, APFS), identifies the OS, finds
  the apps (`.app` bundles) and ranks them by the
  roadmap stage each one would need (3 = loader only ... 6 = UIKit).
- Anything it cannot read (encrypted or compressed-in-ZIP root image, HFS+,
  32-bit devices, FairPlay-protected apps) is reported as a problem with the
  reason. iLayer never decrypts anything.

The APFS reader was written from Apple's public file system reference and was
verified on an iOS 12.0 (16A366) root filesystem (76 apps found). Other
firmwares may differ: if one fails, use **Copy report** and share the output.

## What Stage 2 adds

Tap an app in the report to see what its main binary is made of (nothing is
executed): segments and sections, linked libraries, imported functions grouped
by the library that provides them, Objective-C classes it uses and defines,
Swift / Objective-C metadata, code signature and fixup format. For a firmware
the report also lists the **functions and classes imported by the most apps**:
the first things the loader and the runtime have to provide.

## What Stage 3 adds

A Mach-O loader (`app/src/main/cpp/loader`): it maps an arm64 image into memory,
applies rebases and binds (classic dyld opcodes and chained fixups), binds
imports to a tiny libSystem replacement and runs `main` on a guest thread.
Imports nobody provides are bound to trap addresses, so a call to a missing
function stops with `unresolved import _name` instead of a random crash.

For now it runs only three small test programs built into the app
(`app/src/test/fixtures/macho`, rebuilt by `build.sh` with clang and ld64.lld, no
Apple SDK). Use **Mach-O loader test** in the app to run them on your device.

Limits: no arm64e (pointer authentication; the loader refuses such images, and
many phones, as far as I know the Pixel 7 among them, lack the CPU feature),
no initializers, thread-locals, variadic libc functions, Objective-C setup or
dependent libraries yet. Real apps will stop at their first missing import;
Stage 2's import report shows what that list looks like.

## Goals

Long term:

- IPA parsing and extraction
- Mach-O ARM64 parsing and loading
- Dynamic linking compatibility
- Objective-C runtime compatibility
- Basic Foundation and UIKit APIs
- Android graphics integration

Each stage must produce a verifiable result before the next one starts.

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
- **Analysis** (`app/src/main/cpp/analysis`): ZIP, plist, Mach-O header, DMG/GPT,
  read-only APFS, IPA and IPSW analyzers. Pure C++ on top of zlib and Apple's
  LZFSE decoder (`third_party/lzfse`, BSD license).

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for details.

## Technology stack

Kotlin 2.2.20, Jetpack Compose (Material 3), C++20, zlib (NDK) and Apple's LZFSE decoder (vendored), Android NDK r28 (28.2.13676358),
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

- Analysis only: nothing is loaded or executed.
- The root filesystem image must be *stored* (not deflated) inside the IPSW, and APFS
  (iOS 10.3+). Compressed-in-ZIP images and HFS+ are reported, not read.
- decmpfs-compressed files are read only for inline zlib/lzvn/raw data.
- The APFS reader has not been verified against a real iOS firmware yet.
- Analysis stops if the app is killed in the background; keep the screen on for large files.
- `arm64-v8a` only: x86_64 emulators are not supported.
- No Gradle wrapper is committed yet (see BUILDING.md).
- Native tests use synthetic fixtures (and run under sanitizers in CI); the Kotlin UI
  and Gradle build are exercised by CI only. No instrumented (on-device) tests yet.

## Roadmap

Stage 0 Project Bootstrap ✓ · Stage 1 IPA/IPSW analysis (implemented; awaiting verification on a real firmware) · Stage 2 Mach-O Analysis ·
Stage 3 Mach-O Loader · Stage 4 Objective-C Runtime · Stage 5 Foundation
Compatibility · Stage 6 Basic UIKit · Stage 7 First Test IPA.
Details in [docs/ROADMAP.md](docs/ROADMAP.md).

## License

MIT, see [LICENSE](LICENSE).
