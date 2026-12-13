#include "loader/demonsSoulsMouseCamera.h"

#include "common/virtualMemory.h"
#include "graphics/host_gpu/renderer/demonsSouls.h"
#include "kernel/memory.h"
#include "loader/guestCode.h"
#include "loader/runtimeLinker.h"

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(__x86_64__) || defined(_M_X64)
#ifndef XBYAK_NO_EXCEPTION
#define XBYAK_NO_EXCEPTION
#endif
#include <xbyak/xbyak.h>
#endif

namespace Loader::DemonsSoulsMouseCamera {
namespace {
// Beside the idle wait's page (DemonsSoulsIdle: base + 0x8000000, one page).
constexpr uint64_t PageSize = 0x4000, CaveOffset = 0x8000000 + 0x4000;
// Radians a mouse count turns at MouseSensitivity=1 (about 3500 counts a full turn).
constexpr double RadiansPerCount = 0.0018;
// The camera counts as live this long after its last update (it updates at the game's 30-60 Hz).
constexpr int64_t LiveMs = 100;

// Shared with the patch: the pending pitch and yaw (two floats, the patch takes them with an XCHG) and the count of the
// free camera's updates.
struct alignas(64) SharedState {
	std::atomic<uint64_t> pending {0};
	std::atomic<uint32_t> updates {0};
};
SharedState g_state;

uint64_t               cave = 0, site = 0;
std::array<uint8_t, AddSize> installed {}, original {};

bool Enabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_MOUSE_DIRECT");
		return value == nullptr || value[0] != '0';
	}();
	return enabled;
}

double Scale() {
	static const double scale = [] {
		const char* value = std::getenv("KYTY_MOUSE_DIRECT_SCALE");
		const double v = value != nullptr && value[0] != '\0' ? std::strtod(value, nullptr) : 1.0;
		return v > 0.0 ? v : 1.0;
	}();
	return scale;
}

#if defined(__x86_64__) || defined(_M_X64)
// At the two adds: the pending turn (xchg'd to 0) joins the stick's (XMM1 pitch, XMM0 yaw); a pitch turn moves the
// pitch's target too (clamped like the pitch), as the stick's does, so the easing does not pull it back. Then the two
// adds and back. RAX: the camera, RBX: its controller; R10/R11, XMM2-XMM4 and the flags are free here (set again
// before their next reads).
void Emit(Xbyak::CodeGenerator& c, uint64_t back) {
	using namespace Xbyak::util;
	Xbyak::Label skip;
	c.mov(r10, reinterpret_cast<uint64_t>(&g_state));
	c.xor_(r11d, r11d);
	c.xchg(qword[r10], r11);
	c.vmovq(xmm2, r11);
	c.vmovshdup(xmm3, xmm2);
	c.vaddss(xmm0, xmm0, xmm3);
	c.vaddss(xmm1, xmm1, xmm2);
	c.test(r11d, r11d);
	c.jz(skip);
	c.vaddss(xmm4, xmm2, dword[rax + 0x140]);
	c.vminss(xmm4, xmm4, dword[rax + 0x1d4]);
	c.vmaxss(xmm4, xmm4, dword[rax + 0x1d8]);
	c.vmovss(dword[rax + 0x140], xmm4);
	c.L(skip);
	c.inc(dword[r10 + 8]);
	c.vaddss(xmm1, xmm1, dword[rax + 0x130]);
	c.vaddss(xmm0, xmm0, dword[rax + 0x134]);
	c.jmp(reinterpret_cast<const void*>(back), Xbyak::CodeGenerator::T_NEAR);
}
#endif
} // namespace

