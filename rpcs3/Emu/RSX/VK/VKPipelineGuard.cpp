#include "stdafx.h"
#include "VKPipelineGuard.h"

#ifdef __ANDROID__
#include "Utilities/File.h"
#include "Utilities/StrUtil.h"
#include "Utilities/mutex.h"
#include "vkutils/device.h"

#include <atomic>
#include <map>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

// Thread.cpp: called in the signal handler for a fault that is not the emulator's own
extern std::atomic<void (*)()> g_foreign_fault_hook;
#endif

namespace vk::pipeline_guard
{
#ifdef __ANDROID__
	namespace
	{
		// A pipeline is a vertex shader, a fragment shader and the vertex shader's constants
		struct pipeline_id
		{
			u64 vs = 0;
			u64 fs = 0;
			u64 constants = 0;

			auto operator<=>(const pipeline_id&) const = default;
		};

		// One compile in progress. In a mapped file, so it outlives the process.
		struct slot
		{
			std::atomic<u32> tid; // 0: free
			std::atomic<u32> crashed;
			std::atomic<u64> vs;
			std::atomic<u64> fs;
			std::atomic<u64> constants;
		};

		static_assert(std::atomic<u64>::is_always_lock_free && sizeof(slot) == 32);

		constexpr usz slot_count = 64;
		constexpr usz file_size = slot_count * sizeof(slot);

		slot* s_slots = nullptr;

		// A careful compile runs with no other compile beside it
		shared_mutex s_compile_mutex;

		shared_mutex s_shaders_mutex;
		std::unordered_map<VkShaderModule, u64> s_shaders;

		// Not written after init()
		std::map<pipeline_id, u32> s_crashes;
		std::unordered_set<u64> s_bad_shaders;

		u64 hash_words(const void* data, usz bytes)
		{
			u64 hash = 0xcbf29ce484222325ull;
			u32 word = 0;

			for (usz i = 0; i + sizeof(word) <= bytes; i += sizeof(word))
			{
				std::memcpy(&word, static_cast<const u8*>(data) + i, sizeof(word));
				hash = (hash ^ word) * 0x100000001b3ull;
			}

			return hash;
		}

		// In the signal handler: nothing here may lock or allocate
		void on_foreign_fault()
		{
			const u32 self = static_cast<u32>(::gettid());

			for (usz i = 0; i < slot_count; i++)
			{
				if (s_slots[i].tid.load(std::memory_order_relaxed) == self)
				{
					s_slots[i].crashed.store(1, std::memory_order_relaxed);
				}
			}
		}

		void init()
		{
			static std::once_flag s_once;

			std::call_once(s_once, []
			{
				const std::string list_path = fs::get_cache_dir() + "ARMSX3-bad-pipelines.txt";
				const std::string slots_path = fs::get_cache_dir() + "ARMSX3-pipelines-in-progress.bin";

				// A driver update may have fixed it, so only this driver's crashes count
				std::string driver = g_render_device ? g_render_device->gpu().get_name() + " " + g_render_device->gpu().get_driver_version() : "unknown";
				std::replace_if(driver.begin(), driver.end(), [](char c) { return c == ' ' || c == '\n'; }, '_');

				if (fs::file list{list_path})
				{
					std::istringstream lines(list.to_string());
					std::string line;

					while (std::getline(lines, line))
					{
						std::istringstream words(line);
						std::string line_driver;
						pipeline_id id;

						if (words >> line_driver >> std::hex >> id.vs >> id.fs >> id.constants && line_driver == driver)
						{
							s_crashes[id]++;
						}
					}
				}

				const int fd = ::open(slots_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);

				if (fd >= 0)
				{
					void* const map = ::ftruncate(fd, file_size) == 0
						? ::mmap(nullptr, file_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;

					if (map != MAP_FAILED)
					{
						s_slots = static_cast<slot*>(map);
					}

					::close(fd);
				}

				if (!s_slots)
				{
					rsx_log.error("Pipeline guard: could not map %s", slots_path);
				}

				std::string added;

				for (usz i = 0; s_slots && i < slot_count; i++)
				{
					slot& s = s_slots[i];

					if (s.tid && s.crashed)
					{
						const pipeline_id id{s.vs, s.fs, s.constants};
						const u32 count = ++s_crashes[id];
						fmt::append(added, "%s %016x %016x %016x\n", driver, id.vs, id.fs, id.constants);
						rsx_log.error("The graphics driver crashed last time while compiling pipeline %016x+%016x. It will be %s.",
							id.vs, id.fs, count > 1 ? "left out: what it draws will be missing" : "compiled without optimization");
					}

					s.tid = 0;
					s.crashed = 0;
				}

				if (!added.empty())
				{
					if (fs::file list{list_path, fs::write + fs::create + fs::append})
					{
						list.write(added);
					}
				}

				for (const auto& [id, count] : s_crashes)
				{
					s_bad_shaders.insert(id.vs);
					s_bad_shaders.insert(id.fs);
				}

				if (s_slots)
				{
					g_foreign_fault_hook = &on_foreign_fault;
				}
			});
		}
	}
#endif

