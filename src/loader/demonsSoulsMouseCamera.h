#pragma once

#include <cstddef>
#include <string_view>

namespace Loader {
struct Program;
namespace DemonsSoulsMouseCamera {
// The direct mouse camera (KYTY_MOUSE_DIRECT=0 off): the mouse turns the camera's yaw and pitch by its own counts,
// added where the game adds the right stick's turn (the stick's speed curve, smoothing and acceleration left out),
// inside the game's own pitch limits and angle wrap.
void Install(Program* program);
void Clear();

// The free camera ran within the last moments (not locked on, no menu or load): the mouse's motion turns it.
[[nodiscard]] bool Live();
// The mouse's motion (counts) for the next camera update; false when the camera does not take it (not installed, off,
// or not Live: the motion then goes to the right stick, as lock-on's target switch wants).
bool AddMotion(int delta_x, int delta_y, float sensitivity);

// The game's free-camera update (01.007.000: eboot+0x18d0d3) as it scales the right stick's two axes by the frame time
// and the turn speeds ([rbx+0x120], [rbx+0x124]) and adds them to the camera's pitch and yaw ([rax+0x130],
// [rax+0x134]); then it wraps the yaw, clamps the pitch to [rax+0x1d8]..[rax+0x1d4] and stores both. Lock-on and a
// fully deflected stick's accelerated turn take other paths. The pitch eases each update to its target, [rax+0x140].
inline constexpr std::string_view AddSite   = "c5 f2 59 8b 20 01 00 00 c5 fa 59 83 24 01 00 00 44 8b 07 c4 62 38 f2 0e "
                                              "8b 7f 04 c4 e2 40 f2 76 04 c5 f2 58 88 30 01 00 00 c5 fa 58 80 34 01 00 00";
inline constexpr size_t           AddSiteAt = 0x21; // the two adds (16 bytes) the patch takes over
inline constexpr size_t           AddSize   = 16;
} // namespace DemonsSoulsMouseCamera
} // namespace Loader
