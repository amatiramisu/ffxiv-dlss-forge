#pragma once

#include <cstdint>

namespace forge::nr
{
	struct shader_params
	{
		uint32_t rect[4];
		uint32_t guides[4];
		uint32_t sizes[4];
		uint32_t motion_size[4];
		float encoding[4];
		float motion_map[4];
		uint32_t modes[4];
		float compare[2];
		float motion_offset[2];
		float mask_env[4];
		float mask_near[4];
		float mask_far[4];
		float mask_depth[4];
		uint32_t guide_max[4];

		void set_guide_limits(uint32_t dw, uint32_t dh, uint32_t mw, uint32_t mh)
		{
			guide_max[0] = dw ? dw - 1 : 0;
			guide_max[1] = dh ? dh - 1 : 0;
			guide_max[2] = mw ? mw - 1 : 0;
			guide_max[3] = mh ? mh - 1 : 0;
		}
	};
	static_assert(sizeof(shader_params) == 208);
}
