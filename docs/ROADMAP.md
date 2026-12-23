# Roadmap

Each stage must produce a verifiable result before the next one starts.

| Stage | Name | Goal |
|---|---|---|
| 0 | Project Bootstrap | Android app, C++20 runtime, JNI bridge, CI, docs. **Done.** |
| 1 | IPA / IPSW analysis | Open an `.ipa` or `.ipsw`: read plists, Mach-O headers, DMG/GPT/APFS; report contents and rank what a later stage could run. **Done** (verified on iOS 12.0 16A366: 76 apps found). |
| 2 | Mach-O Analysis | Parse load commands, segments, sections, symbols, imports (grouped by library), Objective-C / Swift metadata for ARM64 binaries; cross-app import statistics; report only, no execution. **Done** (verified on iOS 12.0 16A366). |
| 3 | Mach-O Loader | Map segments into memory, apply rebases and binds (classic and chained fixups), resolve imports against compatibility stubs. Done (verified on a Pixel 7): loader, minimal libSystem shim and guest runner work on built-in test programs; arm64e (pointer authentication), initializers, TLS, variadic functions and loading dependent libraries are not done. Execution is verified by the ARM64 CI job and on-device self-test, not in the x86 sandbox. |
| 4 | Objective-C Runtime | Implement the Objective-C runtime ABI needed by simple apps (classes, selectors, message dispatch). | Done: classes, categories, selectors, objc_msgSend (asm), NSObject, MRC/ARC entry points and +load are implemented and covered by two guest programs; verified only by the ARM64 CI job and device self-test.
| 5 | Foundation Compatibility | Core Foundation / Foundation subset (strings, collections, run loop basics). | Done: strings, numbers, arrays, dictionaries, NSNull, NSLog and blocks are implemented; NSData/NSDate/NSBundle/NSFileManager/NSError etc. are still missing. Verified only by the ARM64 CI job and the device self-test.
| 6 | Basic UIKit | Minimal UIKit subset rendered through Android graphics. | **Current stage** (0.8.0): a native UIKit subset (UIApplicationMain, UIWindow, UIView, UILabel, UIButton, UIViewController, UIColor, UIFont, timers, main-queue dispatch) draws into a display list that an Android screen renders; touches go back to the app. Ivar sliding lets app classes subclass the native classes. Missing: drawRect/Core Graphics, images, UITableView/UIScrollView, gesture recognizers, navigation controllers, text input, Auto Layout. Verified by the ARM64 CI job (guest app with a simulated touch); the Android screen is only compile-checked in CI until run on a device. |
| 7 | First Test IPA | A purpose-built simple IPA runs end to end. |

Open design questions (to resolve before or during the relevant stage):

- Darwin syscall and libSystem compatibility strategy (Stage 3).
- How to deal with ABI differences between Darwin ARM64 and Linux AArch64 (Stage 3).
- Graphics path: Surface / Vulkan / Skia (Stage 6).
