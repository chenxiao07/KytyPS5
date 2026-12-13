#include "local/dyn-res-governor.h"

#include <cstdio>
#include <cstdlib>

namespace {
using namespace Libs::Graphics::DynRes;

void Check(bool pass, const char* text) {
	if (!pass) {
		std::fprintf(stderr, "dyn-res governor: %s\n", text);
		std::abort();
	}
}

constexpr Size   Base {1920, 1080}, Output {3840, 2160};
constexpr double Target = 60.0, Budget = 1000.0 / Target;

// 1.5 s windows of 60 fps frames, the GPU `busy` ms per frame (bound: frames come at its pace when over the budget);
// the level index after each.
struct Run {
	Governor g;
	double   now = 0;
	void     Start() { g.Frame(now); }
	size_t   Window(double busy) {
		  const double frame = busy > Budget ? busy : Budget;
		  uint32_t     frames = 0;
		  for (;;) {
			  now += frame;
			  frames++;
			  if (g.Frame(now)) break;
		  }
		  g.Close(now, busy * frames, frames, Target);
		  return g.Index();
	}
	size_t Windows(int n, double busy) {
		for (int i = 0; i < n; i++)
			Window(busy);
		return g.Index();
	}
};
} // namespace

int main() {
	Governor::Config config;
	{
		// Two effect stages, then the scene's 87.5% and 75% (floor 0.75).
		Run r;
		r.g.Build(config, Base, Output, 0, 2);
		const auto& l = r.g.Levels();
		Check(l.size() == 5, "ladder: 3 effect levels and 2 scene steps");
		Check(l[0].scene == 1.0f && l[0].effect == 0 && l[1].effect == 1 && l[2].scene == 1.0f && l[2].effect == 2,
		      "effect stages first, at the full scene size");
		Check(l[3].scene == 0.875f && l[3].effect == 2 && l[4].scene == 0.75f && l[4].effect == 2,
		      "scene steps keep the effects at their lowest");
		Check(r.g.SizeAt(4) == Size {1440, 808}, "75% of 1920x1080 in multiples of 8");

		// GPU-bound: the first window is skipped (start), then two bound windows per step down.
		r.Start();
		r.Window(20.0);
		Check(r.Windows(2, 20.0) == 1, "effects lowered first");
		r.Window(20.0); // (the window after a change is skipped)
		Check(r.Windows(2, 20.0) == 2, "effects lowered again");
		r.Window(20.0);
		Check(r.Windows(2, 20.0) == 3, "then the scene");
		r.Window(20.0);
		Check(r.Windows(2, 20.0) == 4, "the scene to the floor");
		r.Window(20.0);
		Check(r.Windows(4, 20.0) == 4, "never below the floor");

		// Headroom: the scene recovers first, the effects last.
		r.Window(8.0);
		Check(r.Windows(3, 8.0) == 3 && r.g.Current().scene == 0.875f && r.g.Current().effect == 2,
		      "the scene recovers first");
		r.Window(8.0);
		Check(r.Windows(3, 8.0) == 2 && r.g.Current().scene == 1.0f && r.g.Current().effect == 2,
		      "the scene at full size before the effects");
		r.Window(8.0);
		Check(r.Windows(3, 8.0) == 1, "then the effects");
		r.Window(8.0);
		Check(r.Windows(3, 8.0) == 0, "the effects as configured last");
	}
	{
		// 11.6 ms: under 70% of the budget, but no headroom for the scene's step (11.6 * (1/0.875)^2 > 0.9 * 16.7) while
		// an effect stage has it (its estimate: the effects ~15% of the GPU's time).
		Run a;
		a.g.Build(config, Base, Output, 0, 1);
		a.Start();
		a.Window(20.0);
		a.Windows(2, 20.0);
		a.Window(20.0);
		Check(a.Windows(2, 20.0) == 2, "down to the scene's step");
		Check(a.Windows(8, 11.6) == 2, "11.6 ms: no room for the scene");
		Run b;
		b.g.Build(config, Base, Output, 0, 1);
		b.Start();
		b.Window(20.0);
		Check(b.Windows(2, 20.0) == 1, "down to the effect stage");
		b.Window(11.6);
		Check(b.Windows(3, 11.6) == 0, "11.6 ms: room for the effects");
	}
	{
		// A step down soon after a step up (it did not hold): twice the headroom windows before the next.
		Run r;
		r.g.Build(config, Base, Output, 0, 0);
		r.Start();
		r.Window(20.0);
		r.Windows(2, 20.0);
		Check(r.g.UpNeed() == 3, "a first step down keeps KYTY_DYN_RES_UP");
		r.Window(8.0);
		r.Windows(3, 8.0);
		Check(r.g.Index() == 0, "back up");
		r.Window(20.0);
		r.Windows(2, 20.0);
		Check(r.g.Index() == 1 && r.g.UpNeed() == 6, "down again within 15 s: twice the windows");
	}
	{
		// KYTY_DYN_RES_FX=0 (no stages): the scene steps only, as before.
		Governor g;
		g.Build(config, Base, Output, 0, 0);
		Check(g.Levels().size() == 3 && g.Levels()[1].scene == 0.875f && g.Levels()[1].effect == 0,
		      "no effect stages: scene steps only");
		// A lower floor, DLSS's range (no step under 720 lines) and the 33% share of the output.
		config.floor = 0.25;
		g.Build(config, Base, Output, 900, 0);
		Check(g.Levels().back().scene == 0.875f, "DLSS's range bounds the steps");
		g.Build(config, Base, Output, 0, 0);
		Check(g.Levels().back().scene == 0.75f, "at least a 33% share of the output (1080 of 2160 lines: 0.66)");
		// A render size at the output: effect stages only.
		g.Build(config, Output, Output, 0, 2);
		Check(g.Levels().size() == 3 && g.Levels().back().scene == 1.0f, "native size: the effect stages only");
	}
	{
		// The effect stages arrive after the governor stepped the scene: the level keeps the scene's size.
		Run r;
		r.g.Build(Governor::Config {}, Base, Output, 0, 0);
		r.Start();
		r.Window(20.0);
		r.Windows(2, 20.0);
		Check(r.g.Current().scene == 0.875f, "a scene step without effect stages");
		r.g.Build(Governor::Config {}, Base, Output, 0, 2);
		Check(r.g.Current().scene == 0.875f && r.g.Current().effect == 2, "the scene's size kept, effects lowest");
	}
	std::puts("dyn-res governor: ok");
	return 0;
}
