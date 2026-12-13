// Dynamic resolution (dyn-res.h): the GPU's time from the scheduler's timestamps, the governor (dyn-res-governor.h)
// ticked at each super resolution dispatch, and the sizes and effect stage it asks for.
#include "dyn-res.h"

#include "live-trace.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace Libs::Graphics::DynRes {
namespace {

int EnvInt(const char* name, int fallback) {
	const char* value = std::getenv(name);
	return value != nullptr && *value != 0 ? std::atoi(value) : fallback;
}

double EnvDouble(const char* name, double fallback) {
	const char* value = std::getenv(name);
	return value != nullptr && *value != 0 ? std::atof(value) : fallback;
}

std::atomic<uint32_t> g_base_width {0}, g_base_height {0};
std::atomic<uint32_t> g_target_width {0}, g_target_height {0};
std::atomic<uint32_t> g_least_width {0}, g_least_height {0};
std::atomic<uint32_t> g_range_height {0};
std::atomic<bool>     g_controlled {false};
std::atomic<int>      g_refresh {0};
constexpr uint32_t    MaxEffects = 4;
std::atomic<uint32_t> g_effects {1};
std::atomic<uint32_t> g_effect_percent[MaxEffects] {100, 100, 100, 100};
std::atomic<uint32_t> g_effect_stage {0};

// GPU busy time (the union of the command buffers' spans) and spans since the window began: Kyty.TickMon thread.
std::atomic<uint64_t> g_busy_ns {0}, g_spans {0};
uint64_t              g_span_end = 0; // (TickMon only)

void OnSpan(uint64_t begin_ns, uint64_t end_ns) {
	AddGpuSpan(begin_ns, end_ns);
}

using Clock = std::chrono::steady_clock;

// Render thread only.
struct State {
	bool              init = false, off = false;
	Governor          governor;
	Size              base {}, output {};
	uint32_t          range_height = 0, effects = 1;
	bool              reported_no_timing = false;
	Clock::time_point start {};
};
State g_state;

// (At start-up, so the timestamps flow before the first frame.)
[[maybe_unused]] const int g_mode_at_start = Mode();

void Publish(Size size, std::atomic<uint32_t>& width, std::atomic<uint32_t>& height) {
	width.store(size.width, std::memory_order_relaxed);
	height.store(size.height, std::memory_order_relaxed);
}

std::string LevelText(const Governor& g, size_t i) {
	const auto& level = g.Levels()[i];
	const auto  size  = g.SizeAt(i);
	char        text[48];
	std::snprintf(text, sizeof(text), "%ux%u", size.width, size.height);
	std::string out = text;
	if (level.effect != 0) {
		std::snprintf(text, sizeof(text), "/fx%u", g_effect_percent[level.effect].load(std::memory_order_relaxed));
		out += text;
	}
	return out;
}

void Build(State& s) {
	Governor::Config config;
	config.floor = EnvDouble("KYTY_DYN_RES_FLOOR", 0.75);
	config.up    = EnvInt("KYTY_DYN_RES_UP", 3);
	config.over  = Mode() == 2;
	s.governor.Build(config, s.base, s.output, s.range_height, s.effects - 1);
	const auto& g = s.governor;
	Publish(g.SizeAt(g.Index()), g_target_width, g_target_height);
	Publish(g.SizeAt(g.Levels().size() - 1), g_least_width, g_least_height);
	g_effect_stage.store(g.Current().effect, std::memory_order_relaxed);
	if (g.Levels().size() < 2) {
		std::printf("[dynres] off: no level under the %ux%u render size (output %ux%u, floor %.2f, at least 33%%%s) and "
		            "no effect stage\n",
		            s.base.width, s.base.height, s.output.width, s.output.height, config.floor,
		            s.range_height != 0 ? ", DLSS's mode range" : "");
	} else {
		std::string text;
		for (size_t i = 0; i < g.Levels().size(); i++)
			text += (i != 0 ? " / " : "") + LevelText(g, i);
		const bool controlled = Controlled();
		std::printf("[dynres] %s: levels %s (output %ux%u, floor %.2f; /fxN: effects at N%% of the scene's "
		            "resolution)%s\n",
		            controlled ? "on" : "advisory", text.c_str(), s.output.width, s.output.height, config.floor,
		            controlled ? ""
		            : s.effects > 1
		                ? "; the effect stages apply, the scene's steps are only logged (Demon's Souls: KYTY_DYN_RES_COARSE=1)"
		                : "; nothing applies the size (Demon's Souls: KYTY_DYN_RES_COARSE=1), only logged");
	}
	std::fflush(stdout);
}

double TargetFps(uint32_t presented) {
	double target = EnvDouble("KYTY_DYN_RES_FPS", 60.0);
	if (!(target > 1.0)) target = 60.0;
	if (const int hz = g_refresh.load(std::memory_order_relaxed); hz > 20) {
		const double t = static_cast<double>(hz) / std::max<uint32_t>(presented, 1u);
		if (t < target) target = t;
	}
	static const double cap = [] {
		const double v = EnvDouble("KYTY_DYN_RES_MAX_FPS", 72.0);
		return v >= 0.0 ? v : 72.0;
	}();
	if (cap > 1.0 && target > cap) target = cap;
	return target;
}

} // namespace

int Mode() {
	static const int mode = [] {
		const int v = EnvInt("KYTY_DYN_RES", 0);
		if (v != 0) {
			LiveTrace::g_gpu_span = OnSpan;
			LiveTrace::g_gpu_time.store(true, std::memory_order_relaxed);
		}
		return v == 2 ? 2 : v != 0 ? 1 : 0;
	}();
	return mode;
}

