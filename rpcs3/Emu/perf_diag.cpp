#include "stdafx.h"
#include "perf_diag.hpp"
#include "perf_verdict.hpp"

#include "Emu/System.h"
#include "Emu/system_config.h"
#include "Emu/Cell/timers.hpp"
#include "Emu/RSX/Overlays/overlay_perf_metrics.h"
#include "Utilities/mutex.h"
#include "util/sysinfo.hpp"

#include <algorithm>
#include <array>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

#ifdef __linux__
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#endif

LOG_CHANNEL(perf_log, "PERF");

// lv2.cpp: has the next tick of its watch thread log every PPU and SPU thread's context
extern atomic_t<bool> g_ppu_thread_dump_requested;

namespace rsx::prof
{
	// rsx_profiler.cpp. Declared here because the SPU cache key covers rsx_profiler.h.
	std::string describe_guest_threads();
}

namespace diag
{
	std::atomic<bool> g_enabled{false};
	std::atomic<const void*> g_rsx_thread{nullptr};
	bool g_waiting = false;

	namespace
	{
		constexpr u64 window_us = 10'000'000;
		constexpr u64 frozen_us = 10'000'000;      // no new picture for this long is a freeze
		constexpr u64 frozen_again_us = 15'000'000; // looked at once more, to tell stuck from slow
		constexpr u32 max_freezes = 4;              // reported per game start
		constexpr u64 max_file_size = 4 << 20;
		constexpr usz wait_count = static_cast<usz>(wait::count);

		// One frame, or the sum of many
		struct frame_costs
		{
			u64 total = 0;
			std::array<u64, wait_count> waits{};
			u64 game = 0; // FIFO empty and semaphore waits, the limiter's own share removed
			u32 pipelines = 0;
			u32 spu_programs = 0;

			u64 of(wait kind) const
			{
				return waits[static_cast<usz>(kind)];
			}

			void add(const frame_costs& other)
			{
				total += other.total;
				game += other.game;
				pipelines += other.pipelines;
				spu_programs += other.spu_programs;

				for (usz i = 0; i < wait_count; i++)
				{
					waits[i] += other.waits[i];
				}
			}
		};

		// Filled by the RSX thread, emptied by the Performance Sensor thread
		struct frame_window
		{
			std::vector<u32> times;
			frame_costs sum;
			frame_costs slow; // of the frames that had no time to spare
			frame_costs worst;
			u32 long_frames = 0;
		};

		shared_mutex s_mutex;
		frame_window s_window;
		std::string s_gpu;

		// RSX thread only
		std::array<u64, wait_count> s_waits{};
		u64 s_last_frame = 0;
		u64 s_last_idle = 0;
		u64 s_last_pause = 0;

		atomic_t<u64> s_drawn_at{0}; // when the last frame ended
		atomic_t<u32> s_pipelines{0};
		atomic_t<u32> s_spu_programs{0};

		// Performance Sensor thread only
		struct thread_times
		{
			std::string name;
			u64 run = 0;
			u64 queued = 0;
		};

		struct cluster_clock
		{
			u32 cores = 0;
			u64 sum = 0;
			u32 samples = 0;
			u64 cap = umax;
		};

		struct session
		{
			std::string title;
			std::map<u32, thread_times> threads;
			std::map<u64, cluster_clock, std::greater<>> clocks; // by maximum clock, in kHz
			std::array<u32, static_cast<usz>(cause::count)> causes{};
			u64 started = 0;
			u64 window_start = 0;
			u64 frames = 0;
			u64 frame_time = 0;
			u32 long_frames = 0;
			u64 running_since = 0; // start of play, or the end of the last pause
			u64 frozen_since = 0;
			u32 freeze_reports = 0; // of the current freeze
			u32 freezes = 0;
			bool file_failed = false;
		};

		session s_session;

		double percent(u64 part, u64 whole)
		{
			return whole ? std::min(100.0, part * 100.0 / whole) : 0.0;
		}

