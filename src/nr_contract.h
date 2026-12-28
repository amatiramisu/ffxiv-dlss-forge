#pragma once

#include "nr_config.h"
#include <array>
#include <cstdint>

namespace forge::nr
{
	// SR scales motion to pixels on its declared motion grid. Jitter remains in render pixels.
	inline float motion_to_uv(float scale, unsigned int extent)
	{
		return extent != 0 && std::isfinite(scale) ? scale / static_cast<float>(extent) : 0.0f;
	}

	// Raster positions include jitter. Resolved positions use the stable image grid.
	inline float motion_jitter_offset(stage position, bool motion_jittered, float current, float previous)
	{
		const int target = position == stage::before_upscaling ? 1 : 0;
		return static_cast<float>(target - (motion_jittered ? 1 : 0)) * (previous - current);
	}

	// On equal grids the lookup is floor(((i + 0.5) / size + offset) * size).
	// Leave eight FP32 epsilons for the divide, add and multiply, in UV units.
	// Near a pixel boundary use the original shader calculation on the snapshot.
	inline bool identity_guide_axis(unsigned int size, float offset)
	{
		return size && size <= 16384 && (std::fabs(offset) + 8.0f * 0x1p-23f) * static_cast<float>(size) < 0.5f;
	}

	// The Present copy and the packer must agree on every readable texel.
	// Clip the physical footprint without changing the guide's logical grid.
	constexpr std::array<unsigned int, 4> guide_footprint(unsigned int x, unsigned int y,
		unsigned int w, unsigned int h, unsigned int texture_w, unsigned int texture_h)
	{
		if (x >= texture_w || y >= texture_h || !w || !h) return {};
		return { x, y, w < texture_w - x ? w : texture_w - x, h < texture_h - y ? h : texture_h - y };
	}

	struct history_key
	{
		uintptr_t source = 0, context = 0;
		std::array<unsigned int, 4> image = {}, depth = {}, motion = {};
		std::array<unsigned int, 2> render = {};
		std::array<float, 2> motion_scale = {};
		std::array<float, 12> mask_values = {};
		unsigned int format = 0, mask_blend = 0;
		uint64_t mask_revision = 0;
		stage position = stage::after_upscaling;
		float white = 1.0f;
		bool hdr = false, temporal = false, motion_low_res = true, motion_jittered = false, mask = false, estimate = false;

		bool operator==(const history_key &) const = default;
	};

	inline unsigned int history_reset(bool game_reset, bool valid, uint64_t present, uint64_t previous_present,
		const history_key &current, const history_key &previous)
	{
		return (game_reset ? 1u : 0u) | (!valid ? 2u : 0u) |
			(valid && present != previous_present && present != previous_present + 1 ? 4u : 0u) |
			(valid && current != previous ? 8u : 0u);
	}

	// An upstream output change resets its consumers. The DLL handles each feature's own controls.
	inline bool output_changed(const tuning &a, const tuning &b)
	{
		const auto changed = [](float x, float y) { return std::fabs(x - y) > 1e-5f; };
		return a.preset != b.preset || a.style != b.style || a.auto_mask != b.auto_mask ||
			changed(a.intensity, b.intensity) || changed(a.structure, b.structure) ||
			changed(a.tone, b.tone) || changed(a.skin, b.skin);
	}
}
