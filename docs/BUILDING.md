# Building iLayer

## Requirements

- JDK 17
- Android SDK with: platform `android-36`, build-tools `36.0.0`,
  NDK `28.2.13676358`, CMake `3.22.1`
- Gradle 8.14.3 (no wrapper is committed yet, see below)
- For host-side native tests: CMake >= 3.22, Ninja, a C++20 compiler and zlib development files (`zlib1g-dev`)

## Debug APK

Point Gradle at your SDK (`ANDROID_HOME`, or `sdk.dir` in `local.properties`),
then:

```sh
gradle assembleDebug
```

Output: `app/build/outputs/apk/debug/app-debug.apk`.

Install on a connected ARM64 device:

```sh
adb install -r app/build/outputs/apk/debug/app-debug.apk
```

Check that the ARM64 library is packaged:

```sh
unzip -l app/build/outputs/apk/debug/app-debug.apk | grep libilayer_runtime.so
# expected: lib/arm64-v8a/libilayer_runtime.so
```

### Gradle wrapper

The wrapper was not generated in the environment where Stage 0 was written
(no network access). Generate it once with network access and commit it:

```sh
gradle wrapper --gradle-version 8.14.3
git add gradlew gradlew.bat gradle/wrapper
```

CI pins Gradle 8.14.3 through `gradle/actions/setup-gradle`, so it does not
depend on the wrapper.

## Unit tests

Kotlin unit tests:

```sh
gradle testDebugUnitTest
```

Native runtime tests (no Android SDK needed):

```sh
cmake -S . -B build-host -G Ninja
cmake --build build-host
ctest --test-dir build-host --output-on-failure
```

Sanitizer run (what CI does; `ILAYER_FUZZ_SCALE` multiplies the number of fuzzing rounds):

```sh
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_FLAGS="-fsanitize=address,undefined" \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-sanitize-recover=undefined" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build-asan && ILAYER_FUZZ_SCALE=5 ctest --test-dir build-asan --output-on-failure
```

Optionally build the JNI library for the host (needs a JDK) to smoke-test it
from a JVM: add `-DILAYER_HOST_JNI=ON`.

## Version pins

All Android/Kotlin/Compose versions are pinned in `gradle/libs.versions.toml`;
NDK and CMake versions in `app/build.gradle.kts`.

## CI

`.github/workflows/android.yml` runs the host native tests, Kotlin unit tests
and `assembleDebug`, verifies the APK contains the ARM64 library, and uploads
the APK as the `ilayer-debug-apk` artifact. No secrets are required.