	void add_shader([[maybe_unused]] VkShaderModule module, [[maybe_unused]] const std::vector<u32>& spirv, [[maybe_unused]] const std::string& source)
	{
#ifdef __ANDROID__
		if (!module)
		{
			return;
		}

		init();

		const u64 hash = hash_words(spirv.data(), spirv.size() * sizeof(u32));

		{
			// A destroyed module's handle can come back for another shader, which replaces it here
			std::lock_guard lock(s_shaders_mutex);
			s_shaders[module] = hash;
		}

		// Kept for finding out what the compiler trips over
		if (s_bad_shaders.contains(hash))
		{
			const std::string path = fmt::format("%sARMSX3-bad-shader-%016x.txt", fs::get_cache_dir(), hash);

			if (!fs::is_file(path))
			{
				if (fs::file out{path, fs::rewrite})
				{
					out.write(source);
				}
			}
		}
#endif
	}

	compile_scope::compile_scope([[maybe_unused]] const VkGraphicsPipelineCreateInfo* info, [[maybe_unused]] bool can_skip)
	{
#ifdef __ANDROID__
		init();

		pipeline_id id;

		if (info)
		{
			reader_lock lock(s_shaders_mutex);

			for (u32 i = 0; i < info->stageCount; i++)
			{
				const VkPipelineShaderStageCreateInfo& stage = info->pStages[i];
				const auto found = s_shaders.find(stage.module);
				const u64 hash = found != s_shaders.end() ? found->second : 0;

				if (stage.stage == VK_SHADER_STAGE_VERTEX_BIT)
				{
					id.vs = hash;

					if (stage.pSpecializationInfo)
					{
						id.constants = hash_words(stage.pSpecializationInfo->pData, stage.pSpecializationInfo->dataSize);
					}
				}
				else if (stage.stage == VK_SHADER_STAGE_FRAGMENT_BIT)
				{
					id.fs = hash;
				}
			}
		}

		const bool known = id.vs && id.fs;

		if (known)
		{
			if (const auto found = s_crashes.find(id); found != s_crashes.end())
			{
				m_mode = found->second > 1 && can_skip ? mode::skip : mode::careful;
			}
		}

		if (m_mode == mode::skip)
		{
			return;
		}

		if (m_mode == mode::careful)
		{
			s_compile_mutex.lock();
		}
		else
		{
			s_compile_mutex.lock_shared();
		}

		if (!known || !s_slots)
		{
			return;
		}

		const u32 self = static_cast<u32>(::gettid());

		for (usz i = 0; i < slot_count; i++)
		{
			u32 free = 0;

			if (s_slots[i].tid.compare_exchange_strong(free, self))
			{
				s_slots[i].vs = id.vs;
				s_slots[i].fs = id.fs;
				s_slots[i].constants = id.constants;
				m_slot = static_cast<int>(i);
				break;
			}
		}
#endif
	}

	compile_scope::~compile_scope()
	{
#ifdef __ANDROID__
		if (m_mode == mode::skip)
		{
			return;
		}

		if (m_slot >= 0)
		{
			s_slots[m_slot].tid = 0;
		}

		if (m_mode == mode::careful)
		{
			s_compile_mutex.unlock();
		}
		else
		{
			s_compile_mutex.unlock_shared();
		}
#endif
	}
}
