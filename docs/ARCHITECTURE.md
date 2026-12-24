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

## Analysis (Stages 1-2)

Stage 2 adds `macho_detail.{h,cpp}`: `analyzeMachO(source, slice)` reads load commands,
segments / sections, `LC_SYMTAB` undefined symbols (grouped by library ordinal),
Objective-C sections (`__objc_classlist`, `__objc_classname`, `__objc_methname`)
and Swift sections. The result hangs off `Candidate::detail` and is serialized
under `candidates[].detail`; the IPSW scan also aggregates `importStats`.
Exports tries, bind opcodes and chained-fixup tables are not decoded yet.


`app/src/main/cpp/analysis` is independent of JNI and Android. Data flows through
a `ByteSource` abstraction (random-access, read-only), so nothing is ever copied
wholesale:

```
fd (Kotlin detachFd) -> FdSource -> ZipArchive (zip/zip64)
   IPA : Info.plist -> main executable (prefix of the deflated entry) -> macho_peek -> classify
   IPSW: BuildManifest -> rootfs .dmg (stored entry) -> DmgImage (UDIF, lazy chunk cache)
         -> findPartitions (GPT) -> ApfsVolume -> SystemVersion.plist, LaunchDaemons,
            /sbin /usr/libexec /Applications ... -> macho_peek -> classify
```

- `AnalysisReport` is serialized to JSON by `report.cpp` and parsed on the Kotlin side
  (`AnalysisReport.kt`); `AnalysisContext` carries progress and cancellation, polled by
  the UI through `RuntimeBridge`.
- `classify.cpp` maps a binary's linked libraries to the first roadmap stage that could
  run it (libSystem only = 3, + Objective-C = 4, + Foundation = 5, UIKit = 6, SwiftUI or
  Swift runtime = beyond), and lists blockers (FairPlay, no arm64 slice, simulator build).
- All parsers validate every offset and length and never trust sizes from the file;
  the test suite fuzzes them under ASan/UBSan.
- The file descriptor is owned by native code once passed in (`runAnalysis` always closes it).

## Build layout

- `app/src/main/cpp/CMakeLists.txt` is the file Gradle builds. It defines the static
  libraries `ilayer_core` (runtime + logger), `ilayer_analysis` and `ilayer_lzfse`
  (vendored Apple decoder), and `ilayer_runtime` (shared library = `jni_bridge.cpp` + those).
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

## Loader (Stage 3)

`loader/loader.{h,cpp}`: `loadImage(source, slice, resolver)` reserves address
space, copies segments, runs rebase / bind / lazy-bind opcode streams or chained
fixups (pointer formats 2 and 6), asks the `SymbolResolver` for each import and
finally applies page protections. Unresolved imports are bound into a PROT_NONE
trap region (16 bytes per symbol) so a fault address identifies the symbol.

`loader/libsystem_shim.cpp` is the resolver for the libSystem family: a small
table of C functions (`puts`, `write`, `malloc`, `strlen`, `exit`, ...). Darwin
and Linux AArch64 share the calling convention for non-variadic functions;
variadic ones (printf) need a different treatment and are not provided.

`loader/runner.cpp` runs `main` on a pthread with its own signal stack. SIGSEGV /
SIGILL / SIGBUS / SIGFPE handlers (chained to the previous handlers for faults
outside guest code) turn crashes into a `RunResult`; `exit()` unwinds with
`siglongjmp`. Execution exists only on ARM64 Linux / Android builds.

`loader/selftest.cpp` ties it together for the app (JNI `nativeRunLoaderSelfTest`)
and the tests (`ilayer_loader_test`).

## Objective-C runtime (Stage 4)

`objc/objc_runtime.{h,cpp}`. Registered from the loader's `FixupHook` (segments still writable):
classes (`__objc_classlist`), categories, protocols (counted), selector references (re-pointed to
interned selectors), `+load` (run on the guest thread right before `main`).

- `objc_msgSend` / `msgSendSuper(2)` are AArch64 assembly trampolines that preserve x0–x8 and q0–q7
  and tail-jump to the IMP found by a C++ lookup. No method cache yet (plain hash lookup).
- Built-in `NSObject` (alloc/init/retain/release/isKindOfClass/respondsToSelector/…), MRC and ARC entry
  points (`objc_retain`, `objc_storeStrong`, autorelease pools, `objc_alloc_init`, …).
- Not supported: dynamic class creation, weak references, exceptions, associated objects, ivar sliding,
  Swift classes. Small (relative) method lists are implemented but untested (no fixture produces them).
- Execution is verified only by the ARM64 CI job and the on-device self-test; x86 hosts check registration.

## Foundation subset (Stage 5)

`objc/foundation.cpp`: native NSString/NSMutableString (constant strings use the
`___CFConstantStringClassReference` layout, UTF-16 literals are converted on first use),
NSNumber, NSArray/NSMutableArray, NSDictionary/NSMutableDictionary (insertion order, linear
lookup), NSNull, `NSLog`, `printf`, `NSStringFromClass`, `NSClassFromString`, and the blocks
runtime (`_Block_copy/release`, `_Block_object_assign/dispose`, `__block` variables, `objc_retainBlock`).
Literals, subscripting, fast enumeration (`for in`) and ARC block copies are covered by `foundation.m`.

