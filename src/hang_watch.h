#pragma once
// HFW 0.23b: freeze diagnostics. If the game stops presenting for 4 s, log the present thread's breadcrumb stage and
// the call stacks of the registered threads (present thread, the game's XInput thread) once.
namespace hang_watch {
void Start();
void Stage(int s);          // present-thread breadcrumb
void NotePresent();
void RegisterThisThread(const char* name);  // remembers the calling thread (once per name)
void Enter(int what);       // in-flight counters: 0 = game XInputGetState hook, 1 = OpenXR sync
void Leave(int what);
}
