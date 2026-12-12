// Dynamic resolution's governor (dyn-res.h) without the emulator around it, so tests can drive it with their own clock
// and GPU times: after the Resistance ports' dynres_tick (ps3recomp libs/video/rsx_fsr.inc) and Resistance 3's
// r3_dynres_tick (its effects-first stages, VKPresent.cpp). ~1.5 s windows of GPU busy time per frame against the
// frame-rate target's budget step a ladder of levels: first the effect stages at the full scene size (the effects'
// own resolution lowered, KYTY_DYN_RES_FX), then the scene's steps with the effects kept at their lowest; going up the
// scene recovers first and the effects last.
#ifndef EMULATOR_SRC_LOCAL_DYN_RES_GOVERNOR_H_
#define EMULATOR_SRC_LOCAL_DYN_RES_GOVERNOR_H_

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <vector>

namespace Libs::Graphics::DynRes {

struct Size {
	uint32_t width  = 0;
	uint32_t height = 0;
	[[nodiscard]] bool operator==(const Size&) const = default;
};

// A share of `base`, both sides multiples of 8 (the base itself at 1).
[[nodiscard]] inline Size Scaled(Size base, float share) {
	if (share >= 0.999f) return base;
	const auto round8 = [](double v) {
		return std::max<uint32_t>(8u, static_cast<uint32_t>(std::lround(v / 8.0)) * 8u);
	};
	return {round8(base.width * static_cast<double>(share)), round8(base.height * static_cast<double>(share))};
}

class Governor {
public:
	struct Config {
		double   floor      = 0.75; // KYTY_DYN_RES_FLOOR (0.25-0.95)
		int      up         = 3;    // KYTY_DYN_RES_UP (1-32)
		bool     over       = false; // KYTY_DYN_RES=2: the GPU over 105% of the budget counts as bound
	};
	struct Level {
		float    scene  = 1.0f; // share of the base size
		uint32_t effect = 0;    // effect stage (0: the effects as configured)
	};

	// The ladder for a base size below `output`: `effect_stages` effect levels at the full scene size first, then the
	// scene's steps (1/8 apart, at least the floor and a 33% share of the output, at least `least_height` lines when
	// nonzero: DLSS's mode range) with the effects at their lowest. The level kept where it still is one.
	void Build(const Config& config, Size base, Size output, uint32_t least_height, uint32_t effect_stages) {
		m_config = config;
		m_config.floor = config.floor >= 0.25 && config.floor <= 0.95 ? config.floor : 0.75;
		m_config.up    = std::clamp(config.up, 1, 32);
		m_up_need      = m_config.up;
		m_base         = base;
		const Level current = m_levels.empty() ? Level {} : m_levels[m_index];
		m_levels.clear();
		for (uint32_t i = 0; i <= effect_stages; i++)
			m_levels.push_back({1.0f, i});
		const double share = output.height != 0 ? static_cast<double>(base.height) / output.height : 1.0;
		static constexpr float Steps[] {0.875f, 0.75f, 0.625f, 0.5f, 0.375f, 0.25f};
		if (share < 0.999) {
			for (const float step: Steps) {
				if (step < m_config.floor - 1e-4 || share * step < 0.33 - 1e-4) continue;
				if (least_height != 0 && Scaled(base, step).height < least_height) continue;
				m_levels.push_back({step, effect_stages});
			}
		}
		m_index = 0;
		for (size_t i = 0; i < m_levels.size(); i++)
			if (m_levels[i].scene >= current.scene - 1e-4f &&
			    (m_levels[i].scene < 0.999f || m_levels[i].effect <= current.effect))
				m_index = i;
	}

	// Each frame (`now_ms`: a steady clock): true when a window is over, Close's turn.
	bool Frame(double now_ms) {
		if (!m_started) {
			m_started = true;
			m_t0 = m_prev = m_last_change = now_ms;
			m_last_up = -1e12; // (no step up yet: a step down does not make the next one up wait longer)
			return false;
		}
		if (now_ms - m_prev > 250.0) m_skip = true; // (loading, menus without the 3D)
		m_prev = now_ms;
		m_frames++;
		return now_ms - m_t0 >= 1500.0;
	}

