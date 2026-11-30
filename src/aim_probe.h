#pragma once
// HFW 0.30: the game's aim ray hit point from the left eye's depth buffer (see aim_probe.cpp).
#include <d3d12.h>
#include "stereo_edge.h"
namespace aim_probe {
// hfw_cam, left eye camera update: the rendered camera (after head / eye; Decima axes) and the game's aim ray (its own
// camera before the mod's undo), orbit distance (m)
void NoteCamera(const double camPos[3], const float R[3], const float U[3], const float F[3], const double rayO[3],
                const float rayD[3], float orbit);
void OnEvaluate(ID3D12GraphicsCommandList* cl, const stereo_edge::Inputs& in);   // sl_hooks, at each DLSS evaluate
float HitPastPivot();   // metres past the pivot where the ray hits (smoothed), -1 = no recent measurement
}
