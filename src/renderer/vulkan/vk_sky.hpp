#pragma once

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#include "types.hpp"

namespace vk {

	// draws the visible sky (environment cubemap, or procedural sky + stars + clouds) onto every
	// scene_hdr pixel lighting left at depth 1. bakes the cloud noise texture at init.
	bool init_sky();
	void shutdown_sky();

	void execute_sky_pass(VkCommandBuffer cmd);

}