		void write(const std::string& text)
		{
			if (s_session.file_failed)
			{
				return;
			}

			// A plain stream: fs::file::write stops the emulator when the disk is full
			static const std::string path = fs::get_log_dir() + "ARMSX3-performance.txt";
			std::ofstream out;

			{
				std::ifstream old(path, std::ios::binary | std::ios::ate);
				const bool too_big = old.is_open() && static_cast<u64>(old.tellg()) > max_file_size;
				old.close();
				out.open(path, too_big ? std::ios::trunc : std::ios::app);
			}

			if (!(out << text << std::flush))
			{
				s_session.file_failed = true;
				perf_log.error("Performance problem log: could not write %s", path);
			}
		}

#ifdef __linux__
		bool read_text(const char* path, char* buf, usz size)
		{
			const int fd = ::open(path, O_RDONLY | O_CLOEXEC);

			if (fd < 0)
			{
				return false;
			}

			const auto got = ::read(fd, buf, size - 1);
			::close(fd);
			buf[got > 0 ? got : 0] = 0;
			return got > 0;
		}

		u64 read_number(const char* format, u32 core)
		{
			char path[96];
			char buf[32];
			std::snprintf(path, sizeof(path), format, core);
			return read_text(path, buf, sizeof(buf)) ? std::strtoull(buf, nullptr, 10) : 0;
		}
#endif

		void sample_clocks()
		{
#ifdef __linux__
			static const std::vector<u64> s_max = []
			{
				std::vector<u64> out(utils::get_thread_count());

				for (u32 core = 0; core < out.size(); core++)
				{
					out[core] = read_number("/sys/devices/system/cpu/cpu%u/cpufreq/cpuinfo_max_freq", core);
				}

				return out;
			}();

			std::map<u64, u32> cores;

			for (u32 core = 0; core < s_max.size(); core++)
			{
				if (!s_max[core])
				{
					continue;
				}

				auto& cluster = s_session.clocks[s_max[core]];
				cluster.cores = ++cores[s_max[core]];

				if (const u64 clock = read_number("/sys/devices/system/cpu/cpu%u/cpufreq/scaling_cur_freq", core))
				{
					cluster.sum += clock;
					cluster.samples++;
				}

				if (const u64 cap = read_number("/sys/devices/system/cpu/cpu%u/cpufreq/scaling_max_freq", core))
				{
					cluster.cap = std::min(cluster.cap, cap);
				}
			}
#endif
		}

