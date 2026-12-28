#include "nr_sliders.h"
#include "nr_dll.h"
#include "log.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <vector>

extern "C"
{
	extern const uint8_t forge_nr_sliders_a_data[];
	extern const uint8_t forge_nr_sliders_a_end[];
	extern const uint8_t forge_nr_sliders_b_data[];
	extern const uint8_t forge_nr_sliders_b_end[];
}

namespace forge::nr::sliders
{
	namespace
	{
		constexpr uint32_t dlr1_magic = 0x31524C44u; // "DLR1"
		constexpr uint32_t dlr1_version = 1u;
		constexpr uint32_t max_blocks = 8u;
		// nr_bridge keeps ring = 3 frames in flight and calls apply once per frame;
		// at most 2 presets * 3 frames = 6 slots can be live on the GPU simultaneously.
		constexpr uint32_t staging_slots = 8u;

		// ---- Self-contained SHA-256 (FIPS 180-4) ----
		struct sha256_ctx
		{
			uint32_t h[8] = {
				0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
				0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
			};
			uint64_t total = 0;
			uint8_t buf[64] = {};
			size_t used = 0;
		};

		inline uint32_t rotr32(uint32_t x, unsigned int n) { return (x >> n) | (x << (32u - n)); }

		void sha256_compress(sha256_ctx &ctx, const uint8_t block[64])
		{
			static constexpr uint32_t k[64] = {
				0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
				0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
				0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
				0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
				0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
				0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
				0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
				0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
			};
			uint32_t w[64];
			for (int i = 0; i < 16; ++i)
			{
				w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
					(static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
					(static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
					static_cast<uint32_t>(block[i * 4 + 3]);
			}
			for (int i = 16; i < 64; ++i)
			{
				const uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
				const uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
				w[i] = w[i - 16] + s0 + w[i - 7] + s1;
			}
			uint32_t a = ctx.h[0], b = ctx.h[1], c = ctx.h[2], d = ctx.h[3];
			uint32_t e = ctx.h[4], f = ctx.h[5], g = ctx.h[6], h = ctx.h[7];
			for (int i = 0; i < 64; ++i)
			{
				const uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
				const uint32_t ch = (e & f) ^ ((~e) & g);
				const uint32_t temp1 = h + S1 + ch + k[i] + w[i];
				const uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
				const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
				const uint32_t temp2 = S0 + maj;
				h = g; g = f; f = e; e = d + temp1;
				d = c; c = b; b = a; a = temp1 + temp2;
			}
			ctx.h[0] += a; ctx.h[1] += b; ctx.h[2] += c; ctx.h[3] += d;
			ctx.h[4] += e; ctx.h[5] += f; ctx.h[6] += g; ctx.h[7] += h;
		}

		void sha256_update(sha256_ctx &ctx, const uint8_t *data, size_t len)
		{
			ctx.total += len;
			if (ctx.used > 0)
			{
				const size_t take = (std::min)(len, 64 - ctx.used);
				std::memcpy(ctx.buf + ctx.used, data, take);
				ctx.used += take;
				data += take;
				len -= take;
				if (ctx.used == 64)
				{
					sha256_compress(ctx, ctx.buf);
					ctx.used = 0;
				}
			}
			while (len >= 64)
			{
				sha256_compress(ctx, data);
				data += 64;
				len -= 64;
			}
			if (len > 0)
			{
				std::memcpy(ctx.buf, data, len);
				ctx.used = len;
			}
		}

		void sha256_final(sha256_ctx &ctx, uint8_t out[32])
		{
			const uint64_t bits = ctx.total * 8;
			const uint8_t one = 0x80;
			sha256_update(ctx, &one, 1);
			uint8_t zero[64] = {};
			if (ctx.used > 56)
				sha256_update(ctx, zero, 64 - ctx.used);
			if (ctx.used < 56)
				sha256_update(ctx, zero, 56 - ctx.used);
			uint8_t len_be[8];
			for (int i = 0; i < 8; ++i)
				len_be[i] = static_cast<uint8_t>(bits >> (56 - i * 8));
			sha256_update(ctx, len_be, 8);
			for (int i = 0; i < 8; ++i)
			{
				out[i * 4 + 0] = static_cast<uint8_t>(ctx.h[i] >> 24);
				out[i * 4 + 1] = static_cast<uint8_t>(ctx.h[i] >> 16);
				out[i * 4 + 2] = static_cast<uint8_t>(ctx.h[i] >> 8);
				out[i * 4 + 3] = static_cast<uint8_t>(ctx.h[i]);
			}
		}

		// ---- FP16 decode & FP8 E4M3FN tile pack/unpack ----
		float half_to_float(uint16_t h)
		{
			const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
			const uint32_t exp = (h >> 10) & 0x1Fu;
			const uint32_t mant = h & 0x3FFu;
			if (exp == 0x1Fu)
			{
				const uint32_t bits = sign | 0x7F800000u | (mant << 13);
				float f;
				std::memcpy(&f, &bits, 4);
				return f;
			}
			if (exp == 0u)
			{
				if (mant == 0u)
				{
					float f;
					std::memcpy(&f, &sign, 4);
					return f;
				}
				const float v = static_cast<float>(mant) * 5.9604644775390625e-8f; // 2^-24
				return sign != 0 ? -v : v;
			}
			const uint32_t bits = sign | ((exp + 112u) << 23) | (mant << 13);
			float f;
			std::memcpy(&f, &bits, 4);
			return f;
		}

		struct fp8_tables
		{
			float decode[256] = {};
			uint8_t tile_col[512] = {};
			uint8_t tile_row[512] = {};
		};

		const fp8_tables &fp8()
		{
			static const fp8_tables t = [] {
				fp8_tables out;
				for (unsigned int b = 0; b < 256; ++b)
				{
					const unsigned int exp = (b >> 3) & 0xFu;
					const unsigned int mant_bits = b & 7u;
					if (exp == 15u && mant_bits == 7u)
					{
						out.decode[b] = NAN;
						continue;
					}
					const float mant = static_cast<float>(mant_bits) * 0.125f;
					float v = exp == 0 ? mant * 0.015625f : std::ldexp(1.0f + mant, static_cast<int>(exp) - 7);
					if (b >= 0x80u)
						v = -v;
					out.decode[b] = v;
				}
				for (unsigned int i = 0; i < 512; ++i)
				{
					out.tile_col[i] = static_cast<uint8_t>((i >> 6) | (i & 8u));
					out.tile_row[i] = static_cast<uint8_t>((i & 3u) | ((i >> 2) & 12u) | ((i << 2) & 16u));
				}
				return out;
			}();
			return t;
		}

		// Deterministic round-to-nearest-even into FP8 E4M3FN (independent of MXCSR rounding mode)
		inline uint8_t encode_e4m3(float f)
		{
			if (std::isnan(f))
				return 0;
			uint32_t u;
			std::memcpy(&u, &f, 4);
			const uint8_t sign = static_cast<uint8_t>((u >> 24) & 0x80u);
			const uint32_t abs_u = u & 0x7FFFFFFFu;
			float abs_f;
			std::memcpy(&abs_f, &abs_u, 4);
			if (abs_f >= 448.0f)
				return static_cast<uint8_t>(sign | 0x7Eu);
			if (abs_f == 0.0f)
				return sign;
			if (abs_f >= 0.015625f) // 2^-6
			{
				int e = static_cast<int>((abs_u >> 23) & 0xFFu) - 120;
				uint32_t m = (abs_u >> 20) & 7u;
				if ((abs_u & 0xFFFFFu) > 0x80000u || (abs_u & 0x1FFFFFu) == 0x180000u)
				{
					if (++m == 8u)
					{
						m = 0u;
						++e;
					}
				}
				return static_cast<uint8_t>(sign | (static_cast<uint32_t>(e) << 3) | m);
			}
			const float scaled = abs_f * 512.0f; // (0, 8)
			uint32_t q = static_cast<uint32_t>(scaled);
			const float frac = scaled - static_cast<float>(q);
			if (frac > 0.5f || (frac == 0.5f && (q & 1u) != 0u))
				++q;
			if (q >= 8u)
				return static_cast<uint8_t>(sign | 8u);
			return static_cast<uint8_t>(sign | static_cast<uint8_t>(q));
		}

		void unpack_fp8_slice(const uint8_t *src, uint32_t rows, uint32_t cols, float *dst)
		{
			const fp8_tables &t = fp8();
			const uint32_t row_tiles = rows >> 5;
			const uint32_t col_tiles = cols >> 4;
			const uint8_t *tile = src;
			for (uint32_t rt = 0; rt < row_tiles; ++rt)
			{
				const uint32_t r0 = rt << 5;
				for (uint32_t ct = 0; ct < col_tiles; ++ct)
				{
					const uint32_t c0 = ct << 4;
					for (uint32_t i = 0; i < 512; ++i)
						dst[(r0 + t.tile_row[i]) * cols + (c0 + t.tile_col[i])] = t.decode[tile[i]];
					tile += 512;
				}
			}
		}

		void pack_fp8_slice(const float *src, uint32_t rows, uint32_t cols, uint8_t *dst)
		{
			const fp8_tables &t = fp8();
			const uint32_t row_tiles = rows >> 5;
			const uint32_t col_tiles = cols >> 4;
			uint8_t *tile = dst;
			for (uint32_t rt = 0; rt < row_tiles; ++rt)
			{
				const uint32_t r0 = rt << 5;
				for (uint32_t ct = 0; ct < col_tiles; ++ct)
				{
					const uint32_t c0 = ct << 4;
					for (uint32_t i = 0; i < 512; ++i)
						tile[i] = encode_e4m3(src[(r0 + t.tile_row[i]) * cols + (c0 + t.tile_col[i])]);
					tile += 512;
				}
			}
		}

		// ---- DLR1 binary format ----
		struct block_entry
		{
			char name[32];
			uint32_t size;
			uint32_t block_id;
		};
		static_assert(sizeof(block_entry) == 40);

		struct slice_entry
		{
			uint32_t block_index;
			uint32_t block_offset;
			uint32_t payload_offset;
			uint32_t rows;
			uint32_t cols;
		};
		static_assert(sizeof(slice_entry) == 20);

		struct span_entry
		{
			uint32_t block_index;
			uint32_t block_offset;
			uint32_t payload_offset;
			uint32_t length;
		};
		static_assert(sizeof(span_entry) == 16);

		struct preset_data
		{
			const char *label = "";
			const char *resource = "";
			const uint8_t *raw_data = nullptr;
			size_t raw_size = 0;
			size_t factors_offset = 0;
			uint8_t sha256[32] = {};
			uint32_t payload_size = 0;
			std::vector<block_entry> blocks;
			std::vector<slice_entry> slices;
			std::vector<span_entry> spans;
			bool parsed = false;

			// Prepared lazily on a background worker once sliders leave default 100%
			bool preparing = false;
			bool verified = false;
			bool failed = false;
			ULONGLONG retry_after = 0;
			std::vector<std::vector<float>> baseline;
			std::vector<std::vector<float>> deltas[neural_slider_count];
			std::vector<float> scratch;
		};

		// Validates the full DLR1 blob and keeps only the small block/slice/span headers;
		// FP16 low-rank factors stay untouched in .rdata until sliders are moved off 100%.
		bool parse_dlr1_header(preset_data &pd, const uint8_t *data, size_t size)
		{
			const auto clear_on_fail = [&]() {
				pd.blocks.clear();
				pd.slices.clear();
				pd.spans.clear();
				pd.payload_size = 0;
				pd.raw_data = nullptr;
				pd.raw_size = 0;
				pd.factors_offset = 0;
				pd.parsed = false;
				return false;
			};
			if (size < 64)
				return clear_on_fail();
			uint32_t magic = 0, version = 0, n_sliders = 0, n_blocks = 0, n_slices = 0, n_spans = 0, payload_sz = 0;
			std::memcpy(&magic, data + 0, 4);
			std::memcpy(&version, data + 4, 4);
			std::memcpy(pd.sha256, data + 8, 32);
			std::memcpy(&n_sliders, data + 40, 4);
			std::memcpy(&n_blocks, data + 44, 4);
			std::memcpy(&n_slices, data + 48, 4);
			std::memcpy(&n_spans, data + 52, 4);
			std::memcpy(&payload_sz, data + 56, 4);
			if (magic != dlr1_magic || version != dlr1_version || n_sliders != neural_slider_count ||
				n_blocks == 0 || n_blocks > max_blocks || n_slices == 0 || payload_sz == 0)
				return clear_on_fail();

			size_t pos = 64;
			const size_t blocks_bytes = static_cast<size_t>(n_blocks) * sizeof(block_entry);
			const size_t slices_bytes = static_cast<size_t>(n_slices) * sizeof(slice_entry);
			const size_t spans_bytes = static_cast<size_t>(n_spans) * sizeof(span_entry);
			if (blocks_bytes > size - pos || slices_bytes > size - pos - blocks_bytes ||
				spans_bytes > size - pos - blocks_bytes - slices_bytes)
				return clear_on_fail();

			pd.blocks.resize(n_blocks);
			std::memcpy(pd.blocks.data(), data + pos, blocks_bytes);
			pos += blocks_bytes;
			for (const block_entry &b : pd.blocks)
				if (std::memchr(b.name, '\0', sizeof(b.name)) == nullptr || b.size == 0)
					return clear_on_fail();

			pd.slices.resize(n_slices);
			std::memcpy(pd.slices.data(), data + pos, slices_bytes);
			pos += slices_bytes;
			for (const slice_entry &sl : pd.slices)
			{
				const uint64_t elem = static_cast<uint64_t>(sl.rows) * sl.cols;
				if (sl.block_index >= n_blocks || (sl.rows & 31u) != 0 || (sl.cols & 15u) != 0 ||
					sl.payload_offset > payload_sz || elem > payload_sz - sl.payload_offset ||
					sl.block_offset > pd.blocks[sl.block_index].size || elem > pd.blocks[sl.block_index].size - sl.block_offset)
					return clear_on_fail();
			}

			pd.spans.resize(n_spans);
			std::memcpy(pd.spans.data(), data + pos, spans_bytes);
			pos += spans_bytes;
			for (const span_entry &sp : pd.spans)
			{
				if (sp.block_index >= n_blocks || sp.length == 0 ||
					sp.payload_offset > payload_sz || sp.length > payload_sz - sp.payload_offset ||
					sp.block_offset > pd.blocks[sp.block_index].size || sp.length > pd.blocks[sp.block_index].size - sp.block_offset)
					return clear_on_fail();
			}

			const size_t factors_off = pos;
			for (unsigned int s = 0; s < neural_slider_count; ++s)
			{
				for (uint32_t i = 0; i < n_slices; ++i)
				{
					if (size - pos < 4)
						return clear_on_fail();
					uint16_t rank = 0;
					std::memcpy(&rank, data + pos, 2);
					pos += 4;
					const size_t nu = static_cast<size_t>(pd.slices[i].rows) * rank;
					const size_t nv = static_cast<size_t>(pd.slices[i].cols) * rank;
					const size_t factor_bytes = (nu + nv) * 2;
					if (factor_bytes > size - pos)
						return clear_on_fail();
					pos += factor_bytes;
				}
			}
			if (pos != size)
				return clear_on_fail();

			pd.raw_data = data;
			pd.raw_size = size;
			pd.factors_offset = factors_off;
			pd.payload_size = payload_sz;
			pd.parsed = true;
			return true;
		}

		bool read_at(HANDLE file, uint64_t off, void *out, uint32_t size)
		{
			LARGE_INTEGER at;
			at.QuadPart = static_cast<LONGLONG>(off);
			if (!SetFilePointerEx(file, at, nullptr, FILE_BEGIN))
				return false;
			DWORD got = 0;
			return ReadFile(file, out, size, &got, nullptr) && got == size;
		}

		void synthesize_preset_locked(preset_data &pd, const neural_sliders &sliders, uint8_t *out)
		{
			float coeff[neural_slider_count];
			bool any = false;
			for (unsigned int s = 0; s < neural_slider_count; ++s)
			{
				const float v = std::isfinite(sliders.values[s]) ? std::clamp(sliders.values[s], 0.0f, 2.0f) : 1.0f;
				coeff[s] = 1.0f - v;
				any |= std::fabs(coeff[s]) > 1e-5f;
			}
			const size_t n_slices = pd.slices.size();
			for (size_t i = 0; i < n_slices; ++i)
			{
				const slice_entry &sl = pd.slices[i];
				const size_t elems = static_cast<size_t>(sl.rows) * sl.cols;
				float *acc = pd.scratch.data();
				std::memcpy(acc, pd.baseline[i].data(), elems * sizeof(float));
				if (any)
				{
					for (unsigned int s = 0; s < neural_slider_count; ++s)
					{
						const float k = coeff[s];
						if (std::fabs(k) <= 1e-5f)
							continue;
						const float *delta = pd.deltas[s][i].data();
						for (size_t j = 0; j < elems; ++j)
							acc[j] += delta[j] * k;
					}
				}
				pack_fp8_slice(acc, sl.rows, sl.cols, out + sl.payload_offset);
			}
		}

		// ---- Vulkan live CG2RWeightHeap tracking & ring upload ----
		struct tracked_buffer
		{
			VkBuffer buffer = VK_NULL_HANDLE;
			VkDeviceSize size = 0;
			VkDeviceAddress bda = 0;
		};

		struct cu_func_entry
		{
			VkCuFunctionNVX func = VK_NULL_HANDLE;
			uint8_t kind = 0;
		};

		struct bound_heap
		{
			VkBuffer buffer = VK_NULL_HANDLE;
			VkDeviceAddress bda = 0;
			VkDeviceSize size = 0;
			int preset = 0; // 1 = A, 2 = B
			uint32_t block_count = 0;
			uint64_t block_offsets[max_blocks] = {};
			uint64_t applied_gen = 0;
		};

		struct known_starts
		{
			struct entry { VkCuFunctionNVX func; VkDeviceAddress bda; } slots[max_passes];
			uint64_t epoch;
			unsigned count, next;

			void remember(VkCuFunctionNVX func, VkDeviceAddress bda, uint64_t current)
			{
				if (epoch != current)
				{
					epoch = current;
					count = next = 0;
				}
				if (count < max_passes) slots[count++] = { func, bda };
			}
		};

		// A separate heap can be bound for every pass, including repeated presets.
		// Out of line so emulated TLS needs just one lookup for the whole cache.
		[[gnu::noinline]] known_starts &start_cache()
		{
			static thread_local known_starts starts {};
			return starts;
		}

		struct manager
		{
			SRWLOCK lock = SRWLOCK_INIT;
			bool init_done = false;
			preset_data presets[2];

			// Desired slider state (guarded by lock; generation 0 = untouched defaults)
			neural_sliders target;
			uint64_t target_gen = 0;
			uint64_t uploaded_gen = 0;
			std::atomic<uint64_t> apply_epoch { 1 };

			// Vulkan device handles and original entry points
			VkInstance instance = VK_NULL_HANDLE;
			VkDevice dev = VK_NULL_HANDLE;
			VkPhysicalDeviceMemoryProperties mem_props = {};
			PFN_vkGetInstanceProcAddr real_gipa = nullptr;
			PFN_vkGetDeviceProcAddr real_gdpa = nullptr;
			PFN_vkCreateBuffer real_create_buffer = nullptr;
			PFN_vkDestroyBuffer real_destroy_buffer = nullptr;
			PFN_vkGetBufferDeviceAddress real_get_bda = nullptr;
			PFN_vkCreateCuFunctionNVX real_create_cu_func = nullptr;
			PFN_vkDestroyCuFunctionNVX real_destroy_cu_func = nullptr;
			PFN_vkCmdCuLaunchKernelNVX real_launch_cu = nullptr;
			PFN_vkCmdCopyBuffer real_copy_buffer = nullptr;
			PFN_vkCmdPipelineBarrier real_barrier = nullptr;
			PFN_vkGetBufferMemoryRequirements real_buf_reqs = nullptr;
			PFN_vkAllocateMemory real_alloc_mem = nullptr;
			PFN_vkFreeMemory real_free_mem = nullptr;
			PFN_vkBindBufferMemory real_bind_buf = nullptr;
			PFN_vkMapMemory real_map_mem = nullptr;
			PFN_vkUnmapMemory real_unmap_mem = nullptr;

			// Staging ring buffer (host-visible, persistently mapped), cached per (preset, target_gen)
			VkBuffer staging_buf = VK_NULL_HANDLE;
			VkDeviceMemory staging_mem = VK_NULL_HANDLE;
			uint8_t *staging_ptr = nullptr;
			VkDeviceSize staging_slot_bytes = 0;
			uint32_t staging_next = 0;
			uint32_t cached_slot[2] = { UINT32_MAX, UINT32_MAX };
			uint64_t cached_gen[2] = { 0, 0 };

			// Live tracked objects (guarded by lock)
			std::vector<tracked_buffer> buffers;
			std::vector<cu_func_entry> cu_funcs;
			std::atomic<uint64_t> kernel_bits { 0 };
			std::vector<bound_heap> heaps;

			// Launch sequence matcher (guarded by lock)
			uint64_t start_bits = 0;
			std::atomic<uint64_t> match_bits { 0 };
			std::atomic<uint64_t> start_epoch { 1 };
			int seq_mode = 0; // 0 = idle/start, 1 = Preset A, 2 = Preset B
			uint32_t seq_count = 0;
			VkDeviceAddress seq_bdas[max_blocks] = {};
		} g;

		// A cached start depends on both the kernel classification and the live heap.
		void invalidate_starts_locked()
		{
			g.start_epoch.fetch_add(1, std::memory_order_release);
		}

		// A new heap or completed worker can require another upload of the same target_gen.
		void invalidate_apply_locked()
		{
			g.apply_epoch.fetch_add(1, std::memory_order_release);
		}

		void ensure_tables_locked()
		{
			if (g.init_done)
				return;
			g.init_done = true;
			g.presets[0].label = "Preset A";
			g.presets[0].resource = "WEIGHTS_HT";
			g.presets[1].label = "Preset B";
			g.presets[1].resource = "WEIGHTS_CC_SMALL_FP8";
			const size_t size_a = static_cast<size_t>(forge_nr_sliders_a_end - forge_nr_sliders_a_data);
			const size_t size_b = static_cast<size_t>(forge_nr_sliders_b_end - forge_nr_sliders_b_data);
			const bool ok_a = parse_dlr1_header(g.presets[0], forge_nr_sliders_a_data, size_a);
			const bool ok_b = parse_dlr1_header(g.presets[1], forge_nr_sliders_b_data, size_b);
			FORGE_LOG("DLSS NR sliders: embedded tables ready (Preset A=%d, Preset B=%d)", ok_a ? 1 : 0, ok_b ? 1 : 0);
		}

		// Background worker: verifies SHA-256 of the RCDATA blob located by nr_dll::snippet_info(),
		// unpacks only the 6 (A) or 4 (B) target blocks, and materializes dense FP32 deltas U @ V.
		DWORD WINAPI prepare_worker(LPVOID param)
		{
			const int pidx = static_cast<int>(reinterpret_cast<intptr_t>(param));

			const char *label = "";
			const char *resource = "";
			const uint8_t *raw_data = nullptr;
			size_t factors_offset = 0;
			uint8_t expected_sha[32] = {};
			uint32_t payload_size = 0;
			std::vector<block_entry> blocks;
			std::vector<slice_entry> slices;
			{
				AcquireSRWLockShared(&g.lock);
				const preset_data &pd = g.presets[pidx];
				label = pd.label;
				resource = pd.resource;
				raw_data = pd.raw_data;
				factors_offset = pd.factors_offset;
				std::memcpy(expected_sha, pd.sha256, 32);
				payload_size = pd.payload_size;
				blocks = pd.blocks;
				slices = pd.slices;
				ReleaseSRWLockShared(&g.lock);
			}

			const auto finish = [&](bool verified, bool permanent_fail,
				std::vector<std::vector<float>> *baseline,
				std::vector<std::vector<float>> (*deltas)[neural_slider_count],
				std::vector<float> *scratch) {
				AcquireSRWLockExclusive(&g.lock);
				preset_data &pd = g.presets[pidx];
				invalidate_apply_locked();
				pd.preparing = false;
				if (verified)
				{
					pd.baseline = std::move(*baseline);
					for (unsigned int s = 0; s < neural_slider_count; ++s)
						pd.deltas[s] = std::move((*deltas)[s]);
					pd.scratch = std::move(*scratch);
					pd.verified = true;
					g.uploaded_gen = 0; // trigger upload on the next frame
				}
				else if (permanent_fail)
				{
					pd.failed = true;
				}
				else
				{
					pd.retry_after = GetTickCount64() + 1000;
					g.uploaded_gen = 0;
				}
				ReleaseSRWLockExclusive(&g.lock);
			};

			const dll_info info = snippet_info();
			if (!info.found)
			{
				finish(false, false, nullptr, nullptr, nullptr);
				return 0;
			}
			uint64_t res_off = 0, res_size = 0;
			for (unsigned int i = 0; i < info.count; ++i)
			{
				if (std::strcmp(info.networks[i].resource, resource) == 0)
				{
					res_off = info.networks[i].file_offset;
					res_size = info.networks[i].bytes;
					break;
				}
			}
			if (res_size < 16)
			{
				FORGE_LOG("DLSS NR sliders: %s not present in %ls", resource, info.path);
				finish(false, true, nullptr, nullptr, nullptr);
				return 0;
			}

			HANDLE file = CreateFileW(info.path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
			if (file == INVALID_HANDLE_VALUE)
			{
				FORGE_LOG("DLSS NR sliders: could not open %ls", info.path);
				finish(false, false, nullptr, nullptr, nullptr);
				return 0;
			}

			// 1. Stream-hash the weight resource in 1 MiB chunks
			sha256_ctx sha;
			std::vector<uint8_t> chunk(1u << 20);
			uint64_t done = 0;
			while (done < res_size)
			{
				const uint32_t take = static_cast<uint32_t>((std::min<uint64_t>)(chunk.size(), res_size - done));
				if (!read_at(file, res_off + done, chunk.data(), take))
				{
					CloseHandle(file);
					FORGE_LOG("DLSS NR sliders: read error hashing %s in %ls", resource, info.path);
					finish(false, true, nullptr, nullptr, nullptr);
					return 0;
				}
				sha256_update(sha, chunk.data(), take);
				done += take;
			}
			uint8_t digest[32];
			sha256_final(sha, digest);
			if (std::memcmp(digest, expected_sha, 32) != 0)
			{
				CloseHandle(file);
				FORGE_LOG("DLSS NR sliders: %s SHA-256 mismatch in %ls (vanilla weights kept)", resource, info.path);
				finish(false, true, nullptr, nullptr, nullptr);
				return 0;
			}

			// 2. Walk envelope records and read only the target block payloads
			std::vector<std::vector<uint8_t>> raw_blocks(blocks.size());
			size_t found_blocks = 0;
			uint64_t pos = 8; // skip u64 total_size
			while (pos + 16 <= res_size && found_blocks < blocks.size())
			{
				uint64_t nlen = 0;
				if (!read_at(file, res_off + pos, &nlen, 8) || nlen == 0 || nlen > 256 || pos + 8 + nlen + 8 > res_size)
					break;
				char name[257] = {};
				if (!read_at(file, res_off + pos + 8, name, static_cast<uint32_t>(nlen)))
					break;
				uint64_t body_len = 0;
				if (!read_at(file, res_off + pos + 8 + nlen, &body_len, 8) || body_len < 0x28 || pos + 16 + nlen + body_len > res_size)
					break;
				const uint64_t body_pos = res_off + pos + 16 + nlen;
				uint64_t hdr[2] = {};
				if (!read_at(file, body_pos, hdr, 16) || hdr[0] != body_len || body_len - hdr[1] != 0x28)
					break;
				const uint64_t payload_len = hdr[1];

				for (size_t b = 0; b < blocks.size(); ++b)
				{
					if (!raw_blocks[b].empty())
						continue;
					if (std::strlen(blocks[b].name) == nlen && std::memcmp(name, blocks[b].name, nlen) == 0)
					{
						if (payload_len != blocks[b].size)
						{
							CloseHandle(file);
							FORGE_LOG("DLSS NR sliders: %s block %s size mismatch (%llu != %u)", resource, blocks[b].name,
								static_cast<unsigned long long>(payload_len), blocks[b].size);
							finish(false, true, nullptr, nullptr, nullptr);
							return 0;
						}
						raw_blocks[b].resize(static_cast<size_t>(payload_len));
						if (!read_at(file, body_pos + 20, raw_blocks[b].data(), static_cast<uint32_t>(payload_len)))
						{
							CloseHandle(file);
							FORGE_LOG("DLSS NR sliders: read error on %s block %s", resource, blocks[b].name);
							finish(false, true, nullptr, nullptr, nullptr);
							return 0;
						}
						++found_blocks;
						break;
					}
				}
				pos += 16 + nlen + body_len;
			}
			CloseHandle(file);
			if (found_blocks != blocks.size())
			{
				FORGE_LOG("DLSS NR sliders: %s missing blocks (%zu/%zu)", resource, found_blocks, blocks.size());
				finish(false, true, nullptr, nullptr, nullptr);
				return 0;
			}

			// 3. Unpack baseline FP8 slices and materialize dense FP32 delta matrices U @ V directly from .rdata
			const size_t n_slices = slices.size();
			std::vector<std::vector<float>> baseline(n_slices);
			size_t max_elems = 0;
			for (size_t i = 0; i < n_slices; ++i)
			{
				const slice_entry &sl = slices[i];
				const size_t elems = static_cast<size_t>(sl.rows) * sl.cols;
				max_elems = (std::max)(max_elems, elems);
				baseline[i].resize(elems);
				unpack_fp8_slice(raw_blocks[sl.block_index].data() + sl.block_offset, sl.rows, sl.cols, baseline[i].data());
			}
			std::vector<float> scratch(max_elems);
			std::vector<std::vector<float>> deltas[neural_slider_count];
			std::vector<float> u, v;
			size_t fpos = factors_offset;
			for (unsigned int s = 0; s < neural_slider_count; ++s)
			{
				deltas[s].resize(n_slices);
				for (size_t i = 0; i < n_slices; ++i)
				{
					const slice_entry &sl = slices[i];
					uint16_t rank = 0;
					std::memcpy(&rank, raw_data + fpos, 2);
					fpos += 4;
					const size_t nu = static_cast<size_t>(sl.rows) * rank;
					const size_t nv = static_cast<size_t>(sl.cols) * rank;
					u.resize(nu);
					v.resize(nv);
					for (size_t k = 0; k < nu; ++k)
					{
						uint16_t h;
						std::memcpy(&h, raw_data + fpos + k * 2, 2);
						u[k] = half_to_float(h);
					}
					fpos += nu * 2;
					for (size_t k = 0; k < nv; ++k)
					{
						uint16_t h;
						std::memcpy(&h, raw_data + fpos + k * 2, 2);
						v[k] = half_to_float(h);
					}
					fpos += nv * 2;

					const uint32_t rows = sl.rows, cols = sl.cols;
					std::vector<float> &d = deltas[s][i];
					d.assign(static_cast<size_t>(rows) * cols, 0.0f);
					for (uint32_t r = 0; r < rows; ++r)
					{
						float *dst = d.data() + static_cast<size_t>(r) * cols;
						const float *urow = u.data() + static_cast<size_t>(r) * rank;
						for (uint32_t k = 0; k < rank; ++k)
						{
							const float uval = urow[k];
							const float *vrow = v.data() + static_cast<size_t>(k) * cols;
							for (uint32_t c = 0; c < cols; ++c)
								dst[c] += uval * vrow[c];
						}
					}
				}
			}

			FORGE_LOG("DLSS NR sliders: verified %s (%s, %zu blocks, %zu slices, %u bytes)",
				label, resource, blocks.size(), n_slices, payload_size);
			finish(true, false, &baseline, &deltas, &scratch);
			return 0;
		}

		void start_prepare_locked(int pidx)
		{
			preset_data &pd = g.presets[pidx];
			if (!pd.parsed || pd.verified || pd.failed || pd.preparing)
				return;
			if (pd.retry_after != 0 && GetTickCount64() < pd.retry_after)
				return;
			pd.preparing = true;
			HANDLE th = CreateThread(nullptr, 0, &prepare_worker, reinterpret_cast<LPVOID>(static_cast<intptr_t>(pidx)), 0, nullptr);
			if (th != nullptr)
				CloseHandle(th);
			else
			{
				pd.preparing = false;
				pd.retry_after = GetTickCount64() + 1000;
			}
		}

		uint32_t find_memory_type(uint32_t type_bits, VkMemoryPropertyFlags want)
		{
			for (uint32_t i = 0; i < g.mem_props.memoryTypeCount; ++i)
				if ((type_bits & (1u << i)) != 0 && (g.mem_props.memoryTypes[i].propertyFlags & want) == want)
					return i;
			return UINT32_MAX;
		}

		bool ensure_staging_locked()
		{
			if (g.staging_buf != VK_NULL_HANDLE && g.staging_ptr != nullptr)
				return true;
			if (g.dev == VK_NULL_HANDLE || g.real_create_buffer == nullptr || g.real_destroy_buffer == nullptr ||
				g.real_buf_reqs == nullptr || g.real_alloc_mem == nullptr || g.real_free_mem == nullptr ||
				g.real_bind_buf == nullptr || g.real_map_mem == nullptr)
				return false;
			const uint32_t max_payload = (std::max)(g.presets[0].payload_size, g.presets[1].payload_size);
			if (max_payload == 0)
				return false;
			const VkDeviceSize slot_bytes = (static_cast<VkDeviceSize>(max_payload) + 255ull) & ~255ull;
			const VkDeviceSize total_bytes = slot_bytes * staging_slots;

			VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
			bci.size = total_bytes;
			bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
			bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
			VkBuffer buf = VK_NULL_HANDLE;
			if (g.real_create_buffer(g.dev, &bci, nullptr, &buf) != VK_SUCCESS || buf == VK_NULL_HANDLE)
				return false;

			VkMemoryRequirements req = {};
			g.real_buf_reqs(g.dev, buf, &req);
			const uint32_t mem_type = find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
			if (mem_type == UINT32_MAX)
			{
				g.real_destroy_buffer(g.dev, buf, nullptr);
				return false;
			}
			VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
			mai.allocationSize = req.size;
			mai.memoryTypeIndex = mem_type;
			VkDeviceMemory mem = VK_NULL_HANDLE;
			if (g.real_alloc_mem(g.dev, &mai, nullptr, &mem) != VK_SUCCESS || mem == VK_NULL_HANDLE)
			{
				g.real_destroy_buffer(g.dev, buf, nullptr);
				return false;
			}
			void *mapped = nullptr;
			if (g.real_bind_buf(g.dev, buf, mem, 0) != VK_SUCCESS ||
				g.real_map_mem(g.dev, mem, 0, total_bytes, 0, &mapped) != VK_SUCCESS || mapped == nullptr)
			{
				g.real_destroy_buffer(g.dev, buf, nullptr);
				g.real_free_mem(g.dev, mem, nullptr);
				return false;
			}
			g.staging_buf = buf;
			g.staging_mem = mem;
			g.staging_ptr = static_cast<uint8_t *>(mapped);
			g.staging_slot_bytes = slot_bytes;
			g.staging_next = 0;
			g.cached_slot[0] = g.cached_slot[1] = UINT32_MAX;
			g.cached_gen[0] = g.cached_gen[1] = 0;
			return true;
		}

		uint8_t classify_kernel(const char *name)
		{
			if (name == nullptr)
				return 0;
			if (std::strcmp(name, "cc_cb_clear") == 0 || std::strstr(name, "pre_block_swin") != nullptr)
				return 1;
			if (std::strstr(name, "swin_4h_128_4_upsample") != nullptr)
				return 2;
			if (std::strstr(name, "swin_4h_128_4_chained") != nullptr)
				return 3;
			if (std::strstr(name, "swin_4h_128_4_outview") != nullptr)
				return 4;
			if (std::strstr(name, "swin_2h_64_2_upsample") != nullptr)
				return 5;
			if (std::strstr(name, "swin_2h_64_2_outview") != nullptr)
				return 6;
			return 0;
		}

		bool extract_weight_bda(const VkCuLaunchInfoNVX *info, VkDeviceAddress &out_bda)
		{
			if (info == nullptr || info->pExtras == nullptr || info->extraCount == 0)
				return false;
			// VK_NVX_binary_import follows CUDA's cuLaunchKernel `extra` ABI: pExtras is a
			// CU_LAUNCH_PARAM_END (0)-terminated void* array [1, buf, 2, &size, 0], while
			// extraCount may be 1 (logical block count) rather than the pointer count.
			const uint8_t *buf = nullptr;
			size_t buf_size = 0;
			for (size_t i = 0; i < 16; ++i)
			{
				const uintptr_t tag = reinterpret_cast<uintptr_t>(info->pExtras[i]);
				if (tag == 0)
					break;
				if (tag == 1 && i + 1 < 16)
				{
					buf = static_cast<const uint8_t *>(info->pExtras[++i]);
				}
				else if (tag == 2 && i + 1 < 16)
				{
					const auto *sz = static_cast<const size_t *>(info->pExtras[++i]);
					if (sz != nullptr)
						buf_size = *sz;
				}
			}
			if (buf == nullptr || buf_size < 0x18)
				return false;
			std::memcpy(&out_bda, buf + 0x10, sizeof(out_bda));
			return out_bda != 0;
		}

		void bind_heap_locked(int preset, const VkDeviceAddress *bdas, uint32_t count)
		{
			const int pidx = preset - 1;
			if (pidx < 0 || pidx > 1)
				return;
			preset_data &pd = g.presets[pidx];
			if (!pd.parsed || pd.blocks.size() != count)
				return;

			for (auto it = g.buffers.rbegin(); it != g.buffers.rend(); ++it)
			{
				if (it->buffer == VK_NULL_HANDLE || it->bda == 0)
					continue;
				uint64_t offsets[max_blocks] = {};
				bool fits = true;
				for (uint32_t b = 0; b < count; ++b)
				{
					if (bdas[b] < it->bda)
					{
						fits = false;
						break;
					}
					const uint64_t off = bdas[b] - it->bda;
					if (off > it->size || pd.blocks[b].size > it->size - off)
					{
						fits = false;
						break;
					}
					offsets[b] = off;
				}
				if (!fits)
					continue;

				for (const bound_heap &h : g.heaps)
				{
					if (h.buffer == it->buffer && h.preset == preset && h.block_count == count &&
						std::memcmp(h.block_offsets, offsets, count * sizeof(uint64_t)) == 0)
						return;
				}

				bound_heap h;
				h.buffer = it->buffer;
				h.bda = it->bda;
				h.size = it->size;
				h.preset = preset;
				h.block_count = count;
				std::memcpy(h.block_offsets, offsets, count * sizeof(uint64_t));
				h.applied_gen = 0;
				g.heaps.push_back(h);
				invalidate_starts_locked();
				invalidate_apply_locked();
				if (!g.target.is_default())
				{
					g.uploaded_gen = 0;
					start_prepare_locked(pidx);
				}

				FORGE_LOG("DLSS NR sliders: bound live %s Vulkan CG2RWeightHeap #%zu (%.1f MB, b%u=+0x%llx .. b%u=+0x%llx)",
					pd.label, g.heaps.size(), static_cast<double>(h.size) / (1024.0 * 1024.0),
					pd.blocks.front().block_id, static_cast<unsigned long long>(offsets[0]),
					pd.blocks.back().block_id, static_cast<unsigned long long>(offsets[count - 1]));
				return;
			}
		}

		bool maybe_upload_locked(VkCommandBuffer cmd)
		{
			if (g.heaps.empty() || g.real_copy_buffer == nullptr || g.real_barrier == nullptr)
				return false;

			bool need_preset[2] = { false, false };
			for (const bound_heap &h : g.heaps)
			{
				const int pidx = h.preset - 1;
				if (pidx < 0 || pidx > 1)
					continue;
				if (h.applied_gen == 0 && g.target.is_default())
					continue;
				if (h.applied_gen != g.target_gen)
					need_preset[pidx] = true;
			}
			if (!need_preset[0] && !need_preset[1])
			{
				g.uploaded_gen = g.target_gen;
				return false;
			}

			uint32_t slot_for[2] = { UINT32_MAX, UINT32_MAX };
			bool retry_pending = false;
			for (int pidx = 0; pidx < 2; ++pidx)
			{
				if (!need_preset[pidx])
					continue;
				preset_data &pd = g.presets[pidx];
				if (pd.failed)
					continue;
				if (!pd.verified)
				{
					start_prepare_locked(pidx);
					if (!pd.preparing)
						retry_pending = true;
					continue;
				}
				if (g.cached_gen[pidx] == g.target_gen && g.cached_slot[pidx] != UINT32_MAX)
				{
					slot_for[pidx] = g.cached_slot[pidx];
					continue;
				}
				if (!ensure_staging_locked())
					return false;
				const uint32_t slot = g.staging_next++ % staging_slots;
				synthesize_preset_locked(pd, g.target, g.staging_ptr + slot * g.staging_slot_bytes);
				g.cached_slot[pidx] = slot;
				g.cached_gen[pidx] = g.target_gen;
				slot_for[pidx] = slot;
			}

			bool any_dirty = false;
			for (const bound_heap &h : g.heaps)
			{
				const int pidx = h.preset - 1;
				if (pidx >= 0 && pidx <= 1 && slot_for[pidx] != UINT32_MAX && h.applied_gen != g.target_gen)
				{
					any_dirty = true;
					break;
				}
			}

			if (any_dirty)
			{
				VkMemoryBarrier pre = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
				pre.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
				pre.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
				g.real_barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &pre, 0, nullptr, 0, nullptr);

				std::vector<VkBufferCopy> copies;
				for (bound_heap &h : g.heaps)
				{
					const int pidx = h.preset - 1;
					if (pidx < 0 || pidx > 1 || slot_for[pidx] == UINT32_MAX || h.applied_gen == g.target_gen)
						continue;
					const preset_data &pd = g.presets[pidx];
					const VkDeviceSize src_base = static_cast<VkDeviceSize>(slot_for[pidx]) * g.staging_slot_bytes;
					copies.clear();
					copies.reserve(pd.spans.size());
					for (const span_entry &sp : pd.spans)
					{
						VkBufferCopy c = {};
						c.srcOffset = src_base + sp.payload_offset;
						c.dstOffset = h.block_offsets[sp.block_index] + sp.block_offset;
						c.size = sp.length;
						copies.push_back(c);
					}
					if (!copies.empty())
						g.real_copy_buffer(cmd, g.staging_buf, h.buffer, static_cast<uint32_t>(copies.size()), copies.data());
					h.applied_gen = g.target_gen;
				}

				VkMemoryBarrier post = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
				post.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
				post.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_MEMORY_READ_BIT;
				g.real_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &post, 0, nullptr, 0, nullptr);
			}

			if (!retry_pending)
			{
				bool all_synced = true;
				for (const bound_heap &h : g.heaps)
				{
					const int pidx = h.preset - 1;
					if (pidx < 0 || pidx > 1)
						continue;
					if (h.applied_gen == 0 && g.target.is_default())
						continue;
					if (h.applied_gen != g.target_gen && g.presets[pidx].verified)
						all_synced = false;
				}
				if (all_synced)
					g.uploaded_gen = g.target_gen;
			}
			return any_dirty;
		}

		// ---- Wrapped Vulkan device entry points handed to NGX ----
		VkResult VKAPI_CALL hook_create_buffer(VkDevice device, const VkBufferCreateInfo *pCreateInfo,
			const VkAllocationCallbacks *pAllocator, VkBuffer *pBuffer)
		{
			const VkResult r = g.real_create_buffer(device, pCreateInfo, pAllocator, pBuffer);
			constexpr VkBufferUsageFlags heap_usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
			if (r == VK_SUCCESS && device == g.dev && pCreateInfo != nullptr && pBuffer != nullptr && *pBuffer != VK_NULL_HANDLE &&
				pCreateInfo->size >= (64ull << 20) && (pCreateInfo->usage & heap_usage) == heap_usage)
			{
				AcquireSRWLockExclusive(&g.lock);
				g.buffers.push_back(tracked_buffer { *pBuffer, pCreateInfo->size, 0 });
				ReleaseSRWLockExclusive(&g.lock);
			}
			return r;
		}

		void VKAPI_CALL hook_destroy_buffer(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks *pAllocator)
		{
			if (device == g.dev && buffer != VK_NULL_HANDLE)
			{
				AcquireSRWLockExclusive(&g.lock);
				std::erase_if(g.buffers, [&](const tracked_buffer &b) { return b.buffer == buffer; });
				if (std::erase_if(g.heaps, [&](const bound_heap &h) { return h.buffer == buffer; }))
					invalidate_starts_locked();
				ReleaseSRWLockExclusive(&g.lock);
			}
			g.real_destroy_buffer(device, buffer, pAllocator);
		}

		VkDeviceAddress VKAPI_CALL hook_get_bda(VkDevice device, const VkBufferDeviceAddressInfo *pInfo)
		{
			const VkDeviceAddress addr = g.real_get_bda(device, pInfo);
			if (addr != 0 && device == g.dev && pInfo != nullptr && pInfo->buffer != VK_NULL_HANDLE)
			{
				AcquireSRWLockExclusive(&g.lock);
				for (tracked_buffer &b : g.buffers)
					if (b.buffer == pInfo->buffer)
						b.bda = addr;
				ReleaseSRWLockExclusive(&g.lock);
			}
			return addr;
		}

		// A clear bit rules a handle out. A set bit still requires an exact handle check.
		uint64_t kernel_bit(VkCuFunctionNVX function)
		{
			const uint64_t hash = std::bit_cast<uint64_t>(function) * 0x9e3779b97f4a7c15ull;
			return 1ull << (hash >> 58);
		}

		// Only kind 2 can start a sequence. Publish idle state and possible starts
		// together; an in-progress sequence must see all resets and continuations.
		void publish_matcher_locked()
		{
			g.match_bits.store(g.seq_count == 0 ? g.start_bits : UINT64_MAX, std::memory_order_release);
		}

		// Rebuild under g.lock so destroying one handle cannot clear a bit
		// shared by another. Publish before returning new handles to NGX.
		void publish_kernels_locked()
		{
			uint64_t bits = 0;
			g.start_bits = 0;
			for (const auto &entry : g.cu_funcs)
			{
				const uint64_t bit = kernel_bit(entry.func);
				bits |= bit;
				if (entry.kind == 2)
					g.start_bits |= bit;
			}
			invalidate_starts_locked(); // Also covers device reattachment.
			g.kernel_bits.store(bits, std::memory_order_release);
			publish_matcher_locked();
		}

		bool needs_match(const VkCuLaunchInfoNVX *info, VkDeviceAddress &bda)
		{
			const uint64_t bit = kernel_bit(info->function);
			const uint64_t bits = g.match_bits.load(std::memory_order_acquire);
			if ((bits & bit) == 0) [[likely]]
				return false;

			bda = 0; // Pass any decoded address through to the locked matcher on a miss.
			// All ones means active (or saturated). Even a known start must reset a sequence.
			if (bits == UINT64_MAX)
				return (g.kernel_bits.load(std::memory_order_acquire) & bit) != 0;

			// Idle: only an exact, still-live kind-2 hit can bypass the lock. A different
			// first block can start another heap in the very same buffer.
			auto &cache = start_cache();
			if (cache.epoch != g.start_epoch.load(std::memory_order_acquire))
				return true;
			// Passes normally repeat in order. Check the predicted slot first.
			for (unsigned n = cache.count, i = cache.next; n; --n)
			{
				const auto &start = cache.slots[i];
				if (++i == cache.count) i = 0;
				if (start.func != info->function)
					continue;
				if (bda == 0 && !extract_weight_bda(info, bda))
					return true;
				if (bda == start.bda)
				{
					cache.next = i;
					return false;
				}
			}
			return true;
		}

		VkResult VKAPI_CALL hook_create_cu_func(VkDevice device, const VkCuFunctionCreateInfoNVX *pCreateInfo,
			const VkAllocationCallbacks *pAllocator, VkCuFunctionNVX *pFunction)
		{
			const VkResult r = g.real_create_cu_func(device, pCreateInfo, pAllocator, pFunction);
			if (r == VK_SUCCESS && device == g.dev && pCreateInfo != nullptr && pFunction != nullptr && *pFunction != VK_NULL_HANDLE)
			{
				const uint8_t kind = classify_kernel(pCreateInfo->pName);
				if (kind != 0)
				{
					AcquireSRWLockExclusive(&g.lock);
					bool updated = false;
					for (cu_func_entry &e : g.cu_funcs)
					{
						if (e.func == *pFunction)
						{
							e.kind = kind;
							updated = true;
							break;
						}
					}
					if (!updated)
						g.cu_funcs.push_back(cu_func_entry { *pFunction, kind });
					publish_kernels_locked();
					ReleaseSRWLockExclusive(&g.lock);
				}
			}
			return r;
		}

		void VKAPI_CALL hook_destroy_cu_func(VkDevice device, VkCuFunctionNVX function, const VkAllocationCallbacks *pAllocator)
		{
			if (device == g.dev && function != VK_NULL_HANDLE)
			{
				AcquireSRWLockExclusive(&g.lock);
				if (std::erase_if(g.cu_funcs, [&](const cu_func_entry &e) { return e.func == function; }))
					publish_kernels_locked();
				ReleaseSRWLockExclusive(&g.lock);
			}
			g.real_destroy_cu_func(device, function, pAllocator);
		}

		void VKAPI_CALL hook_launch_cu(VkCommandBuffer commandBuffer, const VkCuLaunchInfoNVX *pLaunchInfo)
		{
			VkDeviceAddress bda;
			if (pLaunchInfo != nullptr && pLaunchInfo->function != VK_NULL_HANDLE && needs_match(pLaunchInfo, bda))
			{
				AcquireSRWLockExclusive(&g.lock);
				const bool was_idle = g.seq_count == 0;
				uint8_t kind = 0;
				for (const cu_func_entry &e : g.cu_funcs)
				{
					if (e.func == pLaunchInfo->function)
					{
						kind = e.kind;
						break;
					}
				}
				if (kind == 1)
				{
					g.seq_mode = 0;
					g.seq_count = 0;
				}
				else if (kind >= 2 && kind <= 6)
				{
					if (bda != 0 || extract_weight_bda(pLaunchInfo, bda))
					{
						if (kind == 2)
						{
							bool known = false;
							for (const bound_heap &h : g.heaps)
							{
								if (h.block_count > 0 && h.bda + h.block_offsets[0] == bda)
								{
									known = true;
									break;
								}
							}
							if (known)
							{
								if (was_idle)
									start_cache().remember(pLaunchInfo->function, bda, g.start_epoch.load(std::memory_order_relaxed));
								g.seq_mode = 0;
								g.seq_count = 0;
							}
							else
							{
								g.seq_mode = 0;
								g.seq_count = 1;
								g.seq_bdas[0] = bda;
							}
						}
						else if (kind == 3 && g.seq_mode <= 1 && g.seq_count >= 1 && g.seq_count <= 4)
						{
							g.seq_mode = 1;
							g.seq_bdas[g.seq_count++] = bda;
						}
						else if (kind == 4)
						{
							if (g.seq_mode == 1 && g.seq_count == 5)
							{
								g.seq_bdas[5] = bda;
								bind_heap_locked(1, g.seq_bdas, 6);
								g.seq_mode = 0;
								g.seq_count = 0;
							}
							else if (g.seq_mode == 0 && g.seq_count == 1)
							{
								g.seq_mode = 2;
								g.seq_bdas[1] = bda;
								g.seq_count = 2;
							}
						}
						else if (kind == 5 && g.seq_mode == 2 && g.seq_count == 2)
						{
							g.seq_bdas[2] = bda;
							g.seq_count = 3;
						}
						else if (kind == 6 && g.seq_mode == 2 && g.seq_count == 3)
						{
							g.seq_bdas[3] = bda;
							bind_heap_locked(2, g.seq_bdas, 4);
							g.seq_mode = 0;
							g.seq_count = 0;
						}
					}
				}
				if (was_idle != (g.seq_count == 0))
					publish_matcher_locked();
				ReleaseSRWLockExclusive(&g.lock);
			}
			g.real_launch_cu(commandBuffer, pLaunchInfo);
		}

		template <typename Fn>
		void cache_real(Fn &slot, PFN_vkVoidFunction fn)
		{
			if (slot != nullptr)
				return;
			AcquireSRWLockExclusive(&g.lock);
			if (slot == nullptr)
				slot = reinterpret_cast<Fn>(fn);
			ReleaseSRWLockExclusive(&g.lock);
		}

		PFN_vkVoidFunction VKAPI_CALL hook_gdpa(VkDevice device, const char *pName)
		{
			if (g.real_gdpa == nullptr)
				return nullptr;
			if (pName != nullptr && device == g.dev && std::strcmp(pName, "vkGetDeviceProcAddr") == 0)
				return reinterpret_cast<PFN_vkVoidFunction>(&hook_gdpa);
			PFN_vkVoidFunction fn = g.real_gdpa(device, pName);
			if (fn == nullptr || pName == nullptr || device != g.dev)
				return fn;
			if (std::strcmp(pName, "vkCreateBuffer") == 0)
			{
				cache_real(g.real_create_buffer, fn);
				return reinterpret_cast<PFN_vkVoidFunction>(&hook_create_buffer);
			}
			if (std::strcmp(pName, "vkDestroyBuffer") == 0)
			{
				cache_real(g.real_destroy_buffer, fn);
				return reinterpret_cast<PFN_vkVoidFunction>(&hook_destroy_buffer);
			}
			if (std::strcmp(pName, "vkGetBufferDeviceAddress") == 0 ||
				std::strcmp(pName, "vkGetBufferDeviceAddressKHR") == 0 ||
				std::strcmp(pName, "vkGetBufferDeviceAddressEXT") == 0)
			{
				cache_real(g.real_get_bda, fn);
				return reinterpret_cast<PFN_vkVoidFunction>(&hook_get_bda);
			}
			if (std::strcmp(pName, "vkCreateCuFunctionNVX") == 0)
			{
				cache_real(g.real_create_cu_func, fn);
				return reinterpret_cast<PFN_vkVoidFunction>(&hook_create_cu_func);
			}
			if (std::strcmp(pName, "vkDestroyCuFunctionNVX") == 0)
			{
				cache_real(g.real_destroy_cu_func, fn);
				return reinterpret_cast<PFN_vkVoidFunction>(&hook_destroy_cu_func);
			}
			if (std::strcmp(pName, "vkCmdCuLaunchKernelNVX") == 0)
			{
				cache_real(g.real_launch_cu, fn);
				return reinterpret_cast<PFN_vkVoidFunction>(&hook_launch_cu);
			}
			return fn;
		}

		PFN_vkVoidFunction VKAPI_CALL hook_gipa(VkInstance instance, const char *pName)
		{
			if (g.real_gipa == nullptr)
				return nullptr;
			if (pName != nullptr && instance == g.instance)
			{
				if (std::strcmp(pName, "vkGetDeviceProcAddr") == 0)
					return reinterpret_cast<PFN_vkVoidFunction>(&hook_gdpa);
				if (g.dev != VK_NULL_HANDLE && (
					std::strcmp(pName, "vkCreateBuffer") == 0 ||
					std::strcmp(pName, "vkDestroyBuffer") == 0 ||
					std::strcmp(pName, "vkGetBufferDeviceAddress") == 0 ||
					std::strcmp(pName, "vkGetBufferDeviceAddressKHR") == 0 ||
					std::strcmp(pName, "vkGetBufferDeviceAddressEXT") == 0 ||
					std::strcmp(pName, "vkCreateCuFunctionNVX") == 0 ||
					std::strcmp(pName, "vkDestroyCuFunctionNVX") == 0 ||
					std::strcmp(pName, "vkCmdCuLaunchKernelNVX") == 0))
				{
					if (PFN_vkVoidFunction fn = hook_gdpa(g.dev, pName))
						return fn;
				}
			}
			return g.real_gipa(instance, pName);
		}
	}

