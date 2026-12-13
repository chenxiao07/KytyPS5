// Dynamic resolution's control for Demon's Souls (demonsSoulsDynRes.h).
#include "loader/demonsSoulsDynRes.h"

#include "common/abi.h"
#include "common/virtualMemory.h"
#include "graphics/host_gpu/renderer/demonsSouls.h"
#include "kernel/memory.h"
#include "loader/demonsSoulsRenderSize.h"
#include "loader/demonsSoulsSuperResolution.h"
#include "loader/guestCode.h"
#include "loader/runtimeLinker.h"
#include "local/dyn-res.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#ifndef XBYAK_NO_EXCEPTION
#define XBYAK_NO_EXCEPTION
#endif
#include <xbyak/xbyak.h>

namespace Loader::DemonsSoulsDynRes {
namespace {
constexpr uint64_t PageSize = 0x4000, CaveOffset = 0x8000000 + 12 * PageSize;

// 01.007.000 eboot+0x90a614, in the video settings' setter (this in rdi, the display mode in esi): mov rax, [r15];
// mov [rbp - 0x20], rax; cmp [rdi + 0x3c], esi; je <the same mode: nothing to do>; mov r14d, esi; mov rbx, rdi; call
// <release the targets>; mov [rbx + 0x3c], r14d (the mode stored, its case's sizes, the targets made again).
constexpr const char* Setter = "49 8b 07 48 89 45 e0 39 77 3c 0f 84 ?? ?? ?? ?? 41 89 f6 48 89 fb e8 ?? ?? ?? ?? 44 89 73 3c";
constexpr uint64_t    CompareAt = 7, SameModeDisp = 0xc, ChangeAt = 0x10;
constexpr uint32_t    ModeAt = 0x3c, TrinityDisplayMode = 5;

// 01.007.000 eboot+0x94cd87, r_iblResolution's registration: mov edx, 0x76c; lea rax, [rip + <its cvar>]; add rdx,
// [rip + <the render settings' pointer>]. And eboot+0x9d2e48, the IBL target's getter: mov ecx, [rcx + 0x76c]; dec
// ecx; lea rdx, [rcx + 0x94]; cmp ecx, 3 (the value 1-3 picks RTT 0x93 + value, made at start-up; else the full 0x93).
constexpr const char* IblCvar   = "ba 6c 07 00 00 48 8d 05 ?? ?? ?? ?? 48 03 15 ?? ?? ?? ??";
constexpr const char* IblGetter = "8b 89 6c 07 00 00 ff c9 48 8d 91 94 00 00 00 83 f9 03";
constexpr uint64_t    IblPointerDisp = 15, IblPointerNext = 19, IblAt = 0x76c;
// EIBLResolution: Full, HalfX, HalfY, HalfXY; the share of the scene's pixels each renders.
constexpr uint32_t IblPercent[4] {100, 50, 50, 25};

DemonsSoulsRenderSize::Written g_written {};
bool                           g_coarse = false;
uint32_t                       g_applied_width = 0, g_applied_height = 0; // (the game's thread only)
uint64_t                       g_ibl_pointer = 0;                          // (0: no effect stages)
bool                           g_ibl_read    = false;                      // (the game's thread only)
uint32_t                       g_ibl_values[3] {};
uint32_t                       g_ibl_count = 0, g_ibl_written = 0;

// The effect stages: r_iblResolution (the specular IBL / reflections buffer) lowered from the configured value to
// HalfX and then HalfXY. Every reader takes the value each frame (the target picked among the ones made at start-up,
// its size and UV factors derived from it), so a change re-creates nothing.
void ApplyEffects() {
	uint64_t settings = 0;
	std::memcpy(&settings, reinterpret_cast<const void*>(g_ibl_pointer), sizeof(settings));
	if (settings == 0) return;
	const auto field = settings + IblAt;
	if (!g_ibl_read) {
		g_ibl_read = true;
		uint32_t configured = 0;
		std::memcpy(&configured, reinterpret_cast<const void*>(field), sizeof(configured));
		if (configured > 3) return;
		g_ibl_values[g_ibl_count++] = configured;
		if (configured == 0) g_ibl_values[g_ibl_count++] = 1;
		if (configured != 3) g_ibl_values[g_ibl_count++] = 3;
		uint32_t percents[3] {};
		for (uint32_t i = 0; i < g_ibl_count; i++)
			percents[i] = IblPercent[g_ibl_values[i]];
		g_ibl_written = configured;
		Libs::Graphics::DynRes::SetEffects(percents, g_ibl_count);
		std::printf("[dynres] Demon's Souls: effect stages: r_iblResolution (specular IBL / reflections) %u%%%s%s of the "
		            "scene's pixels\n",
		            percents[0], g_ibl_count > 1 ? " -> " : " (already the lowest: none)",
		            g_ibl_count > 2   ? (std::to_string(percents[1]) + "% -> " + std::to_string(percents[2]) + "%").c_str()
		            : g_ibl_count > 1 ? (std::to_string(percents[1]) + "%").c_str()
		                              : "");
		std::fflush(stdout);
	}
	if (g_ibl_count < 2) return;
	const uint32_t value = g_ibl_values[std::min(Libs::Graphics::DynRes::EffectStage(), g_ibl_count - 1)];
	if (value == g_ibl_written) return;
	std::memcpy(reinterpret_cast<void*>(field), &value, sizeof(value));
	g_ibl_written = value;
}

// The setter's mode check: nonzero re-creates the targets for this mode (the governor's size written for it).
int KYTY_SYSV_ABI OnModeSet(uint64_t settings, uint32_t mode) {
	if (g_ibl_pointer != 0) ApplyEffects();
	if (!g_coarse) return 0;
	uint32_t current = 0;
	std::memcpy(&current, reinterpret_cast<const void*>(settings + ModeAt), sizeof(current));
	if (current != mode || mode != TrinityDisplayMode) return 0;
	const auto target = Libs::Graphics::DynRes::Target();
	if (target.height == 0 || target.height < DemonsSoulsRenderSize::LeastRenderHeight ||
	    target.width > g_written.size.width || target.height > g_written.size.height ||
	    (target.width == g_applied_width && target.height == g_applied_height))
		return 0;
	const uint32_t pair[2] {target.width, target.height};
	std::memcpy(reinterpret_cast<void*>(g_written.pair), pair, sizeof(pair));
	std::memcpy(reinterpret_cast<void*>(g_written.width), &target.width, sizeof(uint32_t));
	std::memcpy(reinterpret_cast<void*>(g_written.height), &target.height, sizeof(uint32_t));
	std::printf("[dynres] Demon's Souls: the 3D's targets made again at %ux%u (from %ux%u)\n", target.width,
	            target.height, g_applied_width, g_applied_height);
	std::fflush(stdout);
	g_applied_width  = target.width;
	g_applied_height = target.height;
	return 1;
}
} // namespace

void Install(Program* program) {
#if defined(__x86_64__) || defined(_M_X64)
	if (program == nullptr || !Libs::Graphics::DemonsSouls::IsSupportedGame() ||
	    program->file_name.filename() != "eboot.bin")
		return;
	const char* coarse_env = std::getenv("KYTY_DYN_RES_COARSE");
	bool        coarse     = coarse_env != nullptr && *coarse_env == '1';
	if (!Libs::Graphics::DynRes::Wanted()) {
		if (coarse) std::printf("[dynres] Demon's Souls: KYTY_DYN_RES_COARSE=1 needs KYTY_DYN_RES=1 too; off\n");
		return;
	}
	if (program->mapped_size > CaveOffset || program->base_vaddr > UINT64_MAX - CaveOffset - PageSize) return;
	const auto site = GuestCode::FindUnique(*program, GuestCode::Pattern(Setter));
	if (!site) {
		std::printf("[dynres] Demon's Souls: the video settings' setter is not of a known build (01.007.000); neither "
		            "the size nor the effects change\n");
		return;
	}
	uint64_t ibl_pointer = 0;
	if (Libs::Graphics::DynRes::EffectsWanted()) {
		const auto cvar   = GuestCode::FindUnique(*program, GuestCode::Pattern(IblCvar));
		const auto getter = GuestCode::FindUnique(*program, GuestCode::Pattern(IblGetter));
		if (cvar && getter) {
			int32_t disp = 0;
			std::memcpy(&disp, reinterpret_cast<const void*>(*cvar + IblPointerDisp), sizeof(disp));
			ibl_pointer = *cvar + IblPointerNext + static_cast<int64_t>(disp);
		} else {
			std::printf("[dynres] Demon's Souls: r_iblResolution's settings not found (not 01.007.000?); no effect stages\n");
		}
	}
	if (coarse) {
		g_written = DemonsSoulsRenderSize::TrinityWritten();
		if (!DemonsSoulsSuperResolution::Active() || g_written.pair == 0 || g_written.size.height == 0) {
			std::printf("[dynres] Demon's Souls: the size control needs the PS5 Pro path (KYTY_UPSCALER) with its 4K "
			            "output and a render height other than its 1512 (KYTY_RENDER_HEIGHT); the size stays\n");
			coarse = false;
		} else if (!DemonsSoulsSuperResolution::SetLeastHeight(program, DemonsSoulsRenderSize::LeastRenderHeight)) {
			// (The super resolution down to the least size the control applies: IsEnabled wants at least its height.)
			std::printf("[dynres] Demon's Souls: the super resolution's least height not found; the size stays\n");
			coarse = false;
		}
	}
	if (!coarse && ibl_pointer == 0) return;
	const auto requested = program->base_vaddr + CaveOffset;
	const auto allocated = Libs::LibKernel::Memory::AllocateRuntimeMemory(
	    requested, PageSize, Common::VirtualMemory::Mode::ExecuteReadWrite, "demons_souls_dyn_res", true);
	if (allocated != requested) {
		if (allocated) Libs::LibKernel::Memory::FreeGuestMemory(allocated, PageSize);
		return;
	}
	int32_t same_disp = 0;
	std::memcpy(&same_disp, reinterpret_cast<const void*>(*site + SameModeDisp), sizeof(same_disp));
	const uint64_t same   = *site + ChangeAt + static_cast<int64_t>(same_disp);
	const uint64_t change = *site + ChangeAt;
	using namespace Xbyak::util;
	Xbyak::ClearError();
	Xbyak::CodeGenerator c(PageSize, reinterpret_cast<void*>(allocated));
	// RSP is 0 mod 16 here (the setter's frame): 72 bytes saved and 8 more keep it so for the call. The pops keep the flags.
	for (const auto& reg: {rdi, rsi, rax, rcx, rdx, r8, r9, r10, r11})
		c.push(reg);
	c.sub(rsp, 8);
	c.mov(rax, reinterpret_cast<uint64_t>(&OnModeSet));
	c.call(rax);
	c.add(rsp, 8);
	c.test(eax, eax);
	for (const auto& reg: {r11, r10, r9, r8, rdx, rcx, rax, rsi, rdi})
		c.pop(reg);
	c.jnz(reinterpret_cast<const void*>(change));
	// (The moved check.)
	c.cmp(dword[rdi + ModeAt], esi);
	c.je(reinterpret_cast<const void*>(same));
	c.jmp(reinterpret_cast<const void*>(change), Xbyak::CodeGenerator::T_NEAR);
	c.ready();
	if (Xbyak::GetError() || !Common::VirtualMemory::FlushInstructionCache(allocated, c.getSize()) ||
	    !Libs::LibKernel::Memory::ProtectGuestMemory(allocated, PageSize, Common::VirtualMemory::Mode::ExecuteRead, nullptr)) {
		Libs::LibKernel::Memory::FreeGuestMemory(allocated, PageSize);
		return;
	}
	// cmp; je (9 bytes) -> jmp thunk; nops (installed before guest threads run; nothing jumps into them).
	uint8_t code[ChangeAt - CompareAt];
	std::memset(code, 0x90, sizeof(code));
	code[0]                 = 0xe9;
	const auto displacement = static_cast<int32_t>(allocated - (*site + CompareAt + 5));
	std::memcpy(code + 1, &displacement, sizeof(displacement));
	std::memcpy(reinterpret_cast<void*>(*site + CompareAt), code, sizeof(code));
	Common::VirtualMemory::FlushInstructionCache(*site + CompareAt, sizeof(code));
	g_ibl_pointer = ibl_pointer;
	if (ibl_pointer != 0)
		std::printf("[dynres] Demon's Souls: effects first (KYTY_DYN_RES_FX): r_iblResolution lowered before the render "
		            "size, raised after it (settings pointer eboot+0x%llx)\n",
		            static_cast<unsigned long long>(ibl_pointer - program->base_vaddr));
	if (coarse) {
		g_coarse         = true;
		g_applied_width  = g_written.size.width;
		g_applied_height = g_written.size.height;
		Libs::Graphics::DynRes::SetController({g_written.size.width, g_written.size.height});
		std::printf("[dynres] Demon's Souls: the render size follows the governor through the display mode's "
		            "re-creation (KYTY_DYN_RES_COARSE, eboot+0x%llx), at most %ux%u; each step re-creates the 3D's "
		            "targets\n",
		            static_cast<unsigned long long>(*site - program->base_vaddr), g_written.size.width,
		            g_written.size.height);
	}
#else
	(void)program;
#endif
}

} // namespace Loader::DemonsSoulsDynRes
