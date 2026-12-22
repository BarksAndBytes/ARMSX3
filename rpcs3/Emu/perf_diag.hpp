#pragma once

#include "util/types.hpp"
#include "Emu/RSX/rsx_profiler.h"

#include <atomic>
#include <string_view>

/**
 * The performance problem log: ARMSX3-performance.txt in the log folder.
 *
 * Every 10 seconds of play it says how the frame rate was and what held it back, and it names the
 * likely cause of each long frame. It is meant to be read by a person, and to be left on: a few
 * clock reads per frame here, and one pass over /proc every 10 seconds on the Performance Sensor
 * thread. The RSX, SPU and GPU profilers are the next step once this has said where to look.
 *
 * Miscellaneous > Performance Problem Log turns it off.
 */
namespace diag
{
	enum class wait : u8
	{
		limiter,
		gpu,
		display,
		compile, // the RSX thread building a pipeline itself instead of handing it to a worker

		count
	};

	extern std::atomic<bool> g_enabled;

	// The RSX thread, once it has finished a frame. Not a thread local: see rsx_profiler.h.
	extern std::atomic<const void*> g_rsx_thread;

	// RSX thread only: inside a wait already being counted
	extern bool g_waiting;

	u64 now_us();
	void add_wait(wait kind, u64 us);

	// Charges the enclosing block to `kind`, or to the wait around it if there is one. Does nothing on
	// any thread but the RSX thread.
	class rsx_wait
	{
		u64 m_start = 0;
		wait m_kind;

	public:
		explicit rsx_wait(wait kind)
			: m_kind(kind)
		{
			if (g_enabled.load(std::memory_order_relaxed) &&
				g_rsx_thread.load(std::memory_order_relaxed) == rsx::prof::current_thread_token() &&
				!g_waiting)
			{
				g_waiting = true;
				m_start = now_us();
			}
		}

		~rsx_wait()
		{
			if (m_start)
			{
				add_wait(m_kind, now_us() - m_start);
				g_waiting = false;
			}
		}

		rsx_wait(const rsx_wait&) = delete;
		rsx_wait& operator=(const rsx_wait&) = delete;
	};

	// RSX thread, once per frame. idle_us is rsx::thread's running idle counter.
	void note_frame(u64 idle_us);

	// Any thread: something was compiled during play.
	void note_pipeline();
	void note_spu_program();

	// The GPU and driver in use, for the log's header.
	void set_gpu(std::string_view description);

	// Performance Sensor thread: every half second, and once when the game stops.
	void update();
	void finish();
}
