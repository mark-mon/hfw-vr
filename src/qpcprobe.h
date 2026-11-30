#pragma once
// Dev (HFWVR): which code reads the clock (QueryPerformanceCounter) on which thread - hunt for the frame delta time.
namespace qpcprobe {
void Install();                 // hooks kernel32!QueryPerformanceCounter (pass-through)
void SetMainThread(unsigned long tid);
bool Hooked();
// Clock hold: until EndOverride, QueryPerformanceCounter on THIS thread returns `value`.
void BeginOverride(long long value);
void EndOverride();
// HFWVR time sync: until EndShift, QueryPerformanceCounter on THIS thread returns the real counter minus `ticks`.
void BeginShift(long long ticks);
void EndShift();
long long RealNow();
long long Freq();  // QueryPerformanceFrequency
long ShiftReads();
// TimeSync bit 4: until set back to 0, the clock (QPC, timeGetTime, system time) on EVERY thread runs `ticks` behind.
void SetGlobalShift(long long ticks);
}