void Install(Program* program) {
#if defined(__x86_64__) || defined(_M_X64)
	static_assert(offsetof(SharedState, updates) == 8);
	if (cave != 0 || program == nullptr || !Enabled() || !Libs::Graphics::DemonsSouls::IsSupportedGame() ||
	    program->file_name.filename() != "eboot.bin" || program->mapped_size > CaveOffset ||
	    program->base_vaddr > UINT64_MAX - CaveOffset - PageSize)
		return;
	const auto found = GuestCode::FindUnique(*program, GuestCode::Pattern(AddSite));
	if (!found) {
		std::printf("Demon's Souls direct mouse camera: no camera update of a known build found; the mouse drives the "
		            "right stick\n");
		return;
	}
	const uint64_t at        = *found + AddSiteAt;
	const auto     requested = program->base_vaddr + CaveOffset;
	const auto     allocated = Libs::LibKernel::Memory::AllocateRuntimeMemory(
        requested, PageSize, Common::VirtualMemory::Mode::ExecuteReadWrite, "demons_souls_mouse_camera", true);
	if (allocated != requested) {
		if (allocated) Libs::LibKernel::Memory::FreeGuestMemory(allocated, PageSize);
		return;
	}
	Xbyak::ClearError();
	Xbyak::CodeGenerator code(PageSize, reinterpret_cast<void*>(allocated));
	Emit(code, at + AddSize);
	code.ready();
	if (Xbyak::GetError() || !Common::VirtualMemory::FlushInstructionCache(allocated, code.getSize()) ||
	    !Libs::LibKernel::Memory::ProtectGuestMemory(allocated, PageSize, Common::VirtualMemory::Mode::ExecuteRead,
	                                                 nullptr)) {
		Libs::LibKernel::Memory::FreeGuestMemory(allocated, PageSize);
		return;
	}
	installed.fill(0x90);
	installed[0]        = 0xe9;
	const auto distance = static_cast<int32_t>(allocated - (at + 5));
	std::memcpy(installed.data() + 1, &distance, sizeof(distance));
	std::memcpy(original.data(), reinterpret_cast<const void*>(at), original.size());
	// Installed before module initializers or guest threads run; the code stays writable for loader patches.
	std::memcpy(reinterpret_cast<void*>(at), installed.data(), installed.size());
	if (!Common::VirtualMemory::FlushInstructionCache(at, installed.size())) {
		std::memcpy(reinterpret_cast<void*>(at), original.data(), original.size());
		Common::VirtualMemory::FlushInstructionCache(at, original.size());
		Libs::LibKernel::Memory::FreeGuestMemory(allocated, PageSize);
		return;
	}
	cave = allocated;
	site = at;
	std::printf("Demon's Souls direct mouse camera: installed at eboot+0x%llx (KYTY_MOUSE_DIRECT=0 off)\n",
	            static_cast<unsigned long long>(at - program->base_vaddr));
#endif
}

void Clear() {
	if (!cave) return;
	std::array<uint8_t, AddSize> bytes {};
	std::memcpy(bytes.data(), reinterpret_cast<const void*>(site), bytes.size());
	if (bytes == installed) {
		std::memcpy(reinterpret_cast<void*>(site), original.data(), bytes.size());
		Common::VirtualMemory::FlushInstructionCache(site, bytes.size());
	}
	Libs::LibKernel::Memory::FreeGuestMemory(cave, PageSize);
	cave = site = 0;
	g_state.pending.store(0);
}

// Called from the input thread only.
bool Live() {
	if (cave == 0) return false;
	static uint32_t last_updates = 0;
	static auto     last_change  = std::chrono::steady_clock::time_point {};
	static bool     was_live     = false;
	const auto      now          = std::chrono::steady_clock::now();
	const uint32_t  updates      = g_state.updates.load(std::memory_order_relaxed);
	if (updates != last_updates) {
		last_updates = updates;
		last_change  = now;
	}
	const bool live =
	    std::chrono::duration_cast<std::chrono::milliseconds>(now - last_change).count() < LiveMs;
	if (was_live && !live) g_state.pending.store(0, std::memory_order_relaxed); // no turn saved up for later
	was_live = live;
	return live;
}

bool AddMotion(int delta_x, int delta_y, float sensitivity) {
	if (!Live()) return false;
	const double scale = RadiansPerCount * Scale() * (sensitivity > 0.0f ? sensitivity : 1.0f);
	const auto   pitch = static_cast<float>(delta_y * scale), yaw = static_cast<float>(delta_x * scale);
	uint64_t     old   = g_state.pending.load(std::memory_order_relaxed), next = 0;
	do {
		const float p = std::bit_cast<float>(static_cast<uint32_t>(old)) + pitch;
		const float y = std::bit_cast<float>(static_cast<uint32_t>(old >> 32)) + yaw;
		next = static_cast<uint64_t>(std::bit_cast<uint32_t>(p)) | (static_cast<uint64_t>(std::bit_cast<uint32_t>(y)) << 32);
	} while (!g_state.pending.compare_exchange_weak(old, next, std::memory_order_acq_rel));
	return true;
}
} // namespace Loader::DemonsSoulsMouseCamera