	void attach_vulkan(VkInstance instance, VkDevice dev,
		const VkPhysicalDeviceMemoryProperties &mem_props,
		PFN_vkGetInstanceProcAddr real_gipa, PFN_vkGetDeviceProcAddr real_gdpa)
	{
		AcquireSRWLockExclusive(&g.lock);
		ensure_tables_locked();
		if (g.dev != VK_NULL_HANDLE)
		{
			if (g.staging_ptr != nullptr && g.staging_mem != VK_NULL_HANDLE && g.real_unmap_mem != nullptr)
				g.real_unmap_mem(g.dev, g.staging_mem);
			if (g.staging_buf != VK_NULL_HANDLE && g.real_destroy_buffer != nullptr)
				g.real_destroy_buffer(g.dev, g.staging_buf, nullptr);
			if (g.staging_mem != VK_NULL_HANDLE && g.real_free_mem != nullptr)
				g.real_free_mem(g.dev, g.staging_mem, nullptr);
		}
		g.staging_buf = VK_NULL_HANDLE;
		g.staging_mem = VK_NULL_HANDLE;
		g.staging_ptr = nullptr;
		g.staging_slot_bytes = 0;
		g.staging_next = 0;
		g.cached_slot[0] = g.cached_slot[1] = UINT32_MAX;
		g.cached_gen[0] = g.cached_gen[1] = 0;
		g.buffers.clear();
		g.cu_funcs.clear();
		g.heaps.clear();
		g.seq_mode = 0;
		g.seq_count = 0;
		publish_kernels_locked();
		invalidate_apply_locked();
		g.uploaded_gen = 0;

		g.instance = instance;
		g.dev = dev;
		g.mem_props = mem_props;
		g.real_gipa = real_gipa;
		g.real_gdpa = real_gdpa;
		g.real_create_buffer = nullptr;
		g.real_destroy_buffer = nullptr;
		g.real_get_bda = nullptr;
		g.real_create_cu_func = nullptr;
		g.real_destroy_cu_func = nullptr;
		g.real_launch_cu = nullptr;
		g.real_copy_buffer = nullptr;
		g.real_barrier = nullptr;
		g.real_buf_reqs = nullptr;
		g.real_alloc_mem = nullptr;
		g.real_free_mem = nullptr;
		g.real_bind_buf = nullptr;
		g.real_map_mem = nullptr;
		g.real_unmap_mem = nullptr;
		if (real_gdpa != nullptr && dev != VK_NULL_HANDLE)
		{
			g.real_create_buffer = reinterpret_cast<PFN_vkCreateBuffer>(real_gdpa(dev, "vkCreateBuffer"));
			g.real_destroy_buffer = reinterpret_cast<PFN_vkDestroyBuffer>(real_gdpa(dev, "vkDestroyBuffer"));
			g.real_get_bda = reinterpret_cast<PFN_vkGetBufferDeviceAddress>(real_gdpa(dev, "vkGetBufferDeviceAddress"));
			if (g.real_get_bda == nullptr)
				g.real_get_bda = reinterpret_cast<PFN_vkGetBufferDeviceAddress>(real_gdpa(dev, "vkGetBufferDeviceAddressKHR"));
			if (g.real_get_bda == nullptr)
				g.real_get_bda = reinterpret_cast<PFN_vkGetBufferDeviceAddress>(real_gdpa(dev, "vkGetBufferDeviceAddressEXT"));
			g.real_create_cu_func = reinterpret_cast<PFN_vkCreateCuFunctionNVX>(real_gdpa(dev, "vkCreateCuFunctionNVX"));
			g.real_destroy_cu_func = reinterpret_cast<PFN_vkDestroyCuFunctionNVX>(real_gdpa(dev, "vkDestroyCuFunctionNVX"));
			g.real_launch_cu = reinterpret_cast<PFN_vkCmdCuLaunchKernelNVX>(real_gdpa(dev, "vkCmdCuLaunchKernelNVX"));
			g.real_copy_buffer = reinterpret_cast<PFN_vkCmdCopyBuffer>(real_gdpa(dev, "vkCmdCopyBuffer"));
			g.real_barrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(real_gdpa(dev, "vkCmdPipelineBarrier"));
			g.real_buf_reqs = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(real_gdpa(dev, "vkGetBufferMemoryRequirements"));
			g.real_alloc_mem = reinterpret_cast<PFN_vkAllocateMemory>(real_gdpa(dev, "vkAllocateMemory"));
			g.real_free_mem = reinterpret_cast<PFN_vkFreeMemory>(real_gdpa(dev, "vkFreeMemory"));
			g.real_bind_buf = reinterpret_cast<PFN_vkBindBufferMemory>(real_gdpa(dev, "vkBindBufferMemory"));
			g.real_map_mem = reinterpret_cast<PFN_vkMapMemory>(real_gdpa(dev, "vkMapMemory"));
			g.real_unmap_mem = reinterpret_cast<PFN_vkUnmapMemory>(real_gdpa(dev, "vkUnmapMemory"));
		}
		ReleaseSRWLockExclusive(&g.lock);
	}

