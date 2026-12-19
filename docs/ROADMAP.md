# Roadmap

Each stage must produce a verifiable result before the next one starts.

| Stage | Name | Goal |
|---|---|---|
| 0 | Project Bootstrap | Android app, C++20 runtime, JNI bridge, CI, docs. **Current stage.** |
| 1 | IPA Parser | Open an `.ipa` (zip), read `Info.plist`, locate the main executable and resources. |
| 2 | Mach-O Analysis | Parse Mach-O / fat headers, load commands, segments, symbols and dependencies for ARM64 binaries; report only, no execution. |
| 3 | Mach-O Loader | Map segments into memory, apply rebases and binds, resolve imports against compatibility stubs. |
| 4 | Objective-C Runtime | Implement the Objective-C runtime ABI needed by simple apps (classes, selectors, message dispatch). |
| 5 | Foundation Compatibility | Core Foundation / Foundation subset (strings, collections, run loop basics). |
| 6 | Basic UIKit | Minimal UIKit subset rendered through Android graphics. |
| 7 | First Test IPA | A purpose-built simple IPA runs end to end. |

Open design questions (to resolve before or during the relevant stage):

- Darwin syscall and libSystem compatibility strategy (Stage 3).
- How to deal with ABI differences between Darwin ARM64 and Linux AArch64 (Stage 3).
- Graphics path: Surface / Vulkan / Skia (Stage 6).
