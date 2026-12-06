#pragma once

namespace Loader {
struct Program;

namespace DemonsSoulsPostProcessing {
// Optional engine overrides for Demon's Souls. Keep applying them after the game reloads its render settings.
void Install(const Program* program);
void Apply();
void Clear();
}
}
