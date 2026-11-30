#pragma once
// HFWVR: the game's rendering feature toggles (debug commands ToggleRenderingFeature.*), for the Effects menu page.
#include <string>
#include <vector>

namespace render_features {
struct Feature {
    std::string name;
    int id = 0;
    bool toggled = false;  // flipped by us (odd number of toggles)
};
void Install();                  // parse the game's command registration (call after the exe is unpacked)
std::vector<Feature>& List();
void Request(int id);            // queue a toggle (runs on the main thread at the next frame start)
void OnMainThreadFrame();        // stereo_render frame timer hook
}
