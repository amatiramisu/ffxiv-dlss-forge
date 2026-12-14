#pragma once

#include "nr_config.h"
#include "vk_interop.h"

// Live neural weight-steering sliders for DLSS 5 (Preset A: WEIGHTS_HT, Preset B: WEIGHTS_CC_SMALL_FP8).
// Loads embedded DLR1 low-rank factor tables, verifies the installed nvngx_dlssnr.dll weight blobs by SHA-256,
// tracks CG2RWeightHeap Vulkan buffers through the wrapped NGX proc lookups, and uploads patched FP8 E4M3 spans
// on the evaluation command buffer whenever any slider changes.
namespace forge::nr::sliders
{
	// Attaches to the DXVK Vulkan device before NGX Vulkan init and returns wrapped proc lookups to pass to NGX.
	void attach_vulkan(VkInstance instance, VkDevice dev,
		const VkPhysicalDeviceMemoryProperties &mem_props,
		PFN_vkGetInstanceProcAddr real_gipa, PFN_vkGetDeviceProcAddr real_gdpa);
	PFN_vkGetInstanceProcAddr wrapped_gipa();
	PFN_vkGetDeviceProcAddr wrapped_gdpa();

	// Record pending weight copies before the first evaluation. True when the
	// weights changed on this frame, including after asynchronous preparation.
	bool apply(VkCommandBuffer cmd, const neural_sliders &s);
}