	// A window's close: the GPU's busy time in it, the timestamp spans that came, the frame-rate target (the game's, at
	// most the refresh rate and KYTY_DYN_RES_MAX_FPS). The new level's index when the governor steps.
	std::optional<size_t> Close(double now_ms, double busy_ms_total, uint64_t spans, double target) {
		const uint32_t frames = m_frames;
		const double   elapsed = now_ms - m_t0;
		m_frames = 0;
		m_t0     = now_ms;
		m_busy = frames != 0 ? busy_ms_total / frames : 0.0;
		m_budget = 1000.0 / target;
		m_fps    = elapsed > 0.0 ? 1000.0 * frames / elapsed : 0.0;
		if (m_skip || frames < 10 || spans < frames / 2u || m_levels.size() < 2) {
			m_skip = false;
			m_down = m_upv = 0;
			return std::nullopt;
		}
		if (m_up_need > m_config.up && now_ms - m_last_change > 60000.0) m_up_need = m_config.up;
		const double wall  = elapsed / frames;
		const bool   bound = (m_busy >= 0.85 * wall || (m_config.over && m_busy > 1.05 * m_budget)) &&
		                   m_busy > 0.9 * m_budget && m_fps < 0.95 * target;
		bool headroom = false;
		if (m_index > 0) {
			// (An effect stage: the effects taken as ~15% of the GPU's time; a scene step: the scene as all of it.)
			const auto&  from = m_levels[m_index];
			const auto&  to   = m_levels[m_index - 1];
			const double r    = to.scene == from.scene ? std::sqrt(1.15) : static_cast<double>(to.scene) / from.scene;
			headroom          = m_busy < 0.7 * m_budget && m_busy * r * r < 0.9 * m_budget;
		}
		m_down = bound ? m_down + 1 : 0;
		m_upv  = headroom ? m_upv + 1 : 0;
		size_t next = m_index;
		if (m_down >= 2 && m_index + 1 < m_levels.size()) {
			next = m_index + 1;
			if (now_ms - m_last_up < 15000.0) m_up_need = std::min(m_up_need * 2, 32); // (the last step up did not hold)
		} else if (m_upv >= m_up_need && m_index > 0) {
			next      = m_index - 1;
			m_last_up = now_ms;
		}
		if (next == m_index) return std::nullopt;
		m_index       = next;
		m_down = m_upv = 0;
		m_last_change = now_ms;
		m_skip        = true;
		return next;
	}

	[[nodiscard]] const std::vector<Level>& Levels() const { return m_levels; }
	[[nodiscard]] size_t                    Index() const { return m_index; }
	[[nodiscard]] const Level&              Current() const { return m_levels[m_index]; }
	[[nodiscard]] Size                      SizeAt(size_t index) const { return Scaled(m_base, m_levels[index].scene); }
	[[nodiscard]] int                       UpNeed() const { return m_up_need; }
	[[nodiscard]] double                    Busy() const { return m_busy; }
	[[nodiscard]] double                    Budget() const { return m_budget; }
	[[nodiscard]] double                    Fps() const { return m_fps; }

private:
	Config             m_config {};
	Size               m_base {};
	std::vector<Level> m_levels {{}};
	size_t             m_index   = 0;
	bool               m_started = false, m_skip = true;
	int                m_down = 0, m_upv = 0, m_up_need = 3;
	uint32_t           m_frames = 0;
	double             m_t0 = 0, m_prev = 0, m_last_change = 0, m_last_up = 0;
	double             m_busy = 0, m_budget = 0, m_fps = 0;
};

} // namespace Libs::Graphics::DynRes

#endif // EMULATOR_SRC_LOCAL_DYN_RES_GOVERNOR_H_