		// CPU time each thread has used and spent waiting for a core since the last call, busiest first
		std::vector<thread_times> sample_threads()
		{
			std::vector<thread_times> out;
#ifdef __linux__
			DIR* const dir = ::opendir("/proc/self/task");

			if (!dir)
			{
				return out;
			}

			std::map<u32, thread_times> seen;

			while (const dirent* entry = ::readdir(dir))
			{
				const u32 tid = static_cast<u32>(std::strtoul(entry->d_name, nullptr, 10));

				if (!tid)
				{
					continue;
				}

				char path[64];
				char buf[96];
				unsigned long long run = 0;
				unsigned long long queued = 0;
				std::snprintf(path, sizeof(path), "/proc/self/task/%u/schedstat", tid);

				if (!read_text(path, buf, sizeof(buf)) || std::sscanf(buf, "%llu %llu", &run, &queued) != 2)
				{
					continue;
				}

				auto& now = seen[tid];
				now.run = run;
				now.queued = queued;

				std::snprintf(path, sizeof(path), "/proc/self/task/%u/comm", tid);

				if (read_text(path, buf, sizeof(buf)))
				{
					now.name = buf;
					now.name.erase(now.name.find_last_not_of(" \n") + 1);
				}

				// A thread seen for the first time has no earlier reading to compare with
				if (const auto before = s_session.threads.find(tid); before != s_session.threads.end() && before->second.run <= run && before->second.queued <= queued)
				{
					out.push_back({now.name, run - before->second.run, queued - before->second.queued});
				}
			}

			::closedir(dir);
			s_session.threads = std::move(seen);
			std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.run > b.run; });
#endif
			return out;
		}

		std::string clock_time()
		{
			const std::time_t now = std::time(nullptr);
			std::tm local{};
#ifdef _WIN32
			localtime_s(&local, &now);
#else
			localtime_r(&now, &local);
#endif
			char buf[32];
			std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &local);
			return buf;
		}

		std::string temperatures()
		{
			using namespace rsx::overlays;
			std::string out;

			const auto add = [&out](const char* label, f32 value)
			{
				if (value > thermals::none)
				{
					fmt::append(out, "%s%s %.0fC", out.empty() ? "" : ", ", label, value);
				}
			};

			add("CPU", thermals::g_cpu.load());
			add("GPU", thermals::g_gpu.load());
			add("battery", thermals::g_battery.load());

			return out;
		}

		void write_header()
		{
			std::string gpu;
			{
				std::lock_guard lock(s_mutex);
				gpu = s_gpu;
			}

			write(fmt::format(
				"\n==== %s [%s], %s ====\n"
				"CPU: %s\n"
				"GPU: %s\n"
				"Resolution scale %d%%, thread scheduler: %s, multithreaded RSX: %s\n"
				"\"held back by\" is the best guess from where the time went. A long frame is one of 50 ms or more.\n\n",
				Emu.GetTitle(), Emu.GetTitleID(), clock_time(), utils::get_cpu_brand(), gpu.empty() ? "unknown" : gpu,
				g_cfg.video.resolution_scale_percent.get(), g_cfg.core.thread_scheduler.get(), g_cfg.video.multithreaded_rsx ? "on" : "off"));
		}

		// Says what every thread is doing when the picture has stopped but the game was not paused.
		// The game is not touched for this. The registers and call stacks go to ARMSX3.log, which
		// does hold the threads for a moment, so only once the first look is safely on disk.
		void check_freeze(u64 now)
		{
			const u64 drawn = s_drawn_at.load();

			if (!drawn)
			{
				return;
			}

			const u64 since = std::max(drawn, s_session.running_since);

			if (s_session.frozen_since && drawn > s_session.frozen_since)
			{
				write(fmt::format("  the picture moved again after %.1f s\n", (drawn - s_session.frozen_since) / 1e6));
				s_session.frozen_since = 0;
				s_session.freeze_reports = 0;
			}

			const u32 done = s_session.freeze_reports;

			if (now < since + (done ? frozen_again_us : frozen_us) || done >= 2)
			{
				return;
			}

			if (!done)
			{
				if (s_session.freezes >= max_freezes)
				{
					return;
				}

				s_session.freezes++;
				s_session.frozen_since = since;

				if (!s_session.started)
				{
					s_session.started = since;
					write_header();
				}
			}

			s_session.freeze_reports++;

			write(fmt::format("\n**** %s: no new picture for %.0f s%s. What every thread is doing: ****%s\n\n",
				clock_time(), (now - since) / 1e6, done ? " (second look)" : "", rsx::prof::describe_guest_threads()));

			perf_log.error("The picture has not changed for %.0f s, see ARMSX3-performance.txt", (now - since) / 1e6);

			if (done)
			{
				g_ppu_thread_dump_requested = true;
			}
		}

		void write_window(u64 now, frame_window&& frames)
		{
			const u64 elapsed_ns = (now - s_session.window_start) * 1000;
			const auto threads = sample_threads();
			const auto& sum = frames.sum;

			const auto split = [](const frame_costs& costs)
			{
				window_summary out;
				out.rsx_limiter = percent(costs.of(wait::limiter), costs.total);
				out.rsx_gpu = percent(costs.of(wait::gpu), costs.total);
				out.rsx_display = percent(costs.of(wait::display), costs.total);
				out.rsx_game = percent(costs.game, costs.total);
				return out;
			};

			window_summary w = split(frames.slow);
			w.on_time = percent(sum.total - frames.slow.total, sum.total);

			std::string busiest;
			u32 listed = 0;

			for (const auto& thread : threads)
			{
				const double run = percent(thread.run, elapsed_ns);
				const double queued = percent(thread.queued, elapsed_ns);

				if (thread.name == "rsx::thread")
				{
					w.rsx_queued = std::max(w.rsx_queued, queued);
				}
				else if (thread.name.starts_with("PPU["))
				{
					if (run > w.ppu_run)
					{
						w.ppu_run = run;
						w.ppu_queued = queued;
					}
				}
				else if (thread.name.starts_with("SPU["))
				{
					w.spu_run = std::max(w.spu_run, run);
					w.spu_queued = std::max(w.spu_queued, queued);
				}

				if (listed < 8 && (run >= 5 || queued >= 5))
				{
					fmt::append(busiest, "%s%s %.0f%%", listed++ ? ", " : "", thread.name, run);

					if (queued >= 5)
					{
						fmt::append(busiest, " (+%.0f%% waiting for a core)", queued);
					}
				}
			}

			std::string clocks;

			for (const auto& [max, cluster] : s_session.clocks)
			{
				if (cluster.samples)
				{
					fmt::append(clocks, "%s%ux %.2f GHz averaged %.2f", clocks.empty() ? "" : ", ", cluster.cores, max / 1e6, cluster.sum / 1e6 / cluster.samples);
				}

				if (cluster.cap != umax)
				{
					const double cap = percent(cluster.cap, max);
					w.clock_cap = std::min(w.clock_cap, cap);

					if (cap < 95)
					{
						fmt::append(clocks, " (limited to %.2f)", cluster.cap / 1e6);
					}
				}
			}

			s_session.clocks.clear();

			auto& times = frames.times;
			std::sort(times.begin(), times.end());
			const auto at = [&](usz pct) { return times[std::min(times.size() - 1, times.size() * pct / 100)] / 1000.0; };
			w.steady_fps = steady_rate(at(50), at(95));

			const cause why = find_cause(w);
			s_session.causes[static_cast<usz>(why)]++;
			s_session.frames += frames.times.size();
			s_session.frame_time += sum.total;
			s_session.long_frames += frames.long_frames;

			const u64 second = (now - s_session.started) / 1'000'000;

			std::string text = fmt::format("[%02u:%02u] %.1f fps, ", second / 60, second % 60, times.size() * 1e6 / sum.total);

			if (why == cause::none || why == cause::paced)
			{
				fmt::append(text, "%s\n", name_of(why));
			}
			else
			{
				fmt::append(text, "held back %.0f%% of the time by: %s\n", 100 - w.on_time, name_of(why));
			}

			window_summary all = split(sum);
			all.rsx_queued = w.rsx_queued;
			fmt::append(text, "  frame time: typical %.1f ms, slowest 5%% over %.1f, slowest 1%% over %.1f\n", at(50), at(95), at(99));
			fmt::append(text, "  RSX thread: %.0f%% own work, %.0f%% waiting for the GPU, %.0f%% for the display, %.0f%% for the game, %.0f%% for a core, %.0f%% spare\n",
				rsx_own_work(all), all.rsx_gpu, all.rsx_display, all.rsx_game, all.rsx_queued, all.rsx_limiter);

			if (!busiest.empty())
			{
				fmt::append(text, "  busiest threads: %s\n", busiest);
			}

			if (!clocks.empty())
			{
				fmt::append(text, "  CPU clocks: %s\n", clocks);
			}

			if (const auto temps = temperatures(); !temps.empty())
			{
				fmt::append(text, "  temperature: %s\n", temps);
			}

			if (w.clock_cap < 90)
			{
				fmt::append(text, "  ! the phone has lowered its CPU speed limit to %.0f%%, usually for heat or battery saving\n", w.clock_cap);
			}

			if (sum.pipelines || sum.spu_programs)
			{
				fmt::append(text, "  prepared during play: %u graphics pipelines, %u SPU programs\n", sum.pipelines, sum.spu_programs);
			}

			if (frames.long_frames)
			{
				const auto& worst = frames.worst;
				const auto ms = [](u64 us) { return us / 1000.0; };
				fmt::append(text, "  ! %u long frame(s), the worst %.0f ms: %.0f waiting for the game, %.0f for the GPU, %.0f for the display, %.0f compiling pipelines",
					frames.long_frames, ms(worst.total), ms(worst.game), ms(worst.of(wait::gpu)), ms(worst.of(wait::display)), ms(worst.of(wait::compile)));

				if (worst.pipelines || worst.spu_programs)
				{
					fmt::append(text, "; %u pipelines and %u SPU programs were prepared meanwhile", worst.pipelines, worst.spu_programs);
				}

				text += '\n';
			}

			write(text);
		}
	}

	u64 now_us()
	{
		return get_system_time();
	}

	void add_wait(wait kind, u64 us)
	{
		s_waits[static_cast<usz>(kind)] += us;
	}

	void note_frame(u64 idle_us)
	{
		if (!g_enabled.load(std::memory_order_relaxed))
		{
			s_last_frame = 0;
			return;
		}

		const u64 now = now_us();
		const u64 pause = Emu.GetPauseTime();
		const void* const self = rsx::prof::current_thread_token();

		// The first frame of a game, or the first after a pause, has no usable start
		const bool usable = s_last_frame && pause == s_last_pause && g_rsx_thread.load(std::memory_order_relaxed) == self;

		frame_costs frame;
		frame.total = now - s_last_frame;
		frame.waits = std::exchange(s_waits, {});
		frame.pipelines = s_pipelines.exchange(0);
		frame.spu_programs = s_spu_programs.exchange(0);

		// The counter starts over whenever the overlay reads the RSX load, and includes the limiter
		const u64 idle = idle_us >= s_last_idle ? idle_us - s_last_idle : idle_us;
		frame.game = idle - std::min(idle, frame.of(wait::limiter));

		s_last_frame = now;
		s_drawn_at = now;
		s_last_idle = idle_us;
		s_last_pause = pause;
		g_rsx_thread.store(self, std::memory_order_relaxed);

		if (!usable)
		{
			return;
		}

		std::lock_guard lock(s_mutex);
		s_window.times.push_back(static_cast<u32>(std::min<u64>(frame.total, u32{umax})));
		s_window.sum.add(frame);
		s_window.long_frames += frame.total >= 50'000;

		if (frame.of(wait::limiter) < frame.total / 25)
		{
			s_window.slow.add(frame);
		}

		if (frame.total > s_window.worst.total)
		{
			s_window.worst = frame;
		}
	}

	void note_pipeline()
	{
		s_pipelines++;
	}

	void note_spu_program()
	{
		s_spu_programs++;
	}

	void set_gpu(std::string_view description)
	{
		std::lock_guard lock(s_mutex);
		s_gpu = description;
	}

	void update()
	{
		const bool enabled = g_cfg.misc.performance_problem_log.get();
		const bool was_enabled = g_enabled.exchange(enabled);

		if (!enabled)
		{
			return;
		}

		const u64 now = now_us();

		if (!was_enabled || Emu.IsPaused())
		{
			// Start afresh: a window must not span a pause
			std::lock_guard lock(s_mutex);
			s_window = {};
			s_session.window_start = 0;
			s_session.running_since = 0;
			return;
		}

		if (!s_session.running_since)
		{
			s_session.running_since = now;
		}

		check_freeze(now);
		sample_clocks();

		if (!s_session.window_start)
		{
			s_session.window_start = now;
			sample_threads();
			return;
		}

		if (now - s_session.window_start < window_us)
		{
			return;
		}

		frame_window frames;
		{
			std::lock_guard lock(s_mutex);
			frames = std::exchange(s_window, {});
		}

		// Nothing is drawn while a game loads its modules
		if (!frames.times.empty() && frames.sum.total)
		{
			if (!s_session.started)
			{
				s_session.started = s_session.window_start;
				write_header();
			}

			write_window(now, std::move(frames));
		}
		else
		{
			s_session.clocks.clear();
			sample_threads();
		}

		s_session.window_start = now;
	}

	void finish()
	{
		if (s_session.started && s_session.frame_time)
		{
			std::vector<std::pair<u32, cause>> order;
			u32 windows = 0;

			for (usz i = 0; i < s_session.causes.size(); i++)
			{
				if (const u32 count = s_session.causes[i])
				{
					order.emplace_back(count, static_cast<cause>(i));
					windows += count;
				}
			}

			std::sort(order.begin(), order.end(), std::greater<>());

			std::string text = fmt::format("\n---- Summary: %.1f fps on average, %u long frame(s) ----\n", s_session.frames * 1e6 / s_session.frame_time, s_session.long_frames);

			for (const auto& [count, why] : order)
			{
				fmt::append(text, "  %3u%% of the log's entries: %s\n", count * 100 / windows, name_of(why));
			}

			write(text);
		}

		g_enabled = false;
		g_rsx_thread = nullptr;
		s_drawn_at = 0;
		s_session = {};

		std::lock_guard lock(s_mutex);
		s_window = {};
	}
}
