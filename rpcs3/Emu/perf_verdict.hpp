#pragma once

// What held a stretch of play back, worked out from a handful of percentages. Kept free of
// emulator headers so it can be compiled and tried on its own.

#include <algorithm>
#include <cstdint>
#include <string>

namespace diag
{
	struct window_summary
	{
		// Share of the window spent in frames that ended with time to spare
		double on_time = 0;

		// Where the RSX thread's time went in the other frames, the slow ones. What is left over is
		// its own CPU work.
		double rsx_limiter = 0;    // asleep in the frame limiter
		double rsx_gpu = 0;        // waiting for the GPU to finish something
		double rsx_display = 0;    // waiting for Android to take or hand back a screen image
		double rsx_game = 0;       // nothing to draw yet: waiting for the game's own code
		double rsx_queued = 0;     // ready to run, but no core was free

		// Threads, over the whole window
		double ppu_run = 0;        // the busiest PPU thread
		double ppu_queued = 0;     // and how long that thread waited for a core
		double spu_run = 0;        // the busiest SPU thread
		double spu_queued = 0;     // the longest any SPU thread waited for a core

		double steady_fps = 0;     // 30 or 60 when nearly every frame took just that long, else 0
		double clock_cap = 100;    // lowest clock limit seen on any cluster, % of its maximum
	};

	enum class cause : std::uint8_t
	{
		none,       // at the frame limit
		paced,      // the game itself holds a steady 30 or 60
		cores,      // not enough free CPU cores
		gpu,
		display,
		rsx,        // the RSX thread's own CPU work
		ppu,        // the game's PPU code
		spu,        // the game's SPU code
		sync,       // game threads waiting on each other, on disc, or on a timer
		mixed,

		count
	};

	inline const char* name_of(cause c)
	{
		switch (c)
		{
		case cause::none: return "at the frame limit";
		case cause::paced: return "steady, at the game's own pace";
		case cause::cores: return "too few free CPU cores";
		case cause::gpu: return "GPU";
		case cause::display: return "display hand-off";
		case cause::rsx: return "RSX thread (CPU side of graphics)";
		case cause::ppu: return "PPU thread (the game's main code)";
		case cause::spu: return "SPU threads (the game's helper code)";
		case cause::sync: return "game waiting on itself, loading or a timer";
		case cause::mixed: return "no single cause";
		default: return "?";
		}
	}

	inline double rsx_own_work(const window_summary& w)
	{
		return std::max(0.0, 100 - w.rsx_limiter - w.rsx_gpu - w.rsx_display - w.rsx_game - w.rsx_queued);
	}

	// 30 or 60 when the frames are as even as a game makes them by waiting for the screen, else 0.
	// Both times in ms. Slower steps (20, 15) are left out: a game that lands on those is late.
	inline double steady_rate(double typical, double slowest5)
	{
		for (const double fps : {60.0, 30.0})
		{
			const double frame = 1000 / fps;

			if (typical >= frame * 0.985 && typical <= frame * 1.015 && slowest5 <= frame * 1.05)
			{
				return fps;
			}
		}

		return 0;
	}

	inline cause find_cause(const window_summary& w)
	{
		// Time to spare in nearly every frame: whatever else is busy, it is keeping up.
		if (w.on_time >= 85)
		{
			return cause::none;
		}

		// Even frames at 30 or 60, with the graphics side mostly waiting to be given work: that is
		// the game's own limiter, not something falling behind.
		if (w.steady_fps > 0 && w.rsx_game >= 40 && w.ppu_run < 90)
		{
			return cause::paced;
		}

		// Thread times cover the whole window, smooth part included, so ask less of them when only a
		// part of it was slow.
		const double slow_share = (100 - w.on_time) / 100;

		// A thread that is ready but parked behind others looks slow for a reason of its own, and
		// would otherwise be blamed on whatever it was going to do.
		if (std::max({w.rsx_queued, w.ppu_queued, w.spu_queued}) >= 20 * slow_share)
		{
			return cause::cores;
		}

		const double own = rsx_own_work(w);
		const double most = std::max({w.rsx_gpu, w.rsx_display, w.rsx_game, own});

		if (most < 40)
		{
			return cause::mixed;
		}

		if (most == w.rsx_gpu)
		{
			return cause::gpu;
		}

		if (most == w.rsx_display)
		{
			return cause::display;
		}

		if (most == own)
		{
			return cause::rsx;
		}

		// The game is late. A saturated PPU thread is the likelier reason of the two: an SPU also
		// reads as busy while it spins on a reservation, so it only gets the blame alone.
		if (w.ppu_run >= 75 * slow_share)
		{
			return cause::ppu;
		}

		return w.spu_run >= 85 * slow_share ? cause::spu : cause::sync;
	}
}
