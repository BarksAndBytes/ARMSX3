#pragma once

#include "util/types.hpp"
#include "vkutils/shared.h"

#include <string>
#include <vector>

// Keeps a game playable when the phone's own shader compiler crashes on one of its shaders.
//
// Mali's compiler can take the whole process down inside vkCreateGraphicsPipelines instead of
// returning an error (LittleBigPlanet on a Mali-G720 with driver 49.1.0, at the same place every
// time). Nothing in this process can catch that safely, since the driver may hold locks. So each
// compile is noted in a small mapped file first, the fault handler marks the one that crashed, and
// the next start treats that pair of shaders differently: compiled alone, without optimization and
// without the pipeline cache after one crash, and not at all after two, which skips its draws.
//
// Android only; elsewhere this does nothing.
namespace vk::pipeline_guard
{
	enum class mode
	{
		normal,
		careful,
		skip,
	};

	// Called with each shader the moment its module exists
	void add_shader(VkShaderModule module, const std::vector<u32>& spirv, const std::string& source);

	// Held around the driver call that creates a pipeline
	class compile_scope
	{
		mode m_mode = mode::normal;
		[[maybe_unused]] int m_slot = -1;

	public:
		// Null for a compute pipeline, which is not tracked but still keeps clear of a careful one.
		// [can_skip]: the caller copes with not getting a pipeline.
		compile_scope(const VkGraphicsPipelineCreateInfo* info, bool can_skip);
		~compile_scope();

		compile_scope(const compile_scope&) = delete;
		compile_scope& operator=(const compile_scope&) = delete;

		mode get_mode() const { return m_mode; }
	};
}
