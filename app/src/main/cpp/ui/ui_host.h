// Stage 6: the boundary between the native UIKit (running on the guest thread) and the
// Android UI. The guest side publishes display lists; the host side posts touches.
//
// Display list format (little endian), after an 16 byte header
//   u32 magic 'ILDL' (0x4C444C49), u32 version (1), f32 screen width (pt), f32 screen height (pt):
//   op 1  FILL     f32 x y w h radius, u32 argb
//   op 2  STROKE   f32 x y w h radius width, u32 argb
//   op 3  TEXT     f32 x y w h size, u32 argb, u8 bold, u8 align (0 left 1 center 2 right), u8 maxLines (0 = any), u8 pad, u32 n, n bytes UTF-8
//   op 4  CLIP     f32 x y w h radius        (push)
//   op 5  UNCLIP                              (pop)
// All coordinates are in points, absolute within the screen.
#pragma once

#include <cstdint>
#include <vector>

namespace ilayer::ui {

// Clears queued events, the last frame and the quit flag. Call before starting a program.
void hostReset();
// Real screen size in pixels. The logical width is always 390 pt (iPhone 13/14 class).
void setScreenPixels(int widthPx, int heightPx);
// True while a program is inside UIApplicationMain.
bool isRunning();
// Latest frame newer than `afterSeq`; false when there is none. `seq` receives its number.
bool copyFrame(uint64_t afterSeq, std::vector<uint8_t>* out, uint64_t* seq);
// Blocks until a frame newer than `afterSeq` exists (or the timeout expires).
bool waitForFrame(uint64_t afterSeq, int timeoutMs);

enum TouchPhase { kTouchBegan = 0, kTouchMoved = 1, kTouchEnded = 2, kTouchCancelled = 3 };
void postTouch(int phase, double xPt, double yPt);
// Asks UIApplicationMain to return `exitCode`.
void postQuit(int exitCode);

// Tests: runs queued work on the calling thread instead of the UIApplicationMain loop.
// Renders the current window hierarchy into a display list and publishes it.
void renderNow();
// Tests: delivers a touch synchronously on the calling thread.
void dispatchTouchNow(int phase, double x, double y);

}  // namespace ilayer::ui