bool EffectsWanted() {
	static const bool wanted = Wanted() && EnvInt("KYTY_DYN_RES_FX", 1) != 0;
	return wanted;
}

void SetEffects(const uint32_t* percents, uint32_t count) {
	count = std::clamp(count, 1u, MaxEffects);
	for (uint32_t i = 0; i < count; i++)
		g_effect_percent[i].store(percents[i], std::memory_order_relaxed);
	g_effects.store(count, std::memory_order_release);
}

uint32_t EffectStage() {
	return g_effect_stage.load(std::memory_order_relaxed);
}

void SetController(Size base) {
	Publish(base, g_base_width, g_base_height);
	Publish(base, g_target_width, g_target_height);
	g_controlled.store(true, std::memory_order_relaxed);
}

bool Controlled() {
	return g_controlled.load(std::memory_order_relaxed);
}

Size Base() {
	return {g_base_width.load(std::memory_order_relaxed), g_base_height.load(std::memory_order_relaxed)};
}

Size Target() {
	return {g_target_width.load(std::memory_order_relaxed), g_target_height.load(std::memory_order_relaxed)};
}

Size Least() {
	return {g_least_width.load(std::memory_order_relaxed), g_least_height.load(std::memory_order_relaxed)};
}

void NoteUpscalerRange(uint32_t /*least_width*/, uint32_t least_height) {
	g_range_height.store(least_height, std::memory_order_relaxed);
}

void NoteRefresh(int hz) {
	g_refresh.store(hz, std::memory_order_relaxed);
}

void AddGpuSpan(uint64_t begin_ns, uint64_t end_ns) {
	if (end_ns <= begin_ns) return;
	// (Spans overlap where the queue runs buffers back to back: only the time past the last span's end counts.)
	const uint64_t from = std::max(begin_ns, g_span_end);
	if (end_ns > from) g_busy_ns.fetch_add(end_ns - from, std::memory_order_relaxed);
	g_span_end = std::max(g_span_end, end_ns);
	g_spans.fetch_add(1, std::memory_order_relaxed);
}

void OnFrame(Size render, Size output, bool upscaler, uint32_t presented) {
	if (!Wanted() || !upscaler || output.height == 0 || render.height == 0) return;
	auto&      s   = g_state;
	const auto now = Clock::now();
	if (s.off) return;
	if (!s.init) {
		s.init   = true;
		s.start  = now;
		s.base   = Controlled() ? Base() : render;
		s.output = output;
		if (s.base.height >= output.height) {
			std::printf("[dynres] off: the %ux%u render size is not below the %ux%u output\n", s.base.width,
			            s.base.height, output.width, output.height);
			std::fflush(stdout);
			s.off = true;
			return;
		}
		s.effects = EffectsWanted() ? g_effects.load(std::memory_order_acquire) : 1;
		s.range_height = g_range_height.load(std::memory_order_relaxed);
		Build(s);
		g_busy_ns.store(0, std::memory_order_relaxed);
		g_spans.store(0, std::memory_order_relaxed);
	}
	// (DLSS's mode range, known once its options were set; the game's effect stages, once its settings were read.)
	const auto range   = g_range_height.load(std::memory_order_relaxed);
	const auto effects = EffectsWanted() ? g_effects.load(std::memory_order_acquire) : 1u;
	if (range != s.range_height || effects != s.effects) {
		s.range_height = range;
		s.effects      = effects;
		Build(s);
	}
	auto&        g      = s.governor;
	const double now_ms = std::chrono::duration<double, std::milli>(now - s.start).count();
	if (!g.Frame(now_ms)) return;
	const uint64_t spans = g_spans.exchange(0, std::memory_order_relaxed);
	const double   busy  = static_cast<double>(g_busy_ns.exchange(0, std::memory_order_relaxed)) / 1e6;
	if (spans == 0 && !s.reported_no_timing) {
		s.reported_no_timing = true;
		std::printf("[dynres] no GPU timestamps arrive (the deferred submission is off?): nothing changes\n");
		std::fflush(stdout);
	}
	const size_t from = g.Index();
	const auto   next = g.Close(now_ms, busy, spans, TargetFps(presented));
	if (!next) return;
	const auto& a = g.Levels()[from];
	const auto& b = g.Levels()[*next];
	if (a.effect != b.effect)
		std::printf("[dynres] effects %u%% -> %u%% of the scene's resolution (gpu %.1f ms/f, budget %.1f ms, %.1f fps)\n",
		            g_effect_percent[a.effect].load(std::memory_order_relaxed),
		            g_effect_percent[b.effect].load(std::memory_order_relaxed), g.Busy(), g.Budget(), g.Fps());
	if (a.scene != b.scene) {
		const auto sa = g.SizeAt(from), sb = g.SizeAt(*next);
		std::printf("[dynres] render %.1f%% -> %.1f%% of output (%ux%u -> %ux%u; gpu %.1f ms/f, budget %.1f ms, %.1f "
		            "fps)%s\n",
		            100.0 * sa.height / s.output.height, 100.0 * sb.height / s.output.height, sa.width, sa.height,
		            sb.width, sb.height, g.Busy(), g.Budget(), g.Fps(), Controlled() ? "" : " (advisory)");
	}
	std::fflush(stdout);
	g_effect_stage.store(b.effect, std::memory_order_relaxed);
	Publish(g.SizeAt(*next), g_target_width, g_target_height);
}

} // namespace Libs::Graphics::DynRes
