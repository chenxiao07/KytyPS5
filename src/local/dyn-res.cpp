// Dynamic resolution's governor (dyn-res.h), after the Resistance ports' dynres_tick (ps3recomp
// libs/video/rsx_fsr.inc): ~1.5 s windows of GPU busy time per frame against the frame-rate target's budget.
#include "dyn-res.h"

#include "live-trace.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <vector>

namespace Libs::Graphics::DynRes {
namespace {

using Clock = std::chrono::steady_clock;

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
std::atomic<uint32_t> g_range_width {0}, g_range_height {0};
std::atomic<bool>     g_controlled {false};
std::atomic<int>      g_refresh {0};

// GPU busy time (the union of the command buffers' spans) and spans since the window began: Kyty.TickMon thread.
std::atomic<uint64_t> g_busy_ns {0}, g_spans {0};
uint64_t              g_span_end = 0; // (TickMon only)

void OnSpan(uint64_t begin_ns, uint64_t end_ns) {
	AddGpuSpan(begin_ns, end_ns);
}

// Render thread only.
struct Governor {
	bool               init = false;
	std::vector<float> levels;
	size_t             index = 0;
	bool               skip = true;
	int                down = 0, up = 0, up_need = 3, up_default = 3;
	uint32_t           frames = 0;
	Size               base {}, output {};
	uint32_t           range_height = 0;
	Clock::time_point  t0 {}, prev {}, last_change {}, last_up {};
	bool               reported_no_timing = false;
};
Governor g_gov;

// (At start-up, so the timestamps flow before the first frame.)
[[maybe_unused]] const int g_mode_at_start = Mode();

Size Scaled(Size base, float level) {
	if (level >= 0.999f) return base;
	const auto round8 = [](double v) { return std::max<uint32_t>(8u, static_cast<uint32_t>(std::lround(v / 8.0)) * 8u); };
	return {round8(base.width * static_cast<double>(level)), round8(base.height * static_cast<double>(level))};
}

void Publish(Size size, std::atomic<uint32_t>& width, std::atomic<uint32_t>& height) {
	width.store(size.width, std::memory_order_relaxed);
	height.store(size.height, std::memory_order_relaxed);
}

void Build(Governor& g) {
	g.levels.clear();
	const double floor_value = [] {
		const double v = EnvDouble("KYTY_DYN_RES_FLOOR", 0.75);
		return v >= 0.25 && v <= 0.95 ? v : 0.75;
	}();
	g.up_default = std::clamp(EnvInt("KYTY_DYN_RES_UP", 3), 1, 32);
	g.up_need    = g.up_default;
	const double share = g.output.height != 0 ? static_cast<double>(g.base.height) / g.output.height : 1.0;
	static constexpr float Steps[] {1.0f, 0.875f, 0.75f, 0.625f, 0.5f, 0.375f, 0.25f};
	for (size_t i = 0; i < std::size(Steps); i++) {
		const float step = Steps[i];
		if (step < floor_value - 1e-4) continue;
		if (i != 0 && (share >= 0.999 || share * step < 0.33 - 1e-4)) continue;
		if (i != 0 && g.range_height != 0 && Scaled(g.base, step).height < g.range_height) continue;
		g.levels.push_back(step);
	}
	g.index = std::min(g.index, g.levels.size() - 1);
	char text[160] {};
	int  k = 0;
	for (size_t i = 0; i < g.levels.size() && k < static_cast<int>(sizeof(text)) - 24; i++) {
		const auto size = Scaled(g.base, g.levels[i]);
		k += std::snprintf(text + k, sizeof(text) - k, "%s%ux%u", i != 0 ? " / " : "", size.width, size.height);
	}
	const bool controlled = g_controlled.load(std::memory_order_relaxed);
	if (g.levels.size() < 2)
		std::printf("[dynres] off: no level under the %ux%u render size (%.1f%% of the %ux%u output, floor %.2f, at "
		            "least 33%%%s)\n",
		            g.base.width, g.base.height, share * 100.0, g.output.width, g.output.height, floor_value,
		            g.range_height != 0 ? ", DLSS's mode range" : "");
	else
		std::printf("[dynres] %s: levels %s (output %ux%u, floor %.2f)%s\n", controlled ? "on" : "advisory", text,
		            g.output.width, g.output.height, floor_value,
		            controlled ? "" : "; nothing applies the size (Demon's Souls: KYTY_DYN_RES_COARSE=1), only logged");
	std::fflush(stdout);
	Publish(Scaled(g.base, g.levels[g.index]), g_target_width, g_target_height);
	Publish(Scaled(g.base, g.levels.back()), g_least_width, g_least_height);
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

void NoteUpscalerRange(uint32_t least_width, uint32_t least_height) {
	g_range_width.store(least_width, std::memory_order_relaxed);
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
	auto&      g   = g_gov;
	const auto now = Clock::now();
	if (!g.init) {
		g.init   = true;
		g.base   = Controlled() ? Base() : render;
		g.output = output;
		if (g.base.height >= output.height) {
			std::printf("[dynres] off: the %ux%u render size is not below the %ux%u output\n", g.base.width,
			            g.base.height, output.width, output.height);
			std::fflush(stdout);
			g.levels.clear();
			return;
		}
		Build(g);
		g.t0 = g.prev = g.last_change = g.last_up = now;
		g_busy_ns.store(0, std::memory_order_relaxed);
		g_spans.store(0, std::memory_order_relaxed);
	}
	if (g.levels.size() < 2 && g.base.height >= g.output.height) return;
	// (DLSS's mode range, known once its options were set for the least size: the levels under it dropped.)
	if (const auto range = g_range_height.load(std::memory_order_relaxed); range != g.range_height) {
		g.range_height = range;
		Build(g);
	}
	if (g.levels.size() < 2) return;
	const double gap = std::chrono::duration<double, std::milli>(now - g.prev).count();
	g.prev           = now;
	if (gap > 250.0) g.skip = true; // (loading, menus without the 3D)
	g.frames++;
	const double elapsed = std::chrono::duration<double, std::milli>(now - g.t0).count();
	if (elapsed < 1500.0) return;
	const uint32_t frames = g.frames;
	const uint64_t spans  = g_spans.exchange(0, std::memory_order_relaxed);
	const double   busy   = static_cast<double>(g_busy_ns.exchange(0, std::memory_order_relaxed)) / 1e6 / frames;
	g.frames              = 0;
	g.t0                  = now;
	if (spans == 0 && !g.reported_no_timing) {
		g.reported_no_timing = true;
		std::printf("[dynres] no GPU timestamps arrive (the deferred submission is off?): the size stays\n");
		std::fflush(stdout);
	}
	if (g.skip || frames < 10 || spans < frames / 2u) {
		g.skip = false;
		g.down = g.up = 0;
		return;
	}
	if (g.up_need > g.up_default && now - g.last_change > std::chrono::seconds(60)) g.up_need = g.up_default;
	const double target   = TargetFps(presented);
	const double budget   = 1000.0 / target, wall = elapsed / frames, fps = 1000.0 / wall;
	const bool   over     = Mode() == 2 && busy > 1.05 * budget;
	const bool   bound    = (busy >= 0.85 * wall || over) && busy > 0.9 * budget && fps < 0.95 * target;
	bool         headroom = false;
	if (g.index > 0) {
		// (The scene taken as all of the GPU's time: the upscaler's share at the output size is not told apart.)
		const double r = static_cast<double>(g.levels[g.index - 1]) / g.levels[g.index];
		headroom       = busy < 0.7 * budget && busy * r * r < 0.9 * budget;
	}
	g.down      = bound ? g.down + 1 : 0;
	g.up        = headroom ? g.up + 1 : 0;
	size_t next = g.index;
	if (g.down >= 2 && g.index + 1 < g.levels.size()) {
		next = g.index + 1;
		if (now - g.last_up < std::chrono::seconds(15)) g.up_need = std::min(g.up_need * 2, 32); // (the last step up did not hold)
	} else if (g.up >= g.up_need && g.index > 0) {
		next      = g.index - 1;
		g.last_up = now;
	}
	if (next == g.index) return;
	const auto   from = Scaled(g.base, g.levels[g.index]), to = Scaled(g.base, g.levels[next]);
	const double a = static_cast<double>(from.height) / g.output.height * 100.0;
	const double b = static_cast<double>(to.height) / g.output.height * 100.0;
	std::printf("[dynres] render %.1f%% -> %.1f%% of output (%ux%u -> %ux%u; gpu %.1f ms/f, scene %.1f, budget %.1f ms, "
	            "%.1f fps)%s\n",
	            a, b, from.width, from.height, to.width, to.height, busy, busy, budget, fps,
	            Controlled() ? "" : " (advisory)");
	std::fflush(stdout);
	g.index       = next;
	g.down = g.up = 0;
	g.last_change = now;
	g.skip        = true;
	Publish(to, g_target_width, g_target_height);
}

} // namespace Libs::Graphics::DynRes