	PFN_vkGetInstanceProcAddr wrapped_gipa() { return &hook_gipa; }
	PFN_vkGetDeviceProcAddr wrapped_gdpa() { return &hook_gdpa; }

	bool apply(VkCommandBuffer cmd, const neural_sliders &s)
	{
		// Compare against the actual target: slider equality has a tolerance and isn't transitive.
		struct snapshot { uint64_t epoch = 0; neural_sliders target; };
		static thread_local snapshot synced;
		if (synced.epoch == g.apply_epoch.load(std::memory_order_acquire) && synced.target == s)
			return false;

		AcquireSRWLockExclusive(&g.lock);
		if (g.target != s)
		{
			invalidate_apply_locked();
			g.target = s;
			g.target_gen++;
			if (!s.is_default())
			{
				for (const bound_heap &h : g.heaps)
					if (h.preset == 1 || h.preset == 2)
						start_prepare_locked(h.preset - 1);
			}
		}
		const bool changed = g.uploaded_gen != g.target_gen && maybe_upload_locked(cmd);
		// With no heaps, work can only resume on a bind, which invalidates the snapshot.
		if (g.uploaded_gen == g.target_gen || g.heaps.empty())
		{
			synced.target = g.target;
			synced.epoch = g.apply_epoch.load(std::memory_order_relaxed);
		}
		ReleaseSRWLockExclusive(&g.lock);
		return changed;
	}
}
