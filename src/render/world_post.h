#pragma once

namespace WorldPost {
inline constexpr char preference[] = "$pref::Torch::WorldPostProcessing";

// Apply to the current scene color buffer, leaving depth and stencil intact.
// The caller draws HUD and GUI afterward.
void render();
void shutdown();
}
