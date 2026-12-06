#include "loader/demonsSoulsPostProcessing.h"

#include "graphics/host_gpu/hostMemory.h"
#include "graphics/host_gpu/renderer/demonsSouls.h"
#include "loader/elf.h"
#include "loader/runtimeLinker.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string_view>

namespace Loader::DemonsSoulsPostProcessing {
namespace {

// Demon's Souls 01.007.000 ConVars, identified and checked by name as in Monumental.
// The renderer reads the backing render-settings field, while the console reads the object.
constexpr uint64_t StorageOffset = 0x60;
constexpr uint64_t ValueOffset = 0x68;
constexpr uint64_t DataStart = 0x26dc000;
constexpr uint64_t DataEnd = 0x33717c1;

enum Effect { Bloom, Vignette, FilmGrain, MotionBlur, DepthOfField, NoTemporalAA, LensDistortion, EffectCount };

struct EffectSwitch {
	const char* name;
	bool opt_in = false; // An unset opt-in switch applies the override that disables the effect.
};

constexpr std::array<EffectSwitch, EffectCount> EffectSwitches {{
	{"KYTY_NO_BLOOM"}, {"KYTY_NO_VIGNETTE"}, {"KYTY_NO_FILM_GRAIN"}, {"KYTY_NO_MOTION_BLUR"}, {"KYTY_NO_DEPTH_OF_FIELD"},
	{"KYTY_NO_TEMPORAL_AA"}, {"KYTY_LENS_DISTORTION", true},
}};

struct Control {
	Effect effect;
	std::string_view name;
	uint64_t name_offset;
	uint64_t object_offset;
	uint64_t storage_offset;
	uint32_t value;
	bool word; // Float bit patterns and integer ConVars both use 32 bits.
};

constexpr std::array Controls {
	Control {Bloom, "r_bloomEnable", 0x24ebf06, 0x2f0ba58, 0x2f14590, 0, false},
	Control {Vignette, "r_vignetteScale", 0x23fe798, 0x2f0c518, 0x2f145c0, 0, true},
	Control {Vignette, "r_vignetteOverrideEnable", 0x23c6d08, 0x2f0c228, 0x2f145b4, 1, false},
	Control {FilmGrain, "filmGrain_enable", 0x23f522d, 0x2f12f38, 0x2f14768, 0, false},
	Control {FilmGrain, "filmGrain_amount", 0x24797b9, 0x2f13308, 0x2f14770, 0, true},
	Control {FilmGrain, "filmGrain_enableOverride", 0x24a9417, 0x2f13028, 0x2f1476c, 1, false},
	Control {MotionBlur, "r_motionBlurEnable", 0x2407bb6, 0x2f0cfe8, 0x2f145c8, 0, false},
	Control {MotionBlur, "r_motionBlurAmount", 0x2451804, 0x2f0d0d8, 0x2f145cc, 0, true},
	Control {DepthOfField, "r_dofEnable", 0x23e281a, 0x2f0c718, 0x2f14748, 0, false},
	Control {DepthOfField, "r_dofNearAmount", 0x2423fb6, 0x2f0c9e8, 0x2f14758, 0, true},
	Control {DepthOfField, "r_dofFarAmount", 0x241a954, 0x2f0cce8, 0x2f14764, 0, true},
	Control {DepthOfField, "r_dofOverrideEnable", 0x2440f19, 0x2f0c8f8, 0x2f1474c, 1, false},
	Control {NoTemporalAA, "r_aaMethod", 0x246708e, 0x2f0d5d8, 0x2f145e0, 0, true},
	Control {NoTemporalAA, "r_aaEnableTemporalProjectMatrixJitter", 0x2467099, 0x2f0d7d8, 0x2f145e8, 0, false},
	Control {NoTemporalAA, "r_aaForceJitterIndex", 0x23cfd87, 0x2f0d9b8, 0x2f145ec, 0xffffffffu, true},
	Control {NoTemporalAA, "r_aaSharpenStrengthStatic", 0x2470bde, 0x2f0dab8, 0x2f145f0, 0, true},
	Control {NoTemporalAA, "r_aaSharpenStrengthMotion", 0x2423ffe, 0x2f0dbb8, 0x2f145f4, 0, true},
	Control {NoTemporalAA, "r_aaHistorySharpeningStrength", 0x2424018, 0x2f0e0b8, 0x2f14608, 0, true},
	// Full-screen wave pass (shaders/_ps5/distortion). Particle distortion is a separate pass.
	Control {LensDistortion, "distortion_enable", 0x248c48e, 0x2f17790, 0x2f1484c, 0, false},
};

std::atomic<bool> active {false};
std::mutex mutex;
uint64_t base = 0;
std::array<bool, EffectCount> enabled {};
std::array<bool, Controls.size()> reported {};

bool Requested(const char* name) {
	const auto* value = std::getenv(name);
	return value != nullptr && std::strcmp(value, "1") == 0;
}

bool ValidLayout(const Program& program) {
	if (program.mapped_size < DataEnd || !program.elf || !program.elf->GetEhdr() || !program.elf->GetPhdr())
		return false;
	const auto* headers = program.elf->GetPhdr();
	for (size_t i = 0; i < program.elf->GetEhdr()->e_phnum; ++i) {
		const auto& header = headers[i];
		if (header.p_type == PT_LOAD && (header.p_flags & PF_W) != 0 &&
		    header.p_vaddr == DataStart && header.p_memsz == DataEnd - DataStart)
			return true;
	}
	return false;
}

bool MatchesName(uint64_t image, const Control& control) {
	const auto address = image + control.name_offset;
	return Libs::Graphics::HostMemoryRangeIsReadable(address, control.name.size() + 1) &&
	       std::memcmp(reinterpret_cast<const void*>(address), control.name.data(), control.name.size() + 1) == 0;
}

template <typename T>
void SetValue(uint64_t address, T value) {
	auto& field = *reinterpret_cast<volatile T*>(address);
	if (field != value) field = value;
}

} // namespace

void Install(const Program* program) {
	std::array<bool, EffectCount> wanted {};
	for (size_t i = 0; i < wanted.size(); ++i) {
		const auto& setting = EffectSwitches[i];
		wanted[i] = Requested(setting.name) != setting.opt_in;
	}
	if (std::none_of(wanted.begin(), wanted.end(), [](bool set) { return set; }) ||
	    !program || program->file_name.filename() != "eboot.bin" ||
	    !Libs::Graphics::DemonsSouls::IsSupportedGame())
		return;
	if (!ValidLayout(*program)) {
		std::printf("Demon's Souls post-processing: unrecognized executable layout; overrides skipped\n");
		return;
	}

	std::lock_guard lock(mutex);
	base = program->base_vaddr;
	enabled = wanted;
	for (const auto& control: Controls) {
		if (enabled[control.effect] && !MatchesName(base, control)) {
			std::printf("Demon's Souls post-processing: %s was not found; %s skipped\n",
			            control.name.data(), EffectSwitches[control.effect].name);
			enabled[control.effect] = false;
		}
	}
	active.store(std::any_of(enabled.begin(), enabled.end(), [](bool set) { return set; }), std::memory_order_release);
}

void Apply() {
	if (!active.load(std::memory_order_acquire)) return;
	std::lock_guard lock(mutex);
	if (base == 0) return;

	for (size_t i = 0; i < Controls.size(); ++i) {
		const auto& control = Controls[i];
		if (!enabled[control.effect]) continue;
		const auto object = base + control.object_offset;
		const auto vtable = *reinterpret_cast<const volatile uint64_t*>(object);
		if (vtable < base || vtable >= base + DataStart) continue; // The game has yet to construct this ConVar.

		const auto storage = *reinterpret_cast<const volatile uint64_t*>(object + StorageOffset);
		// The renderer copies these fields from the render-settings block for each view.
		if (storage != base + control.storage_offset) continue;

		if (control.word) {
			SetValue(object + ValueOffset, control.value);
			SetValue(storage, control.value);
		} else {
			const auto value = static_cast<uint8_t>(control.value);
			SetValue(object + ValueOffset, value);
			SetValue(storage, value);
		}
		if (!reported[i]) {
			std::printf("Demon's Souls post-processing: %s = %u (render storage eboot+0x%llx)\n",
			            control.name.data(), control.value, static_cast<unsigned long long>(storage - base));
			reported[i] = true;
		}
	}
}

void Clear() {
	active.store(false, std::memory_order_release);
	std::lock_guard lock(mutex);
	base = 0;
	enabled = {};
	reported = {};
}

} // namespace Loader::DemonsSoulsPostProcessing
