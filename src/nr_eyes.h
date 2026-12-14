#pragma once

#include <cstdint>
#include <cstring>

namespace forge::nr
{
	enum class eye_layout : uint8_t { none, target0_alpha, target1_red };

	// Match the material write in shader code, independent of the rest of the
	// shader (including Iris Lab's custom albedo, refraction and glow).
	inline eye_layout iris_shader(const void *code, size_t size)
	{
		const auto *bytes = static_cast<const uint8_t *>(code);
		if (size < 32 || std::memcmp(bytes, "DXBC", 4) != 0)
			return eye_layout::none;
		auto word = [bytes](size_t pos) {
			uint32_t n;
			std::memcpy(&n, bytes + pos, sizeof(n));
			return n;
		};
		const size_t count = word(28);
		if (count > (size - 32) / 4) return eye_layout::none;
		for (size_t i = 0; i < count; ++i)
		{
			const size_t start = word(32 + 4 * i);
			if (start > size - 8 || (std::memcmp(bytes + start, "SHEX", 4) && std::memcmp(bytes + start, "SHDR", 4)))
				continue;
			const size_t end = start + 8 + word(start + 4);
			if (end > size) continue;
			for (size_t p = start + 16; p + 20 <= end; p += 4)
			{
				if (word(p + 16) != 0x3e3cbcbd) continue; // 47 / 255
				// mov o0.w, l(47/255) or mov o1.xw, l(47/255,0,0,0)
				if (word(p) == 0x05000036 && word(p + 4) == 0x00102082 && word(p + 8) == 0 && word(p + 12) == 0x4001)
					return eye_layout::target0_alpha;
				if (p + 32 <= end && word(p) == 0x08000036 && word(p + 4) == 0x00102092 && word(p + 8) == 1 && word(p + 12) == 0x4002)
					return eye_layout::target1_red;
			}
		}
		return eye_layout::none;
	}
}
