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

DemonsSoulsRenderSize::Written g_written {};
uint32_t                       g_applied_width = 0, g_applied_height = 0; // (the game's thread only)

// The setter's mode check: nonzero re-creates the targets for this mode (the governor's size written for it).
int KYTY_SYSV_ABI OnModeSet(uint64_t settings, uint32_t mode) {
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
	const char* coarse = std::getenv("KYTY_DYN_RES_COARSE");
	if (coarse == nullptr || *coarse != '1' || program == nullptr || !Libs::Graphics::DemonsSouls::IsSupportedGame() ||
	    program->file_name.filename() != "eboot.bin")
		return;
	if (!Libs::Graphics::DynRes::Wanted()) {
		std::printf("[dynres] Demon's Souls: KYTY_DYN_RES_COARSE=1 needs KYTY_DYN_RES=1 too; off\n");
		return;
	}
	g_written = DemonsSoulsRenderSize::TrinityWritten();
	if (!DemonsSoulsSuperResolution::Active() || g_written.pair == 0 || g_written.size.height == 0) {
		std::printf("[dynres] Demon's Souls: the size control needs the PS5 Pro path (KYTY_UPSCALER) with its 4K output "
		            "and a render height other than its 1512 (KYTY_RENDER_HEIGHT); the size stays\n");
		return;
	}
	if (program->mapped_size > CaveOffset || program->base_vaddr > UINT64_MAX - CaveOffset - PageSize) return;
	const auto site = GuestCode::FindUnique(*program, GuestCode::Pattern(Setter));
	if (!site) {
		std::printf("[dynres] Demon's Souls: the video settings' setter is not of a known build (01.007.000); the size stays\n");
		return;
	}
	// The super resolution down to the least size the control applies (IsEnabled: at least the render height).
	if (!DemonsSoulsSuperResolution::SetLeastHeight(program, DemonsSoulsRenderSize::LeastRenderHeight)) {
		std::printf("[dynres] Demon's Souls: the super resolution's least height not found; the size stays\n");
		return;
	}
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
	g_applied_width  = g_written.size.width;
	g_applied_height = g_written.size.height;
	Libs::Graphics::DynRes::SetController({g_written.size.width, g_written.size.height});
	std::printf("[dynres] Demon's Souls: the render size follows the governor through the display mode's re-creation "
	            "(KYTY_DYN_RES_COARSE, eboot+0x%llx), at most %ux%u; each step re-creates the 3D's targets\n",
	            static_cast<unsigned long long>(*site - program->base_vaddr), g_written.size.width,
	            g_written.size.height);
#else
	(void)program;
#endif
}

} // namespace Loader::DemonsSoulsDynRes
