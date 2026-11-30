#pragma once
#include <cstdint>
// HFWVR JitterSync: in synchronized stereo the game's TAA / DLSS jitter (Halton(2,3), 64 phases, index = frame number)
// alternates between the eyes, so each eye only ever gets half the pattern (left x in [0, 0.5), right in [-0.5, 0)) and
// its DLSS reconstructs from half the samples (test 061; right eye ~20 % softer, test 059 / 060). JitterSync adds a
// projection offset so both eyes of a tick get Halton(tick) and reports that jitter to Streamline.
namespace jittersync {
void OnFrameStart();                                  // main thread, frame timer
void OnToken(uint32_t frameIndex);                    // main thread, slGetNewFrameToken
bool ProjOffset(int eye, float* dxNdc, float* dyNdc);  // main thread, render view (camhook ApplyHead)
// render thread, slSetConstants: the game's jitter for frame `frameIndex` (pixels, in/out) -> what was rendered
bool AdjustJitter(uint32_t frameIndex, float* jitter);
// render thread: remove our projection offsets of frame `frameIndex` and its predecessor from clipToPrevClip /
// prevClipToClip (row-major 4x4, row vectors)
bool FixClipToPrev(uint32_t frameIndex, float* c2p, float* p2c);
void SetRenderSize(uint32_t w, uint32_t h);
void LogStats();
void DebugFrames(int n);  // dev: log the next n (serial, game jitter) pairs
}