- Darwin variadics: every variadic argument is on the stack, so `NSLog`, `stringWithFormat:`,
  `appendFormat:`, `arrayWithObjects:` and `dictionaryWithObjectsAndKeys:` enter through small
  assembly stubs that pass the stack pointer to C++ (`formatWithArgs`).
- Resolution is by symbol name, whatever library a binary names.
- Not done: NSData, NSDate, NSBundle, NSFileManager, NSUserDefaults, NSError, NSRunLoop, NSSet,
  sorting, KVC/KVO, threads. `NSLog` prints only the message (no timestamp/process prefix).
  Dictionary description order and quoting are approximations of Apple's.

## arm64e without PAC (experimental)

`loader/pac_patch.{h,cpp}`. arm64e images are loaded on CPUs without pointer authentication by
rewriting every PAuth instruction in place (all are 4 bytes): `RETAA/RETAB`→`RET`, `BRAA*/BLRAA*`→
`BR/BLR`, `LDRAA/LDRAB`→`LDR/LDUR`, `PAC*/AUT*/XPAC*`→`NOP`, `PACGA`→`MOV Xd,#0`, and the hint forms
(`PACIASP`, `AUTIASP`, `XPACLRI`, ...)→`NOP` (they are real on CPUs that have PAC, so they must go
too). Nothing is ever signed, so authentication always "succeeds". `LC_DATA_IN_CODE` ranges are skipped.
Authenticated fixups are decoded and stripped: chained formats 1/9/12 and arm64e threaded binds
(`BIND_OPCODE_THREADED`, dyld_chained_ptr_arm64e_* layouts).

- Verified: the rewriter against llvm-mc encodings (both sides assembled by llvm-mc, plus a
  590k-word cross-check against LLVM's disassembler: exactly the same set recognised), an
  assembly arm64e program in the self-test (CI ARM64 job / device).
- Not verified (no sample available): the arm64e fixup decoding on real binaries. Classic rebases that
  hold an encoded pointer are refused with a message naming the value.
- `LDRAA/LDRAB` with offsets below -256 (or write-back outside -256..255) have no single-instruction
  equivalent; the load is refused and the first location is reported.
- This does not make system apps run: their real code is in the dyld shared cache.

## Native UIKit (Stage 6)

`ui/uikit.cpp` implements a small UIKit as native Objective-C classes (instances are plain structs with the
isa pointer first). Classes of a loaded app that subclass them get their instance variables *slid* behind the
native layout when the image is registered (`registerImage` rewrites `class_ro_t` and the ivar offset
variables, superclass first).

* `UIApplicationMain` creates the delegate, sends `application:didFinishLaunchingWithOptions:` and then runs an
  event loop on the guest thread (touches, timers, main-queue blocks). While it runs the 30 s runner watchdog is off.
* After every event the view tree is laid out (`layoutSubviews`) and rendered into a binary display list
  (fill / stroke / text / clip, format in `ui/ui_host.h`). The JNI layer hands the latest frame to Kotlin
  (`DisplayList`, `AppScreen`), which draws it with Compose `Canvas` and posts touches back.
* Text width uses an approximation (about 0.55 em per Latin character), so `sizeToFit` can differ slightly from iOS.
* Not implemented: `drawRect:` / Core Graphics, images, scroll and table views, gesture recognizers, navigation
  controllers, text input, Auto Layout, transforms, animations (blocks run immediately).

## Missing frameworks (0.8.1)

Apps from a firmware import far more than we implement. Instead of dying at the first missing symbol:

* an unknown `_OBJC_CLASS_$_X` binds to a *stub class* whose unknown messages return nil (listed in the run report);
* in classic dyld info, unknown **non-lazy** binds (most likely data such as `NSString *const` keys) point at a
  zero-filled page; unknown **lazy** binds (calls) still trap and name the function;
* small Foundation additions: NSBundle (empty), NSURL, NSUserDefaults (memory), NSDate, NSError, NSData, `setenv`.

This is a heuristic: a program that depends on a stubbed class for real work will misbehave, not crash.

## Third-party IPAs (Stage 7, 0.9.0)

- **Lenient messaging**: in exploration runs an unrecognized selector returns nil and is logged ("Messages nobody answered") instead of aborting.
- **foundation_more.cpp**: NSNotificationCenter, NSSet, NSLock, NSFileManager (minimal), CF shims, and framework string constants (`NSFontAttributeName`, `…Notification` etc.) resolved to NSString slots.
- **UIKit additions**: UIScrollView with drag scrolling, UIImageView, placeholder views, tap gestures, UINavigationController, present/dismiss, UIAlertController/UIAlertAction.
- Not implemented yet: UIImage, nib/storyboard loading, UITableView content, CoreData, NSURLSession, threads/operation queues, Swift.
- Guest-code paths of these additions are exercised only by native host tests, not by ARM64 guest tests.

## Storyboards (0.9.1)

`run_archive` keeps `Info.plist`, `*.storyboardc/*` and `*.nib` of the app bundle in memory (`ui/nib.cpp`). When `UIMainStoryboardFile` is set, `UIApplicationMain` builds the window, the initial view controller and its views from the compiled nibs (NIBArchive parser in `ui/nib.cpp`), wires outlets/actions from `UINibConnectionsKey`, and assigns the window to the delegate. `UIStoryboard` exists too. The format knowledge is from memory and tested only against a hand-written nib: the run report prints a "Storyboard / nib loading" dump to correct it against real files. Not handled: segues, auto layout, table/collection cells, image assets.
