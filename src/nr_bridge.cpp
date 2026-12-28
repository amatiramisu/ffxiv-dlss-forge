#include "nr_bridge.h"
#include "nr_dll.h"
#include "nr_sliders.h"
#include "nr_contract.h"
#include "nr_shader_params.h"
#include "log.h"
#include "ngx_hook.h"
#include <d3d11_4.h>
#include <d3d12.h>
#include "nr_shaders.h"
#include "vk_interop.h"
#include <dxgi1_4.h>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <algorithm>
#include <cwchar>
#include <utility>
#include <vector>

using namespace ngx;
using forge::nr::max_passes;

namespace
{
	constexpr int feature_nr = 18;
	constexpr unsigned int ring = 3; // submission slots, one for each frame
	constexpr ULONGLONG settle_ms = 500;

	using PFN_D3D12_Init_ProjectID = Result (*)(const char *, int, const char *, const wchar_t *, ID3D12Device *, int, const void *);
	using PFN_D3D12_GetParams = Result (*)(Parameter **);
	using PFN_D3D12_CreateFeature = Result (*)(ID3D12GraphicsCommandList *, int, Parameter *, Handle **);
	using PFN_D3D12_EvaluateFeature = Result (*)(ID3D12GraphicsCommandList *, const Handle *, const Parameter *, void *);
	using PFN_D3D12_ReleaseFeature = Result (*)(Handle *);

	struct path_list { const wchar_t *const *path; unsigned int length; };
	struct logging_info { void (*callback)(const char *, int, int); int min_level; bool disable_other_sinks; };
	struct feature_common_info { path_list paths; void *internal; logging_info logging; };

	// D3D12's device factory (D3D12GetInterface). ReShade wraps only what D3D12CreateDevice returns, so a device
	// from the factory gets no ReShade proxy or add-on events. vkd3d-proton and current Windows runtimes have it.
	constexpr GUID clsid_d3d12_device_factory = { 0x114863bf, 0xc386, 0x4aee, { 0xb3, 0x9d, 0x8f, 0x0b, 0xbb, 0x06, 0x29, 0x55 } };
	using PFN_D3D12GetInterface = HRESULT(WINAPI *)(REFCLSID, REFIID, void **);
	bool g_skip_device_factory = false; // test hook



	using cb_data = forge::nr::shader_params;

	// ControlMask: red weights Intensity, green multiplies tone, blue multiplies structure.
	constexpr DXGI_FORMAT mask_format = DXGI_FORMAT_R8G8B8A8_UNORM;

	// Packed motion vectors, in the format of the game's own vectors. Windows rejects a shared R32G32_FLOAT texture
	// (E_INVALIDARG). A shared R16G16_FLOAT texture passed the same test, with the D3D12 import.
	constexpr DXGI_FORMAT motion_format = DXGI_FORMAT_R16G16_FLOAT;

	uint16_t to_half(float f)
	{
		uint32_t x;
		std::memcpy(&x, &f, 4);
		const uint32_t sign = (x >> 16) & 0x8000u;
		int exp = static_cast<int>((x >> 23) & 0xFF) - 127 + 15;
		uint32_t mant = x & 0x7FFFFFu;
		if (((x >> 23) & 0xFF) == 0xFF)
			return static_cast<uint16_t>(sign | 0x7C00u | (mant ? 0x200u : 0u));
		if (exp >= 31)
			return static_cast<uint16_t>(sign | 0x7C00u);
		if (exp <= 0)
		{
			if (exp < -10)
				return static_cast<uint16_t>(sign);
			mant |= 0x800000u;
			const uint32_t shift = static_cast<uint32_t>(14 - exp);
			uint32_t h = mant >> shift;
			if ((mant >> (shift - 1)) & 1u)
				h++;
			return static_cast<uint16_t>(sign | h);
		}
		uint32_t h = static_cast<uint32_t>(exp << 10) | (mant >> 13);
		if (mant & 0x1000u)
			h++;
		return static_cast<uint16_t>(sign | h);
	}

	template <typename T>
	void safe_release(T *&p)
	{
		if (p != nullptr)
			p->Release();
		p = nullptr;
	}

	// A texture shared by the D3D11 shaders and the model: a D3D12 resource opened from its NT handle, or a
	// VkImage created here that DXVK wraps as a D3D11 texture (always kept in VK_IMAGE_LAYOUT_GENERAL).
	struct shared_tex
	{
		ID3D11Texture2D *t11 = nullptr;
		ID3D11ShaderResourceView *srv = nullptr;
		ID3D11UnorderedAccessView *uav = nullptr;
		ID3D12Resource *t12 = nullptr;
		VkImage image = VK_NULL_HANDLE;
		VkDeviceMemory memory = VK_NULL_HANDLE;
		VkImageView view = VK_NULL_HANDLE;
		ngxvk::resource res = {};
		unsigned int w = 0, h = 0;
		DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
	};

	// Typed view format for a typeless or sRGB colour resource (UAVs take no sRGB formats)
	DXGI_FORMAT typed_uav_format(DXGI_FORMAT f)
	{
		switch (f)
		{
		case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
		case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
		case DXGI_FORMAT_B8G8R8A8_TYPELESS:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
		case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
		default: return f;
		}
	}

	// SRV format for a resource the game created, which may be typeless or a depth format
	DXGI_FORMAT readable_format(DXGI_FORMAT f)
	{
		switch (f)
		{
		case DXGI_FORMAT_R24G8_TYPELESS:
		case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
		case DXGI_FORMAT_R32_TYPELESS:
		case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
		case DXGI_FORMAT_R32G8X24_TYPELESS:
		case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
		case DXGI_FORMAT_R16_TYPELESS:
		case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
		case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
		case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
		default: return typed_uav_format(f);
		}
	}

	struct view_cache
	{
		ID3D11Resource *res = nullptr;
		ID3D11ShaderResourceView *srv = nullptr;
		unsigned int w = 0, h = 0;
		uint64_t used = 0;

		void release()
		{
			safe_release(srv);
			safe_release(res);
			w = h = 0;
			used = 0;
		}
	};

	// Views on one kind of game texture. A few entries, since a game may alternate between buffers.
	struct view_set
	{
		view_cache entry[4];
		view_cache *current = nullptr;
		uint64_t tick = 0;
		const void *seen[8] = {}; // resources already described in the log; survives release()
		unsigned int seen_next = 0;

		view_cache &operator*() const { return *current; }
		view_cache *operator->() const { return current; }
		void forget(ID3D11Resource *res)
		{
			for (view_cache &e : entry)
				if (e.res == res)
				{
					if (current == &e) current = nullptr;
					e.release();
				}
		}
		void release()
		{
			for (view_cache &e : entry)
				e.release();
			current = nullptr;
		}
	};

	struct pass_feature
	{
		Handle *handle = nullptr;
		forge::nr::tuning built;
		forge::nr::tuning evaluated;
		forge::nr::tuning pending;
		ULONGLONG pending_since = 0;
		bool reset = true;
		char network[64] = {};
	};

	// NGX's Vulkan API on DXVK's VkDevice and queue. The shared textures are D3D11 textures addressed through their
	// VkImages; the model's command buffers follow everything DXVK has recorded.
	struct vk_backend
	{
		bool on = false;
		dxvk_interop::IDXGIVkInteropDevice1 *interop = nullptr; // of the attached D3D11 device
		VkInstance instance = VK_NULL_HANDLE;
		VkPhysicalDevice pd = VK_NULL_HANDLE;
		VkDevice dev = VK_NULL_HANDLE;
		VkQueue queue = VK_NULL_HANDLE;
		uint32_t family = 0;
		float ts_period = 0.0f;
		PFN_vkGetInstanceProcAddr gipa = nullptr;
		PFN_vkGetDeviceProcAddr gdpa = nullptr;
		PFN_vkCreateCommandPool create_pool = nullptr;
		PFN_vkAllocateCommandBuffers alloc_cmd = nullptr;
		PFN_vkBeginCommandBuffer begin = nullptr;
		PFN_vkEndCommandBuffer end = nullptr;
		PFN_vkResetCommandBuffer reset_cmd = nullptr;
		PFN_vkCmdPipelineBarrier barrier = nullptr;
		PFN_vkQueueSubmit submit = nullptr;
		PFN_vkCreateFence create_fence = nullptr;
		PFN_vkWaitForFences wait = nullptr;
		PFN_vkResetFences reset_fence = nullptr;
		PFN_vkCreateImageView create_view = nullptr;
		PFN_vkDestroyImageView destroy_view = nullptr;
		PFN_vkCreateQueryPool create_queries = nullptr;
		PFN_vkCmdResetQueryPool reset_queries = nullptr;
		PFN_vkCmdWriteTimestamp timestamp = nullptr;
		PFN_vkGetQueryPoolResults query_results = nullptr;
		PFN_vkCmdBindDescriptorSets2KHR bind_sets2 = nullptr;
		PFN_vkCreateImage create_image = nullptr;
		PFN_vkDestroyImage destroy_image = nullptr;
		PFN_vkGetImageMemoryRequirements image_reqs = nullptr;
		PFN_vkAllocateMemory alloc_mem = nullptr;
		PFN_vkFreeMemory free_mem = nullptr;
		PFN_vkBindImageMemory bind_image = nullptr;
		PFN_vkQueueWaitIdle queue_idle = nullptr;
		VkPhysicalDeviceMemoryProperties mem_props = {};
		VkCommandPool pool = VK_NULL_HANDLE;
		VkCommandBuffer cmd[ring] = {};
		VkFence fence[ring] = {};
		bool pending[ring] = {};
		bool timed[ring] = {};
		VkQueryPool queries = VK_NULL_HANDLE;
		ngxvk::PFN_Init_ProjectID_Ext init = nullptr;
		ngxvk::PFN_CreateFeature1 create = nullptr;
		ngxvk::PFN_EvaluateFeature evaluate = nullptr;
		double sync_ms = -1.0; // CPU time of the per-frame DXVK flush
	};

	// Frame log (config::frame_log): stats_rows x stats_cols floats per frame, read from a ring of staging textures.
	// Rows: 0 model chain, 1 frame against the game frame, 2 motion vectors, 3 near band.
	constexpr unsigned int stats_ring = 8;
	constexpr unsigned int stats_rows = 4;
	constexpr unsigned int stats_cols = 8;
	constexpr unsigned int row_chain = 0, row_frame = 1, row_motion = 2, row_near = 3;

	bool typed_access(ID3D11Device *dev, DXGI_FORMAT format, UINT required)
	{
		D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support = { format, 0 };
		return SUCCEEDED(dev->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support, sizeof(support))) &&
			(support.OutFormatSupport2 & required) == required;
	}

	// Stage views own their resource. Keep only the two alternating offscreen
	// images; Present and buffers carrying DXGI_USAGE_BACK_BUFFER use local views.
	struct stage_views
	{
		ID3D11Resource *image = nullptr;
		ID3D11ShaderResourceView *srv = nullptr;
		ID3D11RenderTargetView *rtv = nullptr;
		ID3D11UnorderedAccessView *uav = nullptr;

		ID3D11RenderTargetView *render_target(ID3D11Device *dev, ID3D11Resource *res, DXGI_FORMAT format)
		{
			if (!rtv)
			{
				D3D11_RENDER_TARGET_VIEW_DESC view = {};
				view.Format = format;
				view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
				dev->CreateRenderTargetView(res, &view, &rtv);
			}
			return rtv;
		}

		void release()
		{
			safe_release(srv);
			safe_release(rtv);
			safe_release(uav);
			image = nullptr;
		}
	};

	// D3D11-local images. The views retain the texture.
	struct local_target
	{
		ID3D11ShaderResourceView *srv = nullptr;
		ID3D11RenderTargetView *rtv = nullptr;
		ID3D11UnorderedAccessView *uav = nullptr;

		bool create(ID3D11Device *dev, UINT w, UINT h, DXGI_FORMAT format, bool compute, bool render = true)
		{
			D3D11_TEXTURE2D_DESC desc = {};
			desc.Width = w;
			desc.Height = h;
			desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
			desc.Format = format;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			if (render) desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
			if (compute) desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
			ID3D11Texture2D *texture = nullptr;
			if (FAILED(dev->CreateTexture2D(&desc, nullptr, &texture))) return false;
			const bool ok = SUCCEEDED(dev->CreateShaderResourceView(texture, nullptr, &srv)) &&
				(!render || SUCCEEDED(dev->CreateRenderTargetView(texture, nullptr, &rtv))) &&
				(!compute || SUCCEEDED(dev->CreateUnorderedAccessView(texture, nullptr, &uav)));
			texture->Release();
			return ok;
		}

		void release()
		{
			safe_release(srv);
			safe_release(rtv);
			safe_release(uav);
		}
	};

	struct edit_history
	{
		local_target edit[2], depth[2];
		ID3D11PixelShader *shader = nullptr, *scaled_shader = nullptr;
		ID3D11ComputeShader *inplace = nullptr, *inplace_scaled = nullptr;
		ID3D11SamplerState *sampler = nullptr;
		UINT width = 0, height = 0, read = 0, passes = 0;
		bool inverted = false;

		void release()
		{
			for (auto &t : edit) t.release();
			for (auto &t : depth) t.release();
			safe_release(shader);
			safe_release(scaled_shader);
			safe_release(inplace);
			safe_release(inplace_scaled);
			safe_release(sampler);
			width = height = read = passes = 0;
		}

		bool ensure(ID3D11Device *dev, UINT w, UINT h, bool compute)
		{
			if (width == w && height == h) return shader != nullptr;
			release();
			D3D11_SAMPLER_DESC sd = {};
			sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
			sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
			bool ok = SUCCEEDED(dev->CreatePixelShader(nr_stabilize, sizeof(nr_stabilize), nullptr, &shader)) &&
				SUCCEEDED(dev->CreatePixelShader(nr_stabilize_scaled, sizeof(nr_stabilize_scaled), nullptr, &scaled_shader)) &&
				SUCCEEDED(dev->CreateSamplerState(&sd, &sampler));
			const auto allocate = [&](bool uav) {
				for (UINT i = 0; i < 2; ++i)
					if (!edit[i].create(dev, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, uav) ||
						!depth[i].create(dev, w, h, DXGI_FORMAT_R16_FLOAT, uav)) return false;
				return true;
			};
			if (ok && compute && typed_access(dev, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE) &&
				typed_access(dev, DXGI_FORMAT_R16_FLOAT, D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE))
			{
				const bool ready = SUCCEEDED(dev->CreateComputeShader(nr_inplace_stabilize, sizeof(nr_inplace_stabilize), nullptr, &inplace)) &&
					SUCCEEDED(dev->CreateComputeShader(nr_inplace_stabilize_scaled, sizeof(nr_inplace_stabilize_scaled), nullptr, &inplace_scaled)) &&
					allocate(true);
				if (!ready)
				{
					for (auto &t : edit) t.release();
					for (auto &t : depth) t.release();
					safe_release(inplace);
					safe_release(inplace_scaled);
				}
			}
			if (ok && !inplace) ok = allocate(false);
			if (!ok)
			{
				// Fall back to the ordinary resolve until toggled or resized.
				release();
				FORGE_LOG("DLSS NR: cannot create %ux%u edit history, using unfiltered output", w, h);
			}
			width = w;
			height = h;
			return ok;
		}
	};

	// Select the whole packing family from the actual typed color view.
	struct sdr_packing
	{
		ID3D11ComputeShader *color = nullptr, *scaled = nullptr;
		ID3D11ComputeShader *frame = nullptr, *frame_mask = nullptr;

		void release()
		{
			safe_release(color);
			safe_release(scaled);
			safe_release(frame);
			safe_release(frame_mask);
		}
	};

	struct frame_record
	{
		bool pending = false;
		uint64_t frame = 0;
		double time_ms = 0.0;
		unsigned int reset_bits = 0; // 1 game, 2 first/failed, 4 gap, 8 inputs, 16 feature, 32 controls
		unsigned int mode = 0;       // 0 linear HDR, 1 display-referred
		unsigned int passes = 0;
		char stage = 'A';            // B before upscaling, A after upscaling, P present
	};

	struct state
	{
		SRWLOCK lock = SRWLOCK_INIT;
		forge::nr::status st;
		char logged_reason[200] = {};

		ID3D11Device *dev11 = nullptr;
		ID3D11Fence *fence11 = nullptr;
		ID3D12Device *dev12 = nullptr;
		ID3D12CommandQueue *queue = nullptr;
		ID3D12CommandAllocator *alloc[ring] = {};
		uint64_t alloc_done[ring] = {};
		unsigned int slot = 0;
		ID3D12GraphicsCommandList *list = nullptr;
		ID3D12Fence *fence12 = nullptr;
		uint64_t fence_value = 0;
		HANDLE event = nullptr;
		ID3D12QueryHeap *queries = nullptr;
		ID3D12Resource *query_readback = nullptr;
		uint64_t query_done[ring] = {};
		uint64_t ts_freq = 0;
		double gpu_ms = -1.0; // render thread, published with the frame status

		PFN_D3D12_Init_ProjectID init = nullptr;
		PFN_D3D12_GetParams get_caps = nullptr;
		PFN_D3D12_GetParams alloc_params = nullptr;
		PFN_D3D12_CreateFeature create = nullptr;
		PFN_D3D12_EvaluateFeature evaluate = nullptr;
		PFN_D3D12_ReleaseFeature release_feature = nullptr;
		Handle *pending_release = nullptr; // creation returned a feature but its submission timed out
		bool ngx_ready = false;
		bool mask_blend_supported = true;
		bool ready_published = false;
		Parameter *caps = nullptr;
		Parameter *params = nullptr;

		pass_feature pass[max_passes];
		unsigned int feature_w = 0, feature_h = 0;
		unsigned int size_w = 0, size_h = 0; // requested working size and since when
		ULONGLONG size_since = 0;
		bool probe = false;
		bool history_valid = false;
		forge::nr::history_key history;
		edit_history edits;
		std::array<float, 2> history_jitter = {};
		uint64_t history_present = 0, probe_revision = 0;

		// Model input at work size, ping-pong model answers, guides, control mask; shared with Vulkan or D3D12
		shared_tex proxy, model[2], depth, motion, mask;
		// D3D11 only: which developer-mask group each pixel of the mask belongs to, for the overlay
		ID3D11Texture2D *groups = nullptr;
		ID3D11ShaderResourceView *groups_srv = nullptr;
		ID3D11UnorderedAccessView *groups_uav = nullptr;
		unsigned int groups_w = 0, groups_h = 0;
		// Test hook: an explicit mask picture instead of the painted one
		std::vector<float> probe_mask;
		unsigned int probe_w = 0, probe_h = 0;
		DXGI_FORMAT probe_format = DXGI_FORMAT_UNKNOWN;
		bool probe_dirty = false;
		bool mask_logged = false;
		bool uniform_mask = false, uniform_groups = false;
		std::array<float, 2> uniform_values = {};
		stage_views stage_cache[2];
		forge::nr::stage position = forge::nr::stage::after_upscaling;
		// Fallback snapshot and separate render target, allocated independently.
		ID3D11Texture2D *keep = nullptr;
		ID3D11ShaderResourceView *keep_srv = nullptr;
		ID3D11Texture2D *output = nullptr;
		ID3D11RenderTargetView *output_rtv = nullptr;
		ID3D11ShaderResourceView *output_srv = nullptr;
		unsigned int stage_w = 0, stage_h = 0;
		DXGI_FORMAT stage_format = DXGI_FORMAT_UNKNOWN;
		bool typed_stage = false;

		ID3D11ComputeShader *pack_color_cs = nullptr, *pack_work_cs = nullptr;
		ID3D11ComputeShader *pack_guides_cs = nullptr, *pack_guides_mask_cs = nullptr;
		ID3D11ComputeShader *capture_cs = nullptr, *present_mask_cs = nullptr, *spill_cs = nullptr;
		local_target motion_signs;
		unsigned int compact_frames = 0;
		sdr_packing sdr, sdr_unorm;
		ID3D11ComputeShader *inplace_cs = nullptr, *inplace_scaled_cs = nullptr, *inplace_plain_scaled_cs = nullptr;
		ID3D11PixelShader *resolve_ps = nullptr, *resolve_native_ps = nullptr, *resolve_scaled_ps = nullptr;
		ID3D11PixelShader *plain_native_ps = nullptr, *plain_scaled_ps = nullptr, *rgb_ps = nullptr, *rgb_view_ps = nullptr;
		ID3D11BlendState *rgb_only = nullptr;
		ID3D11VertexShader *output_vs = nullptr;
		ID3D11RasterizerState *rasterizer = nullptr;
		ID3DDeviceContextState *context_state = nullptr;
		// Frame log
		ID3D11ComputeShader *stats_cs = nullptr;
		ID3D11Texture2D *stats = nullptr;
		ID3D11UnorderedAccessView *stats_uav = nullptr;
		ID3D11Buffer *stats_cb = nullptr;
		ID3D11Texture2D *stats_read[stats_ring] = {};
		frame_record records[stats_ring];
		uint64_t stats_next = 0, stats_done = 0; // frames: the next record to write, the oldest record to read
		bool frame_log = false;
		LARGE_INTEGER log_start = {};
		ID3D11Buffer *cb = nullptr;
		view_set depth_in, motion_in, eye_in;
		bool shader_failed = false;

		vk_backend v;
	} g;

	wchar_t g_dir[MAX_PATH] = {};
	char g_last_network[64] = {};
	std::atomic<bool> g_retry { false };
	std::atomic<uint64_t> g_present { 0 };

	// A later iris draw supersedes the last buffer, including when the game
	// gets ahead of Present. Never apply the next frame's mask to this one.
	SRWLOCK eye_lock = SRWLOCK_INIT;
	ID3D11Resource *eye_normal = nullptr;
	forge::nr::eye_layout eye_channel = forge::nr::eye_layout::none;
	uint64_t eye_serial = 0;

	struct capture_surface
	{
		ID3D11Texture2D *image = nullptr;
		ID3D11UnorderedAccessView *uav = nullptr;

		void release()
		{
			// These private images can never come back through the game.
			if (image)
			{
				g.depth_in.forget(image);
				g.motion_in.forget(image);
			}
			safe_release(uav);
			safe_release(image);
		}

		bool ensure(ID3D11Device *dev, D3D11_TEXTURE2D_DESC desc, bool writable)
		{
			D3D11_TEXTURE2D_DESC old = {};
			if (image) image->GetDesc(&old);
			if (image && old.Width == desc.Width && old.Height == desc.Height && old.Format == desc.Format && (!writable || uav))
				return true;
			release();
			desc.MipLevels = desc.ArraySize = 1;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | (writable ? D3D11_BIND_UNORDERED_ACCESS : 0);
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.CPUAccessFlags = desc.MiscFlags = 0;
			return SUCCEEDED(dev->CreateTexture2D(&desc, nullptr, &image)) &&
				(!writable || SUCCEEDED(dev->CreateUnorderedAccessView(image, nullptr, &uav)));
		}
	};

	struct present_capture
	{
		forge::nr::frame metadata;
		ID3D11Device *device = nullptr;
		capture_surface depth, motion;
		float correction[2] = {};
		uint64_t serial = 0;   // presents when captured
		bool ready = false;

		void release()
		{
			ready = false;
			depth.release();
			motion.release();
			safe_release(device);
			metadata = {};
		}
	};
	// Two frames of guides: the game's render thread can capture the next frame's guides before the present thread
	// shows the current one. metadata.serial names the DLSS evaluation of each.
	present_capture g_captures[2];
	unsigned int g_capture_next = 0;

	// At most one capture can borrow the model's guide images. Save it back
	// to its private slot before another evaluation reuses those images.
	present_capture *g_prepared = nullptr;
	bool save_prepared_guides();

	void release_captures()
	{
		g_prepared = nullptr;
		for (present_capture &c : g_captures)
			c.release();
	}

	void release_shared_tex(shared_tex &t)
	{
		if (t.view != VK_NULL_HANDLE && g.v.destroy_view != nullptr)
			g.v.destroy_view(g.v.dev, t.view, nullptr);
		t.view = VK_NULL_HANDLE;
		t.res = {};
		safe_release(t.srv);
		safe_release(t.uav);
		safe_release(t.t12);
		safe_release(t.t11);
		// The caller drained DXVK's queue; DXVK leaves imported images to their owner
		if (t.image != VK_NULL_HANDLE && g.v.destroy_image != nullptr)
			g.v.destroy_image(g.v.dev, t.image, nullptr);
		if (t.memory != VK_NULL_HANDLE && g.v.free_mem != nullptr)
			g.v.free_mem(g.v.dev, t.memory, nullptr);
		t.image = VK_NULL_HANDLE;
		t.memory = VK_NULL_HANDLE;
		t.w = t.h = 0;
		t.fmt = DXGI_FORMAT_UNKNOWN;
	}

	void set_reason(const char *fmt, ...)
	{
		char buf[200];
		va_list args;
		va_start(args, fmt);
		vsnprintf(buf, sizeof(buf), fmt, args);
		va_end(args);
		AcquireSRWLockExclusive(&g.lock);
		std::memcpy(g.st.reason, buf, sizeof(buf));
		ReleaseSRWLockExclusive(&g.lock);
		if (std::strcmp(buf, g.logged_reason) != 0)
		{
			std::memcpy(g.logged_reason, buf, sizeof(buf));
			if (buf[0] != 0)
				FORGE_LOG("DLSS NR: %s", buf);
		}
	}

	void fail(const char *fmt, ...)
	{
		char buf[200];
		va_list args;
		va_start(args, fmt);
		vsnprintf(buf, sizeof(buf), fmt, args);
		va_end(args);
		set_reason("%s", buf);
		AcquireSRWLockExclusive(&g.lock);
		g.st.failed = true;
		g.st.active = g.st.stabilizing = g.st.reprojecting = false;
		ReleaseSRWLockExclusive(&g.lock);
	}

	// NGX log sink. The snippet names the network it builds for the requested preset.
	void ngx_log(const char *msg, int level, int)
	{
		if (msg == nullptr)
			return;
		const char *built = std::strstr(msg, "Created feature");
		if (built != nullptr)
		{
			const char *arrow = std::strstr(built, "-> ");
			if (arrow != nullptr)
			{
				char name[64] = {};
				size_t n = 0;
				for (const char *c = arrow + 3; *c != 0 && *c != ')' && *c != '\n' && n + 1 < sizeof(name); ++c)
					name[n++] = *c;
				std::memcpy(g_last_network, name, sizeof(name));
			}
		}
		if (built != nullptr || std::strstr(msg, "rror") != nullptr || std::strstr(msg, "ailed") != nullptr || std::strstr(msg, "CG2R") != nullptr)
		{
			size_t len = std::strlen(msg);
			while (len > 0 && (msg[len - 1] == '\n' || msg[len - 1] == '\r'))
				--len;
			FORGE_LOG("NGX[%d]: %.*s", level, static_cast<int>(len), msg);
		}
	}

	bool wait_value(uint64_t value, DWORD timeout_ms)
	{
		if (g.fence12 == nullptr)
			return true;
		const ULONGLONG deadline = GetTickCount64() + timeout_ms;
		for (;;)
		{
			const UINT64 completed = g.fence12->GetCompletedValue();
			if (completed == UINT64_MAX) // device removed
				return false;
			if (completed >= value)
				return true;
			const ULONGLONG now = GetTickCount64();
			if (g.event == nullptr || now >= deadline)
				return false;
			if (FAILED(g.fence12->SetEventOnCompletion(value, g.event)))
				return false;
			const DWORD wait_r = WaitForSingleObject(g.event, static_cast<DWORD>(deadline - now));
			if (wait_r != WAIT_OBJECT_0 && wait_r != WAIT_TIMEOUT)
				return false;
		}
	}

	void vk_read_timing(unsigned int s)
	{
		if (!g.v.timed[s] || g.v.queries == VK_NULL_HANDLE || g.v.ts_period <= 0.0f)
			return;
		g.v.timed[s] = false;
		uint64_t ts[2] = {};
		if (g.v.query_results(g.v.dev, g.v.queries, 2 * s, 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS || ts[1] <= ts[0])
			return;
		const double ms = static_cast<double>(ts[1] - ts[0]) * g.v.ts_period / 1.0e6;
		g.gpu_ms = g.gpu_ms < 0.0 ? ms : g.gpu_ms * 0.9 + ms * 0.1;
	}

	// Waits for the slot's last submission and reads its timestamps
	bool vk_slot_ready(unsigned int s, DWORD timeout_ms)
	{
		if (!g.v.pending[s])
			return true;
		if (g.v.wait(g.v.dev, 1, &g.v.fence[s], VK_TRUE, static_cast<uint64_t>(timeout_ms) * 1000000ull) != VK_SUCCESS)
			return false;
		g.v.pending[s] = false;
		vk_read_timing(s);
		return true;
	}

	// Submits the slot's command buffer on DXVK's queue. DXVK first submits everything it has recorded, so the
	// model runs after the packing and before anything the game records afterwards.
	bool vk_submit(unsigned int s, LONGLONG flush_ticks = 0)
	{
		LARGE_INTEGER t0, t1, freq;
		QueryPerformanceCounter(&t0);
		g.v.interop->FlushRenderingCommands();
		QueryPerformanceCounter(&t1);
		QueryPerformanceFrequency(&freq);
		const double ms = 1000.0 * static_cast<double>(flush_ticks + t1.QuadPart - t0.QuadPart) / static_cast<double>(freq.QuadPart);
		g.v.sync_ms = g.v.sync_ms < 0.0 ? ms : g.v.sync_ms * 0.9 + ms * 0.1;
		VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
		si.commandBufferCount = 1;
		si.pCommandBuffers = &g.v.cmd[s];
		g.v.reset_fence(g.v.dev, 1, &g.v.fence[s]);
		g.v.interop->LockSubmissionQueue();
		const VkResult r = g.v.submit(g.v.queue, 1, &si, g.v.fence[s]);
		g.v.interop->ReleaseSubmissionQueue();
		g.v.pending[s] = r == VK_SUCCESS;
		return r == VK_SUCCESS;
	}

	// Starts the slot's command buffer. NGX's CUDA kernels address their image-view handles in the driver-managed
	// descriptor heap, which DXVK's descriptor-heap mode leaves unbound in a new command buffer; an empty legacy
	// bind brings it back, as DXVK does before its own cubin launches (dxvk_context.cpp, launchCuKernelNVX).
	void vk_begin(unsigned int s)
	{
		g.v.reset_cmd(g.v.cmd[s], 0);
		VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
		bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		g.v.begin(g.v.cmd[s], &bi);
		if (g.v.bind_sets2 != nullptr)
		{
			VkBindDescriptorSetsInfoKHR bind = { VK_STRUCTURE_TYPE_BIND_DESCRIPTOR_SETS_INFO_KHR };
			bind.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
			g.v.bind_sets2(g.v.cmd[s], &bind);
		}
	}

	const VkImageSubresourceRange vk_color_range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

	// Memory barrier ordering access between DXVK's D3D11 passes and NGX's Vulkan passes (shared images stay in GENERAL)
	void vk_memory_barrier(VkCommandBuffer cmd)
	{
		VkMemoryBarrier b = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
		b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
		b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
		g.v.barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0, nullptr, 0, nullptr);
	}

	// Waits for everything DXVK has recorded and queued; precedes destroying the shared images
	bool vk_drain()
	{
		if (g.v.interop == nullptr)
			return true;
		g.v.interop->FlushRenderingCommands();
		g.v.interop->LockSubmissionQueue();
		const VkResult result = g.v.queue_idle(g.v.queue);
		g.v.interop->ReleaseSubmissionQueue();
		if (result != VK_SUCCESS)
			return false;
		for (unsigned int s = 0; s < ring; ++s)
			vk_slot_ready(s, 0);
		return true;
	}

	VkFormat vk_format(DXGI_FORMAT f)
	{
		switch (f)
		{
		case DXGI_FORMAT_R16G16B16A16_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
		case DXGI_FORMAT_R32_FLOAT: return VK_FORMAT_R32_SFLOAT;
		case DXGI_FORMAT_R16G16_FLOAT: return VK_FORMAT_R16G16_SFLOAT;
		case DXGI_FORMAT_R32G32_FLOAT: return VK_FORMAT_R32G32_SFLOAT;
		case DXGI_FORMAT_R16_FLOAT: return VK_FORMAT_R16_SFLOAT;
		case DXGI_FORMAT_R8_UNORM: return VK_FORMAT_R8_UNORM;
		case DXGI_FORMAT_R8G8_UNORM: return VK_FORMAT_R8G8_UNORM;
		case DXGI_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
		default: return VK_FORMAT_UNDEFINED;
		}
	}

	// A VkImage created on DXVK's device and wrapped as a D3D11 texture (CreateTexture2DFromVkImage), with a view
	// and its NGX resource. Owning the image avoids asking a resource for its device, which ReShade answers with
	// its proxy device.
	bool vk_create_tex(shared_tex &t, unsigned int w, unsigned int h, DXGI_FORMAT fmt)
	{
		const VkFormat format = vk_format(fmt);
		if (format == VK_FORMAT_UNDEFINED)
			return false;
		VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
		ci.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT; // DXVK may view R32-compatible UAV formats as R32
		ci.imageType = VK_IMAGE_TYPE_2D;
		ci.format = format;
		ci.extent = { w, h, 1 };
		ci.mipLevels = 1;
		ci.arrayLayers = 1;
		ci.samples = VK_SAMPLE_COUNT_1_BIT;
		ci.tiling = VK_IMAGE_TILING_OPTIMAL;
		ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
		ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		if (g.v.create_image(g.v.dev, &ci, nullptr, &t.image) != VK_SUCCESS)
		{
			t.image = VK_NULL_HANDLE;
			return false;
		}
		VkMemoryRequirements req = {};
		g.v.image_reqs(g.v.dev, t.image, &req);
		uint32_t type = ~0u;
		for (uint32_t i = 0; i < g.v.mem_props.memoryTypeCount && type == ~0u; ++i)
			if ((req.memoryTypeBits & (1u << i)) && (g.v.mem_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
				type = i;
		VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
		mai.allocationSize = req.size;
		mai.memoryTypeIndex = type;
		if (type == ~0u || g.v.alloc_mem(g.v.dev, &mai, nullptr, &t.memory) != VK_SUCCESS)
		{
			t.memory = VK_NULL_HANDLE;
			return false;
		}
		if (g.v.bind_image(g.v.dev, t.image, t.memory, 0) != VK_SUCCESS)
			return false;

		D3D11_TEXTURE2D_DESC1 d = {};
		d.Width = w;
		d.Height = h;
		d.MipLevels = 1;
		d.ArraySize = 1;
		d.Format = fmt;
		d.SampleDesc.Count = 1;
		d.Usage = D3D11_USAGE_DEFAULT;
		d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		d.TextureLayout = D3D11_TEXTURE_LAYOUT_UNDEFINED;
		if (FAILED(g.v.interop->CreateTexture2DFromVkImage(&d, t.image, &t.t11)) || t.t11 == nullptr)
			return false;

		VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
		vi.image = t.image;
		vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vi.format = format;
		vi.subresourceRange = vk_color_range;
		if (g.v.create_view(g.v.dev, &vi, nullptr, &t.view) != VK_SUCCESS)
		{
			t.view = VK_NULL_HANDLE;
			return false;
		}
		t.res.res.image = { t.view, t.image, vk_color_range, format, w, h };
		t.res.type = 0; // image view
		t.res.read_write = true;
		return true;
	}

	bool wait_idle()
	{
		bool done = true;
		if (g.v.on)
			done = vk_drain();
		else if (g.queue != nullptr && g.fence12 != nullptr)
			done = SUCCEEDED(g.queue->Signal(g.fence12, ++g.fence_value)) && wait_value(g.fence_value, 5000);
		if (!done)
		{
			fail("GPU work has not completed. DLSS NR resources retained until retry.");
			return false;
		}
		if (g.pending_release != nullptr)
		{
			g.release_feature(g.pending_release);
			g.pending_release = nullptr;
		}
		return true;
	}

	void publish_pass(unsigned int i)
	{
		AcquireSRWLockExclusive(&g.lock);
		g.st.pass[i].live = g.pass[i].handle != nullptr;
		g.st.pass[i].built = g.pass[i].built;
		std::memcpy(g.st.pass[i].network, g.pass[i].network, sizeof(g.st.pass[i].network));
		ReleaseSRWLockExclusive(&g.lock);
	}

	// Call only after wait_idle() when a feature exists.
	void release_pass(unsigned int i)
	{
		pass_feature &p = g.pass[i];
		if (p.handle != nullptr && g.release_feature != nullptr)
			g.release_feature(p.handle);
		p = pass_feature {};
		publish_pass(i);
	}

	void release_features()
	{
		g.history_valid = false;
		for (unsigned int i = 0; i < max_passes; ++i)
			if (g.pass[i].handle != nullptr)
				release_pass(i);
		g.feature_w = g.feature_h = 0;
	}

	void release_groups()
	{
		safe_release(g.groups_srv);
		safe_release(g.groups_uav);
		safe_release(g.groups);
		g.groups_w = g.groups_h = 0;
		g.uniform_groups = false;
	}

	// All work-size images retire together, after the feature drain and
	// before any replacement image records its first layout transition.
	void release_model_images()
	{
		release_shared_tex(g.proxy);
		release_shared_tex(g.model[0]);
		release_shared_tex(g.model[1]);
		release_shared_tex(g.depth);
		release_shared_tex(g.motion);
		g.motion_signs.release();
		g.compact_frames = 0;
		release_shared_tex(g.mask);
		g.uniform_mask = false;
		g.probe_dirty = !g.probe_mask.empty();
		release_groups();
	}

	void release_output()
	{
		safe_release(g.output_rtv);
		safe_release(g.output_srv);
		safe_release(g.output);
	}

	void release_snapshot()
	{
		safe_release(g.keep_srv);
		safe_release(g.keep);
	}

	void release_stage_images()
	{
		for (auto &v : g.stage_cache) v.release();
		release_snapshot();
		release_output();
		g.stage_w = g.stage_h = 0;
		g.stage_format = DXGI_FORMAT_UNKNOWN;
		g.typed_stage = false;
	}

	bool release_resources()
	{
		if (!wait_idle())
			return false;
		release_features();
		release_model_images();
		g.edits.release();
		release_stage_images();
		g.depth_in.release();
		g.motion_in.release();
		g.eye_in.release();
		return true;
	}

	// Everything tied to the game's D3D11 device. The D3D12 device and NGX stay.
	bool release_device_objects()
	{
		if (!release_resources())
			return false;
		safe_release(g.pack_color_cs);
		safe_release(g.pack_work_cs);
		g.sdr.release();
		g.sdr_unorm.release();
		safe_release(g.pack_guides_cs);
		safe_release(g.pack_guides_mask_cs);
		safe_release(g.capture_cs);
		safe_release(g.spill_cs);
		safe_release(g.present_mask_cs);
		safe_release(g.inplace_cs);
		safe_release(g.inplace_scaled_cs);
		safe_release(g.inplace_plain_scaled_cs);
		safe_release(g.rgb_ps);
		safe_release(g.rgb_view_ps);
		safe_release(g.rgb_only);
		safe_release(g.plain_native_ps);
		safe_release(g.plain_scaled_ps);
		safe_release(g.resolve_ps);
		safe_release(g.resolve_native_ps);
		safe_release(g.resolve_scaled_ps);
		safe_release(g.output_vs);
		safe_release(g.rasterizer);
		safe_release(g.context_state);
		safe_release(g.stats_cs);
		safe_release(g.stats_uav);
		safe_release(g.stats);
		safe_release(g.stats_cb);
		for (unsigned int k = 0; k < stats_ring; ++k)
		{
			safe_release(g.stats_read[k]);
			g.records[k].pending = false;
		}
		g.stats_done = g.stats_next;
		safe_release(g.cb);
		g.shader_failed = false;
		return true;
	}

	// The Vulkan backend on DXVK's device. Without DXVK's interop (native D3D11 on Windows) or a loaded Vulkan
	// loader, the D3D12 bridge runs the model instead.
	bool create_vk(ID3D11Device *dev11)
	{
		dxvk_interop::IDXGIVkInteropDevice1 *interop = nullptr;
		if (FAILED(dev11->QueryInterface(dxvk_interop::iid_device1, reinterpret_cast<void **>(&interop))) || interop == nullptr)
			return false;
		HMODULE lib = GetModuleHandleW(L"winevulkan.dll");
		if (lib == nullptr)
			lib = GetModuleHandleW(L"vulkan-1.dll");
		vk_backend &v = g.v;
		v.gipa = lib != nullptr ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(lib, "vkGetInstanceProcAddr")) : nullptr;
		if (v.gipa == nullptr)
		{
			interop->Release();
			v = vk_backend {};
			FORGE_LOG("DLSS NR: DXVK interop without a loaded Vulkan loader; the D3D12 bridge runs the model");
			return false;
		}
		interop->GetVulkanHandles(&v.instance, &v.pd, &v.dev);
		interop->GetSubmissionQueue(&v.queue, &v.family);
		v.gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(v.gipa(v.instance, "vkGetDeviceProcAddr"));
		const auto props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(v.gipa(v.instance, "vkGetPhysicalDeviceProperties"));
		bool ok = v.dev != VK_NULL_HANDLE && v.queue != VK_NULL_HANDLE && v.gdpa != nullptr && props != nullptr;
#define VKFN(field, name) if (ok) { v.field = reinterpret_cast<PFN_##name>(v.gdpa(v.dev, #name)); ok = v.field != nullptr; }
		VKFN(create_pool, vkCreateCommandPool)
		VKFN(alloc_cmd, vkAllocateCommandBuffers)
		VKFN(begin, vkBeginCommandBuffer)
		VKFN(end, vkEndCommandBuffer)
		VKFN(reset_cmd, vkResetCommandBuffer)
		VKFN(barrier, vkCmdPipelineBarrier)
		VKFN(submit, vkQueueSubmit)
		VKFN(create_fence, vkCreateFence)
		VKFN(wait, vkWaitForFences)
		VKFN(reset_fence, vkResetFences)
		VKFN(create_view, vkCreateImageView)
		VKFN(destroy_view, vkDestroyImageView)
		VKFN(create_queries, vkCreateQueryPool)
		VKFN(reset_queries, vkCmdResetQueryPool)
		VKFN(timestamp, vkCmdWriteTimestamp)
		VKFN(query_results, vkGetQueryPoolResults)
		VKFN(create_image, vkCreateImage)
		VKFN(destroy_image, vkDestroyImage)
		VKFN(image_reqs, vkGetImageMemoryRequirements)
		VKFN(alloc_mem, vkAllocateMemory)
		VKFN(free_mem, vkFreeMemory)
		VKFN(bind_image, vkBindImageMemory)
		VKFN(queue_idle, vkQueueWaitIdle)
#undef VKFN
		const auto mem_props = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(v.gipa(v.instance, "vkGetPhysicalDeviceMemoryProperties"));
		ok = ok && mem_props != nullptr;
		if (ok)
			mem_props(v.pd, &v.mem_props);
		if (ok)
		{
			v.bind_sets2 = reinterpret_cast<PFN_vkCmdBindDescriptorSets2KHR>(v.gdpa(v.dev, "vkCmdBindDescriptorSets2KHR"));
			if (v.bind_sets2 == nullptr)
				v.bind_sets2 = reinterpret_cast<PFN_vkCmdBindDescriptorSets2KHR>(v.gdpa(v.dev, "vkCmdBindDescriptorSets2"));
			VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
			pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
			pci.queueFamilyIndex = v.family;
			ok = v.create_pool(v.dev, &pci, nullptr, &v.pool) == VK_SUCCESS;
			VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
			cai.commandPool = v.pool;
			cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
			cai.commandBufferCount = ring;
			ok = ok && v.alloc_cmd(v.dev, &cai, v.cmd) == VK_SUCCESS;
			VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
			for (VkFence &fence : v.fence)
				ok = ok && v.create_fence(v.dev, &fci, nullptr, &fence) == VK_SUCCESS;
			VkQueryPoolCreateInfo qci = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
			qci.queryType = VK_QUERY_TYPE_TIMESTAMP;
			qci.queryCount = 2 * ring;
			if (ok && v.create_queries(v.dev, &qci, nullptr, &v.queries) != VK_SUCCESS)
				v.queries = VK_NULL_HANDLE;
		}
		if (!ok)
		{
			const auto destroy_pool = reinterpret_cast<PFN_vkDestroyCommandPool>(v.gdpa != nullptr && v.dev != VK_NULL_HANDLE ? v.gdpa(v.dev, "vkDestroyCommandPool") : nullptr);
			const auto destroy_fence = reinterpret_cast<PFN_vkDestroyFence>(v.gdpa != nullptr && v.dev != VK_NULL_HANDLE ? v.gdpa(v.dev, "vkDestroyFence") : nullptr);
			const auto destroy_queries = reinterpret_cast<PFN_vkDestroyQueryPool>(v.gdpa != nullptr && v.dev != VK_NULL_HANDLE ? v.gdpa(v.dev, "vkDestroyQueryPool") : nullptr);
			if (v.queries != VK_NULL_HANDLE && destroy_queries != nullptr)
				destroy_queries(v.dev, v.queries, nullptr);
			for (VkFence fence : v.fence)
				if (fence != VK_NULL_HANDLE && destroy_fence != nullptr)
					destroy_fence(v.dev, fence, nullptr);
			if (v.pool != VK_NULL_HANDLE && destroy_pool != nullptr)
				destroy_pool(v.dev, v.pool, nullptr);
			interop->Release();
			v = vk_backend {};
			FORGE_LOG("DLSS NR: DXVK's Vulkan device lacks an entry point or object the model needs; the D3D12 bridge runs the model");
			return false;
		}
		VkPhysicalDeviceProperties pp = {};
		props(v.pd, &pp);
		v.ts_period = pp.limits.timestampPeriod;
		v.interop = interop;
		v.on = true;
		AcquireSRWLockExclusive(&g.lock);
		std::strcpy(g.st.backend, "Vulkan (DXVK's device)");
		g.st.vulkan = true;
		ReleaseSRWLockExclusive(&g.lock);
		FORGE_LOG("DLSS NR: Vulkan on DXVK's device (%s, queue family %u, driver heap rebind %s)", pp.deviceName, v.family,
			v.bind_sets2 != nullptr ? "on" : "unavailable");
		return true;
	}

	bool create_bridge(ID3D11Device *dev11, int device)
	{
		if (device == 0 && create_vk(dev11))
			return true;
		HMODULE d3d12 = LoadLibraryW(L"d3d12.dll");
		if (d3d12 == nullptr)
		{
			fail("d3d12.dll could not be loaded");
			return false;
		}
		// Wine stamps its own PE modules with this signature in the DOS stub; vkd3d-proton's d3d12.dll carries none.
		// A D3D12 choice without vkd3d-proton runs the model on DXVK's device, so the game keeps its picture.
		if (std::memcmp(reinterpret_cast<const char *>(d3d12) + 0x40, "Wine builtin DLL", 16) == 0)
		{
			FreeLibrary(d3d12);
			if (device == 1 && create_vk(dev11))
			{
				AcquireSRWLockExclusive(&g.lock);
				g.st.d3d12_builtin = true;
				ReleaseSRWLockExclusive(&g.lock);
				FORGE_LOG("DLSS NR: D3D12 needs vkd3d-proton (DLL overrides d3d12,d3d12core=n); the model runs on Vulkan");
				return true;
			}
			fail("D3D12 under Wine needs vkd3d-proton. Set the DLL overrides d3d12,d3d12core=n.");
			return false;
		}
		const auto create_device = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(d3d12, "D3D12CreateDevice"));
		const auto get_interface = reinterpret_cast<PFN_D3D12GetInterface>(GetProcAddress(d3d12, "D3D12GetInterface"));

		IDXGIDevice *dxgi_dev = nullptr;
		IDXGIAdapter *adapter = nullptr;
		if (FAILED(dev11->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void **>(&dxgi_dev))) || FAILED(dxgi_dev->GetAdapter(&adapter)))
		{
			safe_release(dxgi_dev);
			fail("the game's D3D11 device has no DXGI adapter");
			return false;
		}
		safe_release(dxgi_dev);

		// A device of its own from the factory; it never becomes the adapter's shared D3D12 device. Without the
		// factory, D3D12CreateDevice: ReShade then wraps the device, as it does for every D3D12 game.
		HRESULT hr = E_NOINTERFACE;
		const char *backend_name = "D3D12";
		ID3D12DeviceFactory *factory = nullptr;
		if (!g_skip_device_factory && get_interface != nullptr &&
			SUCCEEDED(get_interface(clsid_d3d12_device_factory, __uuidof(ID3D12DeviceFactory), reinterpret_cast<void **>(&factory))) && factory != nullptr)
		{
			factory->SetFlags(D3D12_DEVICE_FACTORY_FLAG_DISALLOW_STORING_NEW_DEVICE_AS_SINGLETON);
			hr = factory->CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), reinterpret_cast<void **>(&g.dev12));
			safe_release(factory);
			backend_name = "D3D12 (own device)";
		}
		if ((FAILED(hr) || g.dev12 == nullptr) && create_device != nullptr)
		{
			safe_release(g.dev12);
			hr = create_device(adapter, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), reinterpret_cast<void **>(&g.dev12));
			backend_name = "D3D12";
		}
		if (FAILED(hr) || g.dev12 == nullptr)
		{
			char vram[96] = "";
			IDXGIAdapter3 *a3 = nullptr;
			DXGI_QUERY_VIDEO_MEMORY_INFO mi = {};
			if (SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void **>(&a3))) && SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi)))
				snprintf(vram, sizeof(vram), "; VRAM budget %llu MiB, %llu MiB in use by the game",
					static_cast<unsigned long long>(mi.Budget >> 20), static_cast<unsigned long long>(mi.CurrentUsage >> 20));
			safe_release(a3);
			safe_release(adapter);
			fail("D3D12 device creation failed (0x%08lX)%s", static_cast<unsigned long>(hr), vram);
			return false;
		}
		safe_release(adapter);

		const auto cleanup_d3d12 = [&]() {
			safe_release(g.query_readback);
			safe_release(g.queries);
			if (g.event != nullptr)
			{
				CloseHandle(g.event);
				g.event = nullptr;
			}
			safe_release(g.list);
			for (auto *&a : g.alloc)
				safe_release(a);
			safe_release(g.queue);
			safe_release(g.dev12);
		};

		D3D12_COMMAND_QUEUE_DESC qd = {};
		qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		if (FAILED(g.dev12->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void **>(&g.queue))))
		{
			cleanup_d3d12();
			fail("D3D12 command queue creation failed");
			return false;
		}
		for (auto *&a : g.alloc)
		{
			if (FAILED(g.dev12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void **>(&a))))
			{
				cleanup_d3d12();
				fail("D3D12 command allocator creation failed");
				return false;
			}
		}
		if (FAILED(g.dev12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.alloc[0], nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void **>(&g.list))))
		{
			cleanup_d3d12();
			fail("D3D12 command list creation failed");
			return false;
		}
		g.list->Close();
		g.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		if (g.event == nullptr)
		{
			cleanup_d3d12();
			fail("D3D12 fence event creation failed");
			return false;
		}

		D3D12_QUERY_HEAP_DESC qh = {};
		qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
		qh.Count = 2 * ring;
		if (SUCCEEDED(g.dev12->CreateQueryHeap(&qh, __uuidof(ID3D12QueryHeap), reinterpret_cast<void **>(&g.queries))))
		{
			D3D12_HEAP_PROPERTIES hp = {};
			hp.Type = D3D12_HEAP_TYPE_READBACK;
			D3D12_RESOURCE_DESC rd = {};
			rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			rd.Width = sizeof(uint64_t) * 2 * ring;
			rd.Height = 1;
			rd.DepthOrArraySize = 1;
			rd.MipLevels = 1;
			rd.SampleDesc.Count = 1;
			rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			if (FAILED(g.dev12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void **>(&g.query_readback))))
				safe_release(g.queries);
		}
		g.queue->GetTimestampFrequency(&g.ts_freq);
		AcquireSRWLockExclusive(&g.lock);
		std::strcpy(g.st.backend, backend_name);
		g.st.vulkan = false;
		ReleaseSRWLockExclusive(&g.lock);
		FORGE_LOG("DLSS NR: bridge device ready (%s)", backend_name);
		return true;
	}

	// The shared fence between the game's D3D11 device and the bridge
	bool attach_d3d11(ID3D11Device *dev11)
	{
		if (g.v.on)
		{
			if (g.v.interop == nullptr)
			{
				dxvk_interop::IDXGIVkInteropDevice1 *interop = nullptr;
				VkDevice dev = VK_NULL_HANDLE;
				if (SUCCEEDED(dev11->QueryInterface(dxvk_interop::iid_device1, reinterpret_cast<void **>(&interop))) && interop != nullptr)
					interop->GetVulkanHandles(nullptr, nullptr, &dev);
				if (dev == VK_NULL_HANDLE || dev != g.v.dev)
				{
					safe_release(interop);
					fail("The game made a new D3D11 device. Restart the game for DLSS 5.");
					return false;
				}
				g.v.interop = interop;
			}
			g.dev11 = dev11;
			g.dev11->AddRef();
			return true;
		}
		ID3D11Device5 *dev11_5 = nullptr;
		if (FAILED(dev11->QueryInterface(__uuidof(ID3D11Device5), reinterpret_cast<void **>(&dev11_5))) ||
			FAILED(dev11_5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, __uuidof(ID3D11Fence), reinterpret_cast<void **>(&g.fence11))))
		{
			safe_release(dev11_5);
			fail("shared D3D11 fence unavailable");
			return false;
		}
		safe_release(dev11_5);
		HANDLE fh = nullptr;
		ID3D12Fence *f12 = nullptr;
		if (FAILED(g.fence11->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &fh)) ||
			FAILED(g.dev12->OpenSharedHandle(fh, __uuidof(ID3D12Fence), reinterpret_cast<void **>(&f12))))
		{
			if (fh != nullptr)
				CloseHandle(fh);
			safe_release(g.fence11);
			fail("the D3D12 device could not open the shared fence");
			return false;
		}
		CloseHandle(fh);
		// A fresh fence starts at 0; every wait value from here on counts up from it
		if (g.fence12 != nullptr && !wait_value(g.fence_value, 5000))
		{
			safe_release(f12);
			safe_release(g.fence11);
			fail("D3D12 has not finished using the previous shared fence");
			return false;
		}
		safe_release(g.fence12);
		g.fence12 = f12;
		g.fence_value = 0;
		for (unsigned int i = 0; i < ring; ++i)
			g.alloc_done[i] = g.query_done[i] = 0;
		g.dev11 = dev11;
		g.dev11->AddRef();
		return true;
	}

	bool detach_d3d11()
	{
		if (!save_prepared_guides() || !release_device_objects())
			return false;
		safe_release(g.fence11);
		safe_release(g.v.interop);
		safe_release(g.dev11);
		return true;
	}

	const feature_common_info *ngx_info()
	{
		GetModuleFileNameW(nullptr, g_dir, MAX_PATH);
		if (wchar_t *slash = wcsrchr(g_dir, L'\\'))
			*slash = 0;
		static const wchar_t *paths[1];
		paths[0] = g_dir;
		static feature_common_info info = {};
		info.paths = { paths, 1 };
		const char *verbose = getenv("FORGE_NGX_VERBOSE");
		info.logging = { &ngx_log, verbose != nullptr && verbose[0] == '2' ? 2 : 1, false };
		return &info;
	}

	// The caps check and parameter block both APIs share once NGX is up
	bool finish_ngx_init(const char *api)
	{
		if (!succeeded(g.get_caps(&g.caps)) || g.caps == nullptr)
		{
			fail("NGX %s capability parameters unavailable", api);
			return false;
		}
		int available = 0, init_result = 0;
		get_i(g.caps, "DLSSNR.Available", &available);
		get_i(g.caps, "DLSSNR.FeatureInitResult", &init_result);
		if (available != 1)
		{
			fail("DLSS NR unavailable on %s (FeatureInitResult 0x%08X). Put nvngx_dlssnr.dll next to ffxiv_dx11.exe.", api, static_cast<unsigned int>(init_result));
			return false;
		}
		if (!succeeded(g.alloc_params(&g.params)) || g.params == nullptr)
		{
			fail("NGX %s parameter allocation failed", api);
			return false;
		}
		g.mask_blend_supported = forge::nr::snippet_info().mask_blend;
		g.ngx_ready = true;
		FORGE_LOG("DLSS NR: NGX %s ready, DLSSNR.Available=1", api);
		return true;
	}

	bool init_ngx_vk()
	{
		g.v.init = reinterpret_cast<ngxvk::PFN_Init_ProjectID_Ext>(forge::ngx_hook::core_proc("NVSDK_NGX_VULKAN_Init_ProjectID_Ext"));
		g.get_caps = reinterpret_cast<PFN_D3D12_GetParams>(forge::ngx_hook::core_proc("NVSDK_NGX_VULKAN_GetCapabilityParameters"));
		g.alloc_params = reinterpret_cast<PFN_D3D12_GetParams>(forge::ngx_hook::core_proc("NVSDK_NGX_VULKAN_AllocateParameters"));
		g.v.create = reinterpret_cast<ngxvk::PFN_CreateFeature1>(forge::ngx_hook::core_proc("NVSDK_NGX_VULKAN_CreateFeature1"));
		g.v.evaluate = reinterpret_cast<ngxvk::PFN_EvaluateFeature>(forge::ngx_hook::core_proc("NVSDK_NGX_VULKAN_EvaluateFeature"));
		g.release_feature = reinterpret_cast<PFN_D3D12_ReleaseFeature>(forge::ngx_hook::core_proc("NVSDK_NGX_VULKAN_ReleaseFeature"));
		if (g.v.init == nullptr || g.get_caps == nullptr || g.alloc_params == nullptr || g.v.create == nullptr || g.v.evaluate == nullptr || g.release_feature == nullptr)
		{
			fail("the NGX core exports no Vulkan entry points");
			return false;
		}
		forge::nr::sliders::attach_vulkan(g.v.instance, g.v.dev, g.v.mem_props, g.v.gipa, g.v.gdpa);
		const feature_common_info *info = ngx_info();
		const Result r = g.v.init("a0f57b54-1daf-4934-90ae-c4035c19df04", 0, "1.0", g_dir, g.v.instance, g.v.pd, g.v.dev,
			forge::nr::sliders::wrapped_gipa(), forge::nr::sliders::wrapped_gdpa(), sdk_version_api, info);
		if (!succeeded(r))
		{
			fail("NGX Vulkan init failed (0x%08X). Set FORGE_NR_BACKEND=d3d12 to use D3D12.", r);
			return false;
		}
		return finish_ngx_init("Vulkan");
	}

	bool init_ngx()
	{
		if (g.v.on)
			return init_ngx_vk();
		g.init = reinterpret_cast<PFN_D3D12_Init_ProjectID>(forge::ngx_hook::core_proc("NVSDK_NGX_D3D12_Init_ProjectID"));
		g.get_caps = reinterpret_cast<PFN_D3D12_GetParams>(forge::ngx_hook::core_proc("NVSDK_NGX_D3D12_GetCapabilityParameters"));
		g.alloc_params = reinterpret_cast<PFN_D3D12_GetParams>(forge::ngx_hook::core_proc("NVSDK_NGX_D3D12_AllocateParameters"));
		g.create = reinterpret_cast<PFN_D3D12_CreateFeature>(forge::ngx_hook::core_proc("NVSDK_NGX_D3D12_CreateFeature"));
		g.evaluate = reinterpret_cast<PFN_D3D12_EvaluateFeature>(forge::ngx_hook::core_proc("NVSDK_NGX_D3D12_EvaluateFeature"));
		g.release_feature = reinterpret_cast<PFN_D3D12_ReleaseFeature>(forge::ngx_hook::core_proc("NVSDK_NGX_D3D12_ReleaseFeature"));
		if (g.init == nullptr || g.get_caps == nullptr || g.alloc_params == nullptr || g.create == nullptr || g.evaluate == nullptr || g.release_feature == nullptr)
		{
			fail("the NGX core exports no D3D12 entry points");
			return false;
		}

		const feature_common_info *info = ngx_info();
		const Result r = g.init("a0f57b54-1daf-4934-90ae-c4035c19df04", 0, "1.0", g_dir, g.dev12, sdk_version_api, info);
		if (!succeeded(r))
		{
			fail("NGX D3D12 init on the bridge device failed (0x%08X)", r);
			return false;
		}
		return finish_ngx_init("D3D12");
	}

	bool ensure_shaders()
	{
		if (g.shader_failed)
			return false;
		if (g.context_state != nullptr)
			return true;
		struct kernel { const unsigned char *code; size_t size; ID3D11ComputeShader **out; };
		const kernel kernels[] = {
			{ nr_pack_color, sizeof(nr_pack_color), &g.pack_color_cs },
			{ nr_pack_work, sizeof(nr_pack_work), &g.pack_work_cs },
			{ nr_pack_color_sdr, sizeof(nr_pack_color_sdr), &g.sdr.color },
			{ nr_pack_work_sdr, sizeof(nr_pack_work_sdr), &g.sdr.scaled },
			{ nr_pack_frame, sizeof(nr_pack_frame), &g.sdr.frame },
			{ nr_pack_frame_mask, sizeof(nr_pack_frame_mask), &g.sdr.frame_mask },
			{ nr_pack_color_sdr_unorm, sizeof(nr_pack_color_sdr_unorm), &g.sdr_unorm.color },
			{ nr_pack_work_sdr_unorm, sizeof(nr_pack_work_sdr_unorm), &g.sdr_unorm.scaled },
			{ nr_pack_frame_unorm, sizeof(nr_pack_frame_unorm), &g.sdr_unorm.frame },
			{ nr_pack_frame_mask_unorm, sizeof(nr_pack_frame_mask_unorm), &g.sdr_unorm.frame_mask },
			{ nr_pack_guides, sizeof(nr_pack_guides), &g.pack_guides_cs },
			{ nr_pack_guides_mask, sizeof(nr_pack_guides_mask), &g.pack_guides_mask_cs },
			{ nr_stats, sizeof(nr_stats), &g.stats_cs }
		};
		for (const kernel &k : kernels)
		{
			if (FAILED(g.dev11->CreateComputeShader(k.code, k.size, nullptr, k.out)))
			{
				release_device_objects();
				g.shader_failed = true;
				fail("input shader creation failed");
				return false;
			}
		}
		D3D11_BUFFER_DESC bd = {};
		bd.ByteWidth = sizeof(cb_data);
		bd.Usage = D3D11_USAGE_DEFAULT;
		bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		D3D11_RASTERIZER_DESC rd = {};
		rd.FillMode = D3D11_FILL_SOLID;
		rd.CullMode = D3D11_CULL_NONE;
		rd.DepthClipEnable = TRUE;
		ID3D11Device1 *device = nullptr;
		const D3D_FEATURE_LEVEL level = g.dev11->GetFeatureLevel();
		bool ok = SUCCEEDED(g.dev11->CreateBuffer(&bd, nullptr, &g.cb)) &&
			SUCCEEDED(g.dev11->CreatePixelShader(nr_resolve, sizeof(nr_resolve), nullptr, &g.resolve_ps)) &&
			SUCCEEDED(g.dev11->CreatePixelShader(nr_resolve_sdr_native, sizeof(nr_resolve_sdr_native), nullptr, &g.resolve_native_ps)) &&
			SUCCEEDED(g.dev11->CreatePixelShader(nr_resolve_sdr_scaled, sizeof(nr_resolve_sdr_scaled), nullptr, &g.resolve_scaled_ps)) &&
			SUCCEEDED(g.dev11->CreatePixelShader(nr_resolve_plain_native, sizeof(nr_resolve_plain_native), nullptr, &g.plain_native_ps)) &&
			SUCCEEDED(g.dev11->CreatePixelShader(nr_resolve_plain_scaled, sizeof(nr_resolve_plain_scaled), nullptr, &g.plain_scaled_ps)) &&
			SUCCEEDED(g.dev11->CreateVertexShader(nr_output_vs, sizeof(nr_output_vs), nullptr, &g.output_vs)) &&
			SUCCEEDED(g.dev11->CreateRasterizerState(&rd, &g.rasterizer)) &&
			SUCCEEDED(g.dev11->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void **>(&device)));
		ok = ok && SUCCEEDED(device->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, &g.context_state));
		safe_release(device);
		if (!ok)
		{
			release_device_objects();
			g.shader_failed = true;
			fail("output shaders or D3D11.1 context state could not be created");
			return false;
		}
		// These optional paths must never make the ordinary resolve unavailable.
		if (SUCCEEDED(g.dev11->CreateComputeShader(nr_capture_present, sizeof(nr_capture_present), nullptr, &g.capture_cs)))
		{
			g.dev11->CreateComputeShader(nr_pack_present_mask, sizeof(nr_pack_present_mask), nullptr, &g.present_mask_cs);
			if (typed_access(g.dev11, DXGI_FORMAT_R8_UINT, D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE))
				g.dev11->CreateComputeShader(nr_spill_present, sizeof(nr_spill_present), nullptr, &g.spill_cs);
		}
		D3D11_BLEND_DESC blend = {};
		blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
		if (SUCCEEDED(g.dev11->CreateBlendState(&blend, &g.rgb_only)))
		{
			g.dev11->CreatePixelShader(nr_resolve_rgb, sizeof(nr_resolve_rgb), nullptr, &g.rgb_ps);
			g.dev11->CreatePixelShader(nr_resolve_rgb_view, sizeof(nr_resolve_rgb_view), nullptr, &g.rgb_view_ps);
		}
		D3D11_FEATURE_DATA_D3D11_OPTIONS2 caps = {};
		if (SUCCEEDED(g.dev11->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS2, &caps, sizeof(caps))) && caps.TypedUAVLoadAdditionalFormats)
		{
			g.dev11->CreateComputeShader(nr_inplace, sizeof(nr_inplace), nullptr, &g.inplace_cs);
			g.dev11->CreateComputeShader(nr_inplace_scaled, sizeof(nr_inplace_scaled), nullptr, &g.inplace_scaled_cs);
			g.dev11->CreateComputeShader(nr_inplace_plain_scaled, sizeof(nr_inplace_plain_scaled), nullptr, &g.inplace_plain_scaled_cs);
		}
		return true;
	}

	bool ensure_shared(shared_tex &t, unsigned int w, unsigned int h, DXGI_FORMAT fmt, const char *what)
	{
		if (t.t11 != nullptr && t.w == w && t.h == h && t.fmt == fmt)
			return true;
		if (t.t11 != nullptr && !wait_idle())
			return false;
		if (&t == &g.mask) g.uniform_mask = false;
		release_shared_tex(t);
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = w;
		td.Height = h;
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.Format = fmt;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
		// The log names the first step that fails and gives its HRESULT
		const char *step = g.v.on ? "Vulkan image" : "CreateTexture2D";
		HRESULT hr = g.v.on ? (vk_create_tex(t, w, h, fmt) ? S_OK : E_FAIL) : g.dev11->CreateTexture2D(&td, nullptr, &t.t11);
		const auto next = [&](const char *name) { step = SUCCEEDED(hr) ? name : step; return SUCCEEDED(hr); };
		if (next("CreateShaderResourceView"))
			hr = g.dev11->CreateShaderResourceView(t.t11, nullptr, &t.srv);
		if (next("CreateUnorderedAccessView"))
			hr = g.dev11->CreateUnorderedAccessView(t.t11, nullptr, &t.uav);
		if (g.v.on && next("IDXGIVkInteropSurface"))
		{
			// Let DXVK track the first transition of the imported image. Its
			// immediate context submits this before NGX in vk_submit().
			dxvk_interop::IDXGIVkInteropSurface *surface = nullptr;
			hr = t.t11->QueryInterface(dxvk_interop::iid_surface, reinterpret_cast<void **>(&surface));
			if (SUCCEEDED(hr))
			{
				g.v.interop->TransitionSurfaceLayout(surface, &vk_color_range, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
				surface->Release();
			}
		}
		if (!g.v.on)
		{
			HANDLE handle = nullptr;
			IDXGIResource1 *res = nullptr;
			if (next("IDXGIResource1"))
				hr = t.t11->QueryInterface(__uuidof(IDXGIResource1), reinterpret_cast<void **>(&res));
			if (next("CreateSharedHandle"))
				hr = res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle);
			if (next("OpenSharedHandle"))
				hr = g.dev12->OpenSharedHandle(handle, __uuidof(ID3D12Resource), reinterpret_cast<void **>(&t.t12));
			safe_release(res);
			if (handle != nullptr)
				CloseHandle(handle);
		}
		if (FAILED(hr))
		{
			release_shared_tex(t);
			fail("shared %s texture %ux%u format %d: %s failed (0x%08lX)", what, w, h, static_cast<int>(fmt), step, static_cast<unsigned long>(hr));
			return false;
		}
		t.w = w;
		t.h = h;
		t.fmt = fmt;
		return true;
	}

	bool ensure_keep()
	{
		if (g.keep_srv) return true;
		const UINT w = g.stage_w, h = g.stage_h;
		const DXGI_FORMAT format = g.stage_format;
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = w;
		td.Height = h;
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.Format = format;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		if (FAILED(g.dev11->CreateTexture2D(&td, nullptr, &g.keep)) ||
			FAILED(g.dev11->CreateShaderResourceView(g.keep, nullptr, &g.keep_srv)))
		{
			release_stage_images();
			fail("frame copy %ux%u format %d could not be created", w, h, static_cast<int>(format));
			return false;
		}
		return true;
	}

	// Only the fallback and frame log need a separate, readable resolve target.
	bool ensure_output()
	{
		if (g.output_srv) return true;
		D3D11_TEXTURE2D_DESC td = {};
		g.keep->GetDesc(&td);
		td.BindFlags |= D3D11_BIND_RENDER_TARGET;
		if (FAILED(g.dev11->CreateTexture2D(&td, nullptr, &g.output)) ||
			FAILED(g.dev11->CreateRenderTargetView(g.output, nullptr, &g.output_rtv)) ||
			FAILED(g.dev11->CreateShaderResourceView(g.output, nullptr, &g.output_srv)))
		{
			release_output();
			fail("resolve target %ux%u format %d could not be created", td.Width, td.Height, static_cast<int>(td.Format));
			return false;
		}
		return true;
	}

	bool unorm_color(DXGI_FORMAT format)
	{
		return format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM ||
			format == DXGI_FORMAT_R10G10B10A2_UNORM;
	}

	void set_stage(const forge::nr::frame &f, DXGI_FORMAT format, forge::nr::stage position)
	{
		format = typed_uav_format(format);
		if (g.stage_format == format && g.stage_w == f.w && g.stage_h == f.h && g.position == position) return;
		release_stage_images();
		g.stage_w = f.w;
		g.stage_h = f.h;
		g.stage_format = format;
		g.position = position;
		g.typed_stage = g.inplace_cs && g.inplace_scaled_cs && typed_access(g.dev11, format,
			D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE);
	}

	stage_views &stage_views_for(ID3D11Resource *image, stage_views &local)
	{
		if (g.position == forge::nr::stage::present) return local;
		auto &a = g.stage_cache[0], &b = g.stage_cache[1];
		if (b.image == image) std::swap(a, b);
		if (a.image == image) return a;
		IDXGIResource *resource = nullptr;
		if (FAILED(image->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void **>(&resource)))) return local;
		DXGI_USAGE usage = 0;
		const bool cacheable = SUCCEEDED(resource->GetUsage(&usage)) && !(usage & DXGI_USAGE_BACK_BUFFER);
		resource->Release();
		if (!cacheable) return local;
		std::swap(a, b);
		a.release();
		return a;
	}

	// Source and destination are selected together. An in-place operation reads
	// the stage SRV only while packing; dispatch() unbinds it before any writes.
	struct resolve_target
	{
		stage_views local;
		ID3D11ShaderResourceView *source = nullptr;
		ID3D11RenderTargetView *direct = nullptr;
		ID3D11UnorderedAccessView *inplace = nullptr;
		ID3D11PixelShader *rgb = nullptr;
		bool skip = false;

		~resolve_target() { local.release(); }

		bool prepare(const forge::nr::frame &f, const D3D11_TEXTURE2D_DESC &desc, const cb_data &cb,
			bool pointwise, bool eyes, bool edits)
		{
			const bool unorm = unorm_color(g.stage_format);
			// UNORM needs no store. A float surface can quiet signalling NaNs.
			skip = !cb.modes[2] && unorm && !g.frame_log;
			const bool compatible = unorm || g.stage_format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
				g.stage_format == DXGI_FORMAT_R32G32B32A32_FLOAT;
			if (compatible && !g.frame_log && desc.ArraySize == 1 &&
				desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB &&
				f.image != f.depth && f.image != f.motion && (!eyes || f.image != g.eye_in->res))
			{
				auto &v = stage_views_for(f.image, local);
				const bool draw = !skip && (desc.BindFlags & D3D11_BIND_RENDER_TARGET) &&
					(!edits || (desc.Width == f.w && desc.Height == f.h));
				const bool native = cb.sizes[2] == f.w && cb.sizes[3] == f.h;
				// Full-size and larger answers can leave the original side of a wipe untouched.
				// Inspection uses the raw model or proxy even below the stage resolution.
				const bool full = cb.sizes[2] >= f.w && cb.sizes[3] >= f.h;
				const bool inspection = cb.modes[0] && cb.modes[1] && cb.modes[2] && cb.modes[3] != 1 &&
					!cb.mask_env[2] && !cb.mask_env[3];
				const bool roundtrip = !cb.modes[2] && g.stage_format == DXGI_FORMAT_R16G16B16A16_FLOAT;
				const bool compute = (pointwise || roundtrip) && g.typed_stage && (desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) &&
					(!edits || g.edits.inplace);
				auto *shader = native && !cb.modes[3] && (pointwise || cb.modes[1] == 2) ? g.rgb_ps : g.rgb_view_ps;
				const bool try_rgb = draw && !eyes && !edits && shader &&
					(inspection || (pointwise && full && (native || cb.modes[3] || !compute)));
				if ((skip || try_rgb || compute) && (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) && !v.srv)
				{
					D3D11_SHADER_RESOURCE_VIEW_DESC view = {};
					view.Format = g.stage_format;
					view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
					view.Texture2D.MipLevels = 1;
					g.dev11->CreateShaderResourceView(f.image, &view, &v.srv);
				}
				if (try_rgb && v.srv) direct = v.render_target(g.dev11, f.image, g.stage_format);
				if (direct) rgb = shader;
				if (!rgb && compute && v.srv)
				{
					if (!v.uav)
					{
						D3D11_UNORDERED_ACCESS_VIEW_DESC view = {};
						view.Format = g.stage_format;
						view.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
						g.dev11->CreateUnorderedAccessView(f.image, &view, &v.uav);
					}
					inplace = v.uav;
				}
				if (draw && !inplace && !(try_rgb && v.srv)) direct = v.render_target(g.dev11, f.image, g.stage_format);
				if (skip || rgb || inplace) source = v.srv;
				if (v.srv || v.rtv || v.uav) v.image = f.image;
			}
			if (source) release_snapshot();
			else if (!ensure_keep()) return false;
			if (!direct && !inplace && !skip) return ensure_output();
			release_output();
			return true;
		}
	};

	// Frame log: the probe texture, the probe's constant buffer and the read-back ring
	bool ensure_stats()
	{
		if (g.stats != nullptr)
			return true;
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = stats_cols;
		td.Height = stats_rows;
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.Format = DXGI_FORMAT_R32_FLOAT;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		const float zero[stats_rows * stats_cols] = {};
		const D3D11_SUBRESOURCE_DATA init = { zero, stats_cols * sizeof(float), 0 };
		D3D11_BUFFER_DESC bd = {};
		bd.ByteWidth = 64;
		bd.Usage = D3D11_USAGE_DEFAULT;
		bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		bool ok = SUCCEEDED(g.dev11->CreateTexture2D(&td, &init, &g.stats)) &&
			SUCCEEDED(g.dev11->CreateUnorderedAccessView(g.stats, nullptr, &g.stats_uav)) &&
			SUCCEEDED(g.dev11->CreateBuffer(&bd, nullptr, &g.stats_cb));
		td.Usage = D3D11_USAGE_STAGING;
		td.BindFlags = 0;
		td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		for (unsigned int k = 0; ok && k < stats_ring; ++k)
			ok = SUCCEEDED(g.dev11->CreateTexture2D(&td, nullptr, &g.stats_read[k]));
		if (!ok)
		{
			safe_release(g.stats_uav);
			safe_release(g.stats);
			safe_release(g.stats_cb);
			for (ID3D11Texture2D *&t : g.stats_read)
				safe_release(t);
			FORGE_LOG("frame log: probe textures could not be created");
			return false;
		}
		return true;
	}

	// Starts or stops the per-frame lines in the add-on's log
	void frame_log_switch(bool on)
	{
		if (on == g.frame_log)
			return;
		for (frame_record &r : g.records)
			r.pending = false;
		g.stats_done = g.stats_next;
		g.frame_log = on;
		QueryPerformanceCounter(&g.log_start);
		FORGE_LOG("frame log %s", on ? "on: frame ms stage(B/A/P) reset mode passes | motion px max | frame: game out stops abs |"
			" near band (character): game out stops share | chain stops abs" : "off");
	}

	// Writes the records that the GPU completed, oldest first, and returns at the first record in progress
	void harvest(ID3D11DeviceContext *ctx)
	{
		const auto stops = [](float a, float b) { return a > 0.0f && b > 0.0f ? std::log2(b / a) : 0.0f; };
		while (g.stats_done < g.stats_next)
		{
			const unsigned int slot = static_cast<unsigned int>(g.stats_done % stats_ring);
			frame_record &r = g.records[slot];
			if (r.pending)
			{
				D3D11_MAPPED_SUBRESOURCE m = {};
				const HRESULT hr = ctx->Map(g.stats_read[slot], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
				if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
					return;
				if (SUCCEEDED(hr))
				{
					float v[stats_rows][stats_cols];
					for (unsigned int y = 0; y < stats_rows; ++y)
						std::memcpy(v[y], static_cast<const uint8_t *>(m.pData) + static_cast<size_t>(y) * m.RowPitch, sizeof(v[y]));
					ctx->Unmap(g.stats_read[slot], 0);
					if (g.frame_log)
					{
						const float *ch = v[row_chain], *fr = v[row_frame], *mo = v[row_motion], *ne = v[row_near];
						FORGE_LOG("F %llu %.1f %c %u %u %u | %.1f %.1f | %.4f %.4f %+.3f %.3f | %.4f %.4f %+.3f %.2f | %+.3f %.3f",
							static_cast<unsigned long long>(r.frame), r.time_ms, r.stage, r.reset_bits, r.mode, r.passes,
							mo[0], mo[4], fr[0], fr[1], stops(fr[0], fr[1]), fr[3], ne[0], ne[1], stops(ne[0], ne[1]), ne[5],
							stops(ch[0], ch[1]), ch[3]);
					}
				}
				r.pending = false;
			}
			g.stats_done++;
		}
	}

	// Which developer-mask group each pixel of the mask belongs to (R8, 0 / 0.25 / 0.5), for the overlay
	bool ensure_groups(unsigned int w, unsigned int h)
	{
		if (g.groups != nullptr && g.groups_w == w && g.groups_h == h)
			return true;
		release_groups();
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = w;
		td.Height = h;
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.Format = DXGI_FORMAT_R8_UNORM;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		if (FAILED(g.dev11->CreateTexture2D(&td, nullptr, &g.groups)) ||
			FAILED(g.dev11->CreateShaderResourceView(g.groups, nullptr, &g.groups_srv)) ||
			FAILED(g.dev11->CreateUnorderedAccessView(g.groups, nullptr, &g.groups_uav)))
		{
			release_groups();
			fail("mask group texture %ux%u could not be created", w, h);
			return false;
		}
		g.groups_w = w;
		g.groups_h = h;
		return true;
	}

	// The probe picture (four floats per pixel) in the mask texture's format
	unsigned int mask_pixel_bytes(DXGI_FORMAT f)
	{
		switch (f)
		{
		case DXGI_FORMAT_R8_UNORM: return 1;
		case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R16_FLOAT: return 2;
		case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R8G8B8A8_UNORM: return 4;
		case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R32G32_FLOAT: return 8;
		default: return 0;
		}
	}

	void upload_probe_mask(ID3D11DeviceContext *ctx)
	{
		const unsigned int bpp = mask_pixel_bytes(g.probe_format);
		if (bpp == 0 || g.mask.t11 == nullptr)
			return;
		std::vector<uint8_t> bytes(static_cast<size_t>(g.probe_w) * g.probe_h * bpp);
		const auto unorm = [](float v) { v = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); return static_cast<uint8_t>(v * 255.0f + 0.5f); };
		for (size_t i = 0; i < static_cast<size_t>(g.probe_w) * g.probe_h; ++i)
		{
			const float *px = &g.probe_mask[i * 4];
			uint8_t *out = &bytes[i * bpp];
			switch (g.probe_format)
			{
			case DXGI_FORMAT_R8_UNORM: out[0] = unorm(px[0]); break;
			case DXGI_FORMAT_R8G8_UNORM: out[0] = unorm(px[0]); out[1] = unorm(px[1]); break;
			case DXGI_FORMAT_R8G8B8A8_UNORM: for (int k = 0; k < 4; ++k) out[k] = unorm(px[k]); break;
			case DXGI_FORMAT_R16_FLOAT: { const uint16_t h = to_half(px[0]); std::memcpy(out, &h, 2); break; }
			case DXGI_FORMAT_R16G16_FLOAT: { const uint16_t h[2] = { to_half(px[0]), to_half(px[1]) }; std::memcpy(out, h, 4); break; }
			case DXGI_FORMAT_R16G16B16A16_FLOAT: { const uint16_t h[4] = { to_half(px[0]), to_half(px[1]), to_half(px[2]), to_half(px[3]) }; std::memcpy(out, h, 8); break; }
			case DXGI_FORMAT_R32_FLOAT: std::memcpy(out, px, 4); break;
			case DXGI_FORMAT_R32G32_FLOAT: std::memcpy(out, px, 8); break;
			default: break;
			}
		}
		ctx->UpdateSubresource(g.mask.t11, 0, nullptr, bytes.data(), g.probe_w * bpp, 0);
		g.probe_dirty = false;
	}

	bool ensure_view(view_set &set, ID3D11Resource *res, const char *what)
	{
		++set.tick;
		view_cache *slot = &set.entry[0];
		for (view_cache &e : set.entry)
		{
			if (e.res == res && e.srv != nullptr)
			{
				e.used = set.tick;
				set.current = &e;
				return true;
			}
			if (e.used < slot->used)
				slot = &e;
		}
		view_cache &v = *slot;
		v.release();
		set.current = nullptr;
		ID3D11Texture2D *tex = nullptr;
		if (res == nullptr || FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&tex))))
		{
			set_reason("the game's %s is not a 2D texture", what);
			return false;
		}
		D3D11_TEXTURE2D_DESC d;
		tex->GetDesc(&d);
		bool seen = false;
		for (const void *r : set.seen)
			seen |= r == res;
		if (!seen)
		{
			set.seen[set.seen_next++ % 8] = res;
			FORGE_LOG("DLSS NR input: %s %ux%u format %d bind 0x%X samples %u", what, d.Width, d.Height, static_cast<int>(d.Format), d.BindFlags, d.SampleDesc.Count);
		}
		D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
		sd.Format = readable_format(d.Format);
		sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		sd.Texture2D.MipLevels = 1;
		const bool ok = (d.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0 && d.SampleDesc.Count == 1 && d.ArraySize == 1 &&
			SUCCEEDED(g.dev11->CreateShaderResourceView(tex, &sd, &v.srv));
		tex->Release();
		if (!ok)
		{
			v.release();
			set_reason("views on the game's %s (format %d) could not be created", what, static_cast<int>(d.Format));
			return false;
		}
		v.res = res;
		v.res->AddRef();
		v.w = d.Width;
		v.h = d.Height;
		v.used = set.tick;
		set.current = &v;
		return true;
	}

	ID3D11ShaderResourceView *eye_view(const forge::nr::frame &f, const forge::nr::config &c, bool finite_jitter,
		cb_data &cb, const char *&issue)
	{
		if (!c.needs_eye_mask())
		{
			if (g.eye_in.current)
			{
				g.eye_in.release();
				forge::nr::clear_eye_targets();
			}
			return nullptr;
		}
		if (!c.apply || c.debug_view) return nullptr;
		if (!finite_jitter || !f.serial || !f.guide_w || !f.guide_h)
		{
			issue = "missing frame or render dimensions";
			return nullptr;
		}

		AcquireSRWLockShared(&eye_lock);
		const auto layout = eye_channel;
		const auto serial = eye_serial;
		auto *normal = serial == f.serial ? eye_normal : nullptr;
		if (normal) normal->AddRef();
		ReleaseSRWLockShared(&eye_lock);
		if (!normal)
		{
			issue = !serial ? "waiting for an iris draw" : serial > f.serial ? "newer frame already drawn" :
				serial < f.serial ? "no iris draw this frame" : "iris render target unavailable";
			return nullptr;
		}
		const bool readable = ensure_view(g.eye_in, normal, "eye material");
		normal->Release();
		if (!readable)
		{
			issue = "iris render target unreadable";
			return nullptr;
		}
		if (f.depth_x >= g.eye_in->w || f.depth_y >= g.eye_in->h ||
			f.guide_w > g.eye_in->w - f.depth_x || f.guide_h > g.eye_in->h - f.depth_y)
		{
			issue = "iris target smaller than the render area";
			return nullptr;
		}
		cb.mask_depth[2] = c.show_eyes ? 2.0f : 1.0f - c.eye_intensity;
		cb.mask_depth[3] = layout == forge::nr::eye_layout::target1_red ? 1.0f : 0.0f;
		return g.eye_in->srv;
	}

	struct cs_state
	{
		ID3D11DeviceContext1 *context = nullptr;
		ID3DDeviceContextState *previous = nullptr;

		bool save(ID3D11DeviceContext *ctx)
		{
			if (FAILED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void **>(&context))))
				return false;
			// Our private state starts at defaults and restore() always clears it.
			context->SwapDeviceContextState(g.context_state, &previous);
			return true;
		}
		void restore()
		{
			if (context == nullptr) return;
			context->ClearState();
			context->SwapDeviceContextState(previous, nullptr);
			safe_release(previous);
			safe_release(context);
		}
		~cs_state() { restore(); }
	};

	// Each kernel owns a dense range starting at zero. Clear that same range
	// immediately so a later dispatch can bind an output as an input.
	template <size_t S, size_t U>
	void dispatch(ID3D11DeviceContext *ctx, ID3D11ComputeShader *cs, ID3D11ShaderResourceView *const (&srvs)[S],
		ID3D11UnorderedAccessView *const (&uavs)[U], unsigned int w, unsigned int h)
	{
		static_assert(U <= D3D11_PS_CS_UAV_REGISTER_COUNT && S <= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT);
		ctx->CSSetUnorderedAccessViews(0, U, uavs, nullptr);
		ctx->CSSetShaderResources(0, S, srvs);
		ctx->CSSetShader(cs, nullptr, 0);
		ctx->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
		ID3D11UnorderedAccessView *nu[U] = {};
		ID3D11ShaderResourceView *ns[S] = {};
		ctx->CSSetUnorderedAccessViews(0, U, nu, nullptr);
		ctx->CSSetShaderResources(0, S, ns);
	}

	bool save_prepared_guides()
	{
		if (!g_prepared) return true;
		D3D11_TEXTURE2D_DESC desc = {};
		g.depth.t11->GetDesc(&desc);
		if (!g_prepared->depth.ensure(g_prepared->device, desc, true)) return false;
		const bool compact = g.motion.t11 && g_prepared->metadata.motion == g.motion.t11;
		if (compact)
		{
			desc.Format = motion_format;
			if (!g_prepared->motion.ensure(g_prepared->device, desc, true)) return false;
		}
		ID3D11DeviceContext *ctx = nullptr;
		g_prepared->device->GetImmediateContext(&ctx);
		if (compact)
		{
			cs_state saved;
			if (!saved.save(ctx)) { ctx->Release(); return false; }
			cb_data cb = {};
			cb.sizes[0] = desc.Width;
			cb.sizes[1] = desc.Height;
			ctx->UpdateSubresource(g.cb, 0, nullptr, &cb, 0, 0);
			ctx->CSSetConstantBuffers(0, 1, &g.cb);
			dispatch(ctx, g.spill_cs, { g.depth.srv, g.motion.srv, g.motion_signs.srv },
				{ g_prepared->depth.uav, g_prepared->motion.uav }, desc.Width, desc.Height);
			g_prepared->metadata.motion = g_prepared->motion.image;
		}
		else ctx->CopyResource(g_prepared->depth.image, g.depth.t11);
		ctx->Release();
		g_prepared->metadata.depth = g_prepared->depth.image;
		g_prepared = nullptr;
		return true;
	}

	void pack_frame(const forge::nr::frame &f, const resolve_target &target, cb_data &cb,
		bool scaled, bool painted_mask, bool show_groups, bool prepared = false)
	{
		auto *source = target.source;
		if (!source)
		{
			const D3D11_BOX box = { f.x, f.y, 0, f.x + f.w, f.y + f.h, 1 };
			f.ctx->CopySubresourceRegion(g.keep, 0, 0, 0, 0, f.image, 0, &box);
			source = g.keep_srv;
			cb.rect[0] = cb.rect[1] = 0;
		}
		f.ctx->UpdateSubresource(g.cb, 0, nullptr, &cb, 0, 0);
		f.ctx->CSSetConstantBuffers(0, 1, &g.cb);

		// With both distance bands disabled every pixel has the environment
		// values and group zero. Repaint once on a change, including probe exit.
		const bool uniform = painted_mask && !cb.mask_near[2] && !cb.mask_far[2];
		const std::array<float, 2> values = { cb.mask_env[0], cb.mask_env[1] };
		const bool paint = painted_mask && (!uniform || !g.uniform_mask || values != g.uniform_values ||
			(show_groups && !g.uniform_groups));
		g.uniform_mask = uniform;
		g.uniform_groups = uniform && show_groups;
		g.uniform_values = values;

		const UINT w = cb.sizes[2], h = cb.sizes[3];
		auto *z = !prepared && f.depth ? g.depth_in->srv : nullptr;
		auto *mv = !prepared && f.motion ? g.motion_in->srv : nullptr;
		auto *depth = f.depth ? g.depth.uav : nullptr;
		auto *motion = f.motion ? g.motion.uav : nullptr;
		auto *groups = show_groups ? g.groups_uav : nullptr;
		const bool guides = z || mv || (paint && !prepared);
		const auto &sdr = unorm_color(g.stage_format) ? g.sdr_unorm : g.sdr;
		if (!scaled && !f.hdr && guides)
		{
			if (paint)
				dispatch(f.ctx, sdr.frame_mask, { z, mv, source }, { depth, motion, g.proxy.uav, g.mask.uav, groups }, w, h);
			else
				dispatch(f.ctx, sdr.frame, { z, mv, source }, { depth, motion, g.proxy.uav }, w, h);
			return;
		}
		auto *pack = f.hdr ? (scaled ? g.pack_work_cs : g.pack_color_cs) : (scaled ? sdr.scaled : sdr.color);
		dispatch(f.ctx, pack, { source }, { g.proxy.uav }, w, h);
		if (paint && prepared)
			dispatch(f.ctx, g.present_mask_cs, { g.depth.srv }, { g.mask.uav, groups }, w, h);
		else if (paint)
			dispatch(f.ctx, g.pack_guides_mask_cs, { z, mv }, { depth, motion, g.mask.uav, groups }, w, h);
		else if (guides)
			dispatch(f.ctx, g.pack_guides_cs, { z, mv }, { depth, motion }, w, h);
	}

	void resolve_frame(const forge::nr::frame &f, const resolve_target &target, cb_data &cb,
		ID3D11ShaderResourceView *model, ID3D11ShaderResourceView *eyes, bool normal_sdr,
		bool scaled, bool use_edits, bool reproject, unsigned int ran)
	{
		auto *ctx = f.ctx;
		auto &edits = g.edits;
		const UINT write = edits.read ^ 1;
		const UINT x = target.direct || target.inplace ? f.x : 0;
		const UINT y = target.direct || target.inplace ? f.y : 0;
		// A copied input has local coordinates even when rendering directly
		// into an offset viewport. Update the origin together with late resets.
		if (cb.rect[0] != x || cb.rect[1] != y || (cb.encoding[3] && !reproject) || (cb.mask_env[3] && ran <= 1))
		{
			cb.rect[0] = x;
			cb.rect[1] = y;
			if (!reproject) cb.encoding[3] = 0.0f;
			if (ran <= 1) cb.mask_env[3] = 0.0f;
			ctx->UpdateSubresource(g.cb, 0, nullptr, &cb, 0, 0);
		}
		ID3D11ShaderResourceView *views[] = { g.keep_srv, model, g.proxy.srv,
			cb.mask_env[2] ? g.groups_srv : nullptr, cb.mask_env[3] ? g.model[1].srv : nullptr, eyes };
		ID3D11ShaderResourceView *guides[] = { use_edits ? g.depth_in->srv : nullptr, use_edits ? g.motion_in->srv : nullptr,
			reproject ? edits.edit[edits.read].srv : nullptr, reproject ? edits.depth[edits.read].srv : nullptr };
		if (target.inplace)
		{
			if (use_edits)
			{
				ctx->CSSetSamplers(0, 1, &edits.sampler);
				ctx->CSSetShaderResources(6, ARRAYSIZE(guides), guides);
				auto *cs = scaled ? edits.inplace_scaled : edits.inplace;
				dispatch(ctx, cs, views, { target.inplace, edits.edit[write].uav, edits.depth[write].uav }, f.w, f.h);
				ID3D11ShaderResourceView *empty[ARRAYSIZE(guides)] = {};
				ctx->CSSetShaderResources(6, ARRAYSIZE(empty), empty);
			}
			else
			{
				auto *cs = g.inplace_cs;
				if (scaled && cb.modes[2])
					cs = !eyes && g.inplace_plain_scaled_cs ? g.inplace_plain_scaled_cs : g.inplace_scaled_cs;
				dispatch(ctx, cs, views, { target.inplace }, f.w, f.h);
			}
		}
		else
		{
			ID3D11RenderTargetView *targets[] = { target.direct ? target.direct : g.output_rtv,
				edits.edit[write].rtv, edits.depth[write].rtv };
			auto *ps = g.resolve_ps;
			if (use_edits)
			{
				ps = scaled ? edits.scaled_shader : edits.shader;
				ctx->PSSetShaderResources(6, ARRAYSIZE(guides), guides);
				ctx->PSSetSamplers(0, 1, &edits.sampler);
			}
			else if (target.rgb)
			{
				ps = target.rgb;
				ctx->OMSetBlendState(g.rgb_only, nullptr, ~0u);
			}
			else if (normal_sdr)
			{
				if (eyes) ps = scaled ? g.resolve_scaled_ps : g.resolve_native_ps;
				else ps = scaled ? g.plain_scaled_ps : g.plain_native_ps;
			}
			const D3D11_VIEWPORT viewport = { float(x), float(y), float(f.w), float(f.h), 0.0f, 1.0f };
			ctx->OMSetRenderTargets(use_edits ? ARRAYSIZE(targets) : 1, targets, nullptr);
			ctx->RSSetState(g.rasterizer);
			ctx->RSSetViewports(1, &viewport);
			ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx->VSSetShader(g.output_vs, nullptr, 0);
			ctx->PSSetShader(ps, nullptr, 0);
			ctx->PSSetConstantBuffers(0, 1, &g.cb);
			ctx->PSSetShaderResources(0, ARRAYSIZE(views), views);
			ctx->Draw(3, 0);
			ctx->OMSetRenderTargets(0, nullptr, nullptr);
			ID3D11ShaderResourceView *empty[ARRAYSIZE(views) + ARRAYSIZE(guides)] = {};
			ctx->PSSetShaderResources(0, use_edits ? ARRAYSIZE(empty) : ARRAYSIZE(views), empty);
			if (!target.direct) ctx->CopySubresourceRegion(f.image, 0, f.x, f.y, 0, g.output, 0, nullptr);
		}
		if (use_edits)
		{
			edits.read = write;
			edits.passes = ran;
			edits.inverted = f.depth_inverted;
		}
	}

	void write_tuning(Parameter *p, const forge::nr::tuning &t)
	{
		set_f(p, "DLSSNR.Intensity", t.intensity);
		set_ui(p, "DLSSNR.Style", t.style);
		set_f(p, "DLSSNR.LocalStructureStrength", t.structure);
		set_f(p, "DLSSNR.LocalToneStrength", t.tone);
		set_f(p, "DLSSNR.SkinStructureStrength", t.skin);
		set_ui(p, "DLSSNR.UseAutoMask", t.auto_mask ? 1u : 0u);
	}

	// The control mask (an ID3D12Resource or NGX Vulkan resource, nullptr for none) and how it meets the
	// automask. Both are read at every evaluate; the snippet resets its history when the blend mode changes
	// and switches the automask off while a mask comes with blend mode 0.
	void write_mask_params(Parameter *p, void *mask, unsigned int mw, unsigned int mh, unsigned int blend)
	{
		set_ptr(p, "DLSSNR.ControlMask", mask);
		set_ui(p, "DLSSNR.ControlMaskSubrectBaseX", 0);
		set_ui(p, "DLSSNR.ControlMaskSubrectBaseY", 0);
		set_ui(p, "DLSSNR.ControlMaskSubrectWidth", mask != nullptr ? mw : 0u);
		set_ui(p, "DLSSNR.ControlMaskSubrectHeight", mask != nullptr ? mh : 0u);
		set_ui(p, "DLSSNR.MaskBlendMode", blend > 3 ? 0u : blend);
	}

	// Only the preset (network weight set) is fixed at feature creation; every other control is read per evaluate.
	forge::nr::tuning evaluate_tuning(const forge::nr::tuning &built, const forge::nr::tuning &now)
	{
		forge::nr::tuning t = now;
		if (!g.probe)
			t.preset = built.preset;
		return t;
	}

	bool needs_rebuild(const forge::nr::tuning &built, const forge::nr::tuning &want)
	{
		return !g.probe && built.preset != want.preset;
	}

	// Submits `g.list` (recorded and closed) after the D3D11 work up to `after`, returns the value it signals
	uint64_t submit(uint64_t after)
	{
		if (FAILED(g.queue->Wait(g.fence12, after)))
			return 0;
		ID3D12CommandList *lists[] = { g.list };
		g.queue->ExecuteCommandLists(1, lists);
		if (FAILED(g.queue->Signal(g.fence12, ++g.fence_value)))
			return 0;
		return g.fence_value;
	}

	// Builds the feature for one pass on its own submission and waits for it, so the first evaluate never
	// shares a command list with the creation
	bool create_pass(unsigned int i, unsigned int w, unsigned int h, const forge::nr::tuning &t)
	{
		if (g.pass[i].handle != nullptr && !wait_idle())
			return false;
		release_pass(i);
		set_ui(g.params, "DLSSNR.Enabled", 1);
		set_ui(g.params, "DLSSNR.Width", w);
		set_ui(g.params, "DLSSNR.Height", h);
		set_ui(g.params, name::creation_node_mask, 1);
		set_ui(g.params, name::visibility_node_mask, 1);
		set_ui(g.params, "DLSSNR.Hint.Render.Preset", t.preset);
		set_ui(g.params, "DLSSNR.UICorrection", 0); // the frame carries no UI yet
		write_tuning(g.params, t);

		const unsigned int s = g.slot;
		g_last_network[0] = 0;
		Handle *h_new = nullptr;
		Result r = result_fail;
		if (g.v.on)
		{
			if (!vk_slot_ready(s, 5000))
			{
				fail("DXVK's queue stopped responding");
				return false;
			}
			vk_begin(s);
			r = g.v.create(g.v.dev, g.v.cmd[s], feature_nr, g.params, &h_new);
			g.v.end(g.v.cmd[s]);
			g.slot = (s + 1) % ring;
			if (!vk_submit(s) || !vk_slot_ready(s, 10000))
			{
				if (succeeded(r))
					g.pending_release = h_new;
				fail("DLSS NR creation did not finish on the GPU");
				return false;
			}
		}
		else
		{
			if (!wait_value(g.alloc_done[s], 5000))
			{
				fail("the D3D12 queue stopped responding");
				return false;
			}
			g.alloc[s]->Reset();
			g.list->Reset(g.alloc[s], nullptr);
			r = g.create(g.list, feature_nr, g.params, &h_new);
			g.list->Close();
			const uint64_t done = submit(g.fence_value);
			g.alloc_done[s] = done;
			g.slot = (s + 1) % ring;
			if (done == 0 || !wait_value(done, 10000))
			{
				if (succeeded(r))
					g.pending_release = h_new;
				fail("DLSS NR creation did not finish on the GPU");
				return false;
			}
		}
		AcquireSRWLockExclusive(&g.lock);
		g.st.creates++;
		g.st.last_result = r;
		ReleaseSRWLockExclusive(&g.lock);
		if (!succeeded(r) || h_new == nullptr)
		{
			fail("DLSS NR feature creation failed (0x%08X) at %ux%u, pass %u, preset %u", r, w, h, i + 1, t.preset);
			return false;
		}
		pass_feature &p = g.pass[i];
		p.handle = h_new;
		p.built = t;
		p.evaluated = t;
		p.pending = t;
		p.pending_since = GetTickCount64();
		p.reset = true;
		std::memcpy(p.network, g_last_network, sizeof(p.network));
		if (p.network[0] == 0)
		{
			// The snippet names the network only at verbose NGX logging; the file's table gives the same name
			const forge::nr::dll_info d = forge::nr::snippet_info();
			for (unsigned int k = 0; k < d.count; ++k)
				if (d.table && d.networks[k].preset == static_cast<int>(t.preset))
					snprintf(p.network, sizeof(p.network), "%s", d.networks[k].name);
		}
		publish_pass(i);
		FORGE_LOG("DLSS NR pass %u: %ux%u preset %u style %u intensity %.2f structure %.2f tone %.2f skin %.2f mask %d -> %s",
			i + 1, w, h, t.preset, t.style, t.intensity, t.structure, t.tone, t.skin, t.auto_mask ? 1 : 0, p.network[0] ? p.network : (t.preset == 0 ? "the DLL's default" : "(not in the DLL's table)"));
		return true;
	}

	struct transitions
	{
		D3D12_RESOURCE_BARRIER batch[6]; // proxy, depth, motion, mask, two model images
		UINT count = 0;

		void add(ID3D12Resource *r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
		{
			if (!r || from == to) return;
			if (count == ARRAYSIZE(batch)) flush();
			auto &b = batch[count++];
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
			b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };
		}

		void flush()
		{
			if (count) g.list->ResourceBarrier(count, batch);
			count = 0;
		}
	};

	void read_timing(unsigned int s)
	{
		if (g.query_done[s] == 0 || g.fence12->GetCompletedValue() < g.query_done[s] || g.query_readback == nullptr || g.ts_freq == 0)
			return;
		void *mapped = nullptr;
		D3D12_RANGE range = { sizeof(uint64_t) * 2 * s, sizeof(uint64_t) * 2 * (s + 1) };
		if (SUCCEEDED(g.query_readback->Map(0, &range, &mapped)))
		{
			const auto *ts = static_cast<const uint64_t *>(mapped) + 2 * s;
			if (ts[1] > ts[0])
			{
				const double ms = 1000.0 * static_cast<double>(ts[1] - ts[0]) / static_cast<double>(g.ts_freq);
				g.gpu_ms = g.gpu_ms < 0.0 ? ms : g.gpu_ms * 0.9 + ms * 0.1;
			}
			D3D12_RANGE none = { 0, 0 };
			g.query_readback->Unmap(0, &none);
		}
		g.query_done[s] = 0;
	}

	// The per-evaluate parameters of one pass; the resources are ID3D12Resource pointers or NGX Vulkan resources
	void write_pass_params(Parameter *p, void *color, void *depth, void *mvec, void *output, unsigned int ww, unsigned int wh,
		const forge::nr::frame &f, bool reset, float mv_x, float mv_y)
	{
		set_ptr(p, "DLSSNR.Color", color);
		set_ptr(p, "DLSSNR.Depth", depth);
		set_ptr(p, "DLSSNR.MVec", mvec);
		set_ptr(p, "DLSSNR.Output", output);
		set_ui(p, "DLSSNR.Enabled", 1);
		set_ui(p, "DLSSNR.Width", ww);
		set_ui(p, "DLSSNR.Height", wh);
		set_ui(p, "DLSSNR.DepthInverted", f.depth_inverted ? 1u : 0u);
		set_ui(p, "DLSSNR.Reset", reset ? 1u : 0u);
		set_ui(p, "DLSSNR.ColorSubrectBaseX", 0);
		set_ui(p, "DLSSNR.ColorSubrectBaseY", 0);
		set_ui(p, "DLSSNR.ColorSubrectWidth", ww);
		set_ui(p, "DLSSNR.ColorSubrectHeight", wh);
		set_ui(p, "DLSSNR.OutputSubrectBaseX", 0);
		set_ui(p, "DLSSNR.OutputSubrectBaseY", 0);
		set_ui(p, "DLSSNR.OutputSubrectWidth", ww);
		set_ui(p, "DLSSNR.OutputSubrectHeight", wh);
		set_ui(p, "DLSSNR.DepthSubrectBaseX", 0);
		set_ui(p, "DLSSNR.DepthSubrectBaseY", 0);
		set_ui(p, "DLSSNR.DepthSubrectWidth", depth ? ww : 0);
		set_ui(p, "DLSSNR.DepthSubrectHeight", depth ? wh : 0);
		set_ui(p, "DLSSNR.MVecSubrectBaseX", 0);
		set_ui(p, "DLSSNR.MVecSubrectBaseY", 0);
		set_ui(p, "DLSSNR.MVecSubrectWidth", mvec ? ww : 0);
		set_ui(p, "DLSSNR.MVecSubrectHeight", mvec ? wh : 0);
		set_f(p, "DLSSNR.MVecScaleX", mv_x);
		set_f(p, "DLSSNR.MVecScaleY", mv_y);
	}

	void fill_cb(cb_data &cb, const forge::nr::frame &f, const forge::nr::config &c, unsigned int ww, unsigned int wh, bool show_groups, bool show_estimate)
	{
		const auto clamp = [](float v, float lo, float hi, float d) { return std::isfinite(v) ? (v < lo ? lo : (v > hi ? hi : v)) : d; };
		cb = {};
		cb.rect[0] = f.x;
		cb.rect[1] = f.y;
		cb.rect[2] = f.w;
		cb.rect[3] = f.h;
		cb.guides[0] = f.depth_x;
		cb.guides[1] = f.depth_y;
		cb.guides[2] = f.motion_x;
		cb.guides[3] = f.motion_y;
		cb.sizes[0] = f.guide_w;
		cb.sizes[1] = f.guide_h;
		cb.sizes[2] = ww;
		cb.sizes[3] = wh;
		cb.motion_size[0] = f.motion_w;
		cb.motion_size[1] = f.motion_h;
		cb.motion_size[2] = f.motion != nullptr ? 1u : 0u;
		cb.motion_size[3] = f.depth != nullptr ? 1u : 0u;
		cb.encoding[0] = clamp(c.paper_white, 0.01f, 4096.0f, 1.0f);
		cb.encoding[1] = forge::nr::motion_to_uv(f.mv_scale_x, f.motion_w);
		cb.encoding[2] = forge::nr::motion_to_uv(f.mv_scale_y, f.motion_h);
		cb.modes[0] = f.hdr ? 0u : 1u;
		cb.modes[1] = static_cast<uint32_t>(c.debug_view < 0 || c.debug_view > 3 ? 0 : c.debug_view);
		cb.modes[2] = c.apply ? 1u : 0u;
		cb.modes[3] = static_cast<uint32_t>(c.compare < 0 || c.compare > 2 ? 0 : c.compare);
		cb.compare[0] = clamp(c.split, 0.0f, 1.0f, 0.5f);
		cb.compare[1] = c.swap ? 1.0f : 0.0f;
		const forge::nr::masking &m = c.mask;
		const auto group = [&](float *out, const forge::nr::mask_group &gr, float extra) {
			out[0] = clamp(gr.structure, 0.0f, 1.0f, 1.0f);
			out[1] = clamp(gr.tone, 0.0f, 1.0f, 1.0f);
			out[2] = gr.on ? 1.0f : 0.0f;
			out[3] = extra;
		};
		group(cb.mask_env, m.environment, 0.0f);
		cb.mask_env[2] = show_groups ? 1.0f : 0.0f;
		cb.mask_env[3] = show_estimate ? 1.0f : 0.0f;
		group(cb.mask_near, m.near_band, std::log2(clamp(m.near_end, 1.0f, 10000.0f, 20.0f)));
		group(cb.mask_far, m.far_band, std::log2(clamp(m.far_start, 1.0f, 10000.0f, 400.0f)));
		cb.mask_depth[0] = clamp(m.feather, 0.0f, 2.0f, 0.5f);
		cb.mask_depth[1] = f.depth_inverted ? 1.0f : 0.0f;
	}
}

void forge::nr::note_eye_draw(ID3D11DeviceContext *ctx, eye_layout layout, uint64_t serial)
{
	if (!ctx || layout == eye_layout::none) return;
	const unsigned slot = layout == eye_layout::target1_red ? 1 : 0;
	ID3D11RenderTargetView *targets[2] = {};
	ctx->OMGetRenderTargets(slot + 1, targets, nullptr);
	ID3D11Resource *resource = nullptr;
	D3D11_RENDER_TARGET_VIEW_DESC desc = {};
	if (targets[slot])
	{
		targets[slot]->GetDesc(&desc);
		if (desc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D && desc.Texture2D.MipSlice == 0)
			targets[slot]->GetResource(&resource);
	}
	for (auto *target : targets) safe_release(target);
	AcquireSRWLockExclusive(&eye_lock);
	const bool changed = eye_normal != resource || eye_channel != layout;
	std::swap(eye_normal, resource);
	eye_channel = layout;
	eye_serial = serial;
	ReleaseSRWLockExclusive(&eye_lock);
	safe_release(resource);
	if (changed)
	{
		static std::atomic<unsigned> logs { 0 };
		if (logs.fetch_add(1) < 12)
			FORGE_LOG("Iris draw: target %u.%s format %d view %d, evaluation %llu", slot, slot ? "r" : "a",
				static_cast<int>(desc.Format), static_cast<int>(desc.ViewDimension), static_cast<unsigned long long>(serial));
	}
}

void forge::nr::clear_eye_targets()
{
	AcquireSRWLockExclusive(&eye_lock);
	auto *old = std::exchange(eye_normal, nullptr);
	eye_serial = 0;
	eye_channel = eye_layout::none;
	ReleaseSRWLockExclusive(&eye_lock);
	safe_release(old);
}

bool forge::nr::run(const frame &in, const config &c)
{
	const bool previous_valid = g.history_valid;
	g.history_valid = false;
	if (in.ctx == nullptr || in.image == nullptr || in.w == 0 || in.h == 0)
		return false;
	if (g_retry.exchange(false))
	{
		if (!wait_idle())
			return false;
		AcquireSRWLockExclusive(&g.lock);
		g.st.failed = false;
		g.st.reason[0] = 0;
		ReleaseSRWLockExclusive(&g.lock);
		g.logged_reason[0] = 0;
		g.shader_failed = false;
		g.edits.release();
	}
	{
		AcquireSRWLockShared(&g.lock);
		const bool failed = g.st.failed;
		ReleaseSRWLockShared(&g.lock);
		if (failed)
			return false;
	}

	ID3D11Device *dev = nullptr;
	in.ctx->GetDevice(&dev);
	if (dev == nullptr)
		return false;
	if (g.dev11 != nullptr && g.dev11 != dev && !detach_d3d11())
	{
		dev->Release();
		return false;
	}
	if (!g.v.on && g.dev12 == nullptr && !create_bridge(dev, c.device == 1 ? 1 : 0))
	{
		dev->Release();
		return false;
	}
	if (g.dev11 == nullptr && !attach_d3d11(dev))
	{
		dev->Release();
		return false;
	}
	dev->Release();
	if (!g.ngx_ready && !init_ngx())
		return false;
	if (!ensure_shaders())
		return false;
	frame_log_switch(c.frame_log);
	if (!g.ready_published)
	{
		g.ready_published = true;
		AcquireSRWLockExclusive(&g.lock);
		g.st.ready = true;
		ReleaseSRWLockExclusive(&g.lock);
	}
	frame f = in;
	ID3D11Texture2D *image = nullptr;
	if (FAILED(f.image->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&image))))
		return false;
	D3D11_TEXTURE2D_DESC image_desc = {};
	image->GetDesc(&image_desc);
	image->Release();
	if (image_desc.SampleDesc.Count != 1 || f.x >= image_desc.Width || f.y >= image_desc.Height)
	{
		set_reason("DLSS 5 requires a single-sample image and an in-bounds rectangle");
		return false;
	}
	f.w = (std::min)(f.w, image_desc.Width - f.x);
	f.h = (std::min)(f.h, image_desc.Height - f.y);
	f.motion_w = f.motion_w != 0 ? f.motion_w : f.guide_w;
	f.motion_h = f.motion_h != 0 ? f.motion_h : f.guide_h;
	f.render_w = f.render_w != 0 ? f.render_w : f.motion_w;
	f.render_h = f.render_h != 0 ? f.render_h : f.motion_h;
	const bool finite_jitter = std::isfinite(f.jitter_x) && std::isfinite(f.jitter_y);
	if (!c.temporal || !std::isfinite(f.mv_scale_x) || !std::isfinite(f.mv_scale_y) || !finite_jitter ||
		f.motion_w == 0 || f.motion_h == 0 || f.render_w == 0 || f.render_h == 0)
		f.motion = nullptr;
	const std::array<float, 2> jitter = { motion_to_uv(f.jitter_x, f.render_w), motion_to_uv(f.jitter_y, f.render_h) };
	if (f.guide_w == 0 || f.guide_h == 0)
		f.depth = nullptr;
	// Either guide can be absent. Keep the logical grid for UV conversion and
	// track its readable footprint separately so a crop also resets history.
	const auto guide = [](view_set &views, ID3D11Resource *&resource, unsigned int x, unsigned int y,
		unsigned int w, unsigned int h, const char *name) -> std::array<unsigned int, 4> {
		if (resource && ensure_view(views, resource, name))
		{
			const auto area = guide_footprint(x, y, w, h, views->w, views->h);
			if (area[2]) return area;
		}
		resource = nullptr;
		return {};
	};
	// Never cache a D3D11 view of an externally owned model image. Only the
	// matching Present slot can point at these, on a complete one-to-one grid.
	const bool borrowed = g_prepared && f.depth == g.depth.t11;
	const bool compact = borrowed && f.motion && f.motion == g.motion.t11;
	const auto depth_rect = borrowed ? guide_footprint(0, 0, f.guide_w, f.guide_h, g.depth.w, g.depth.h) :
		guide(g.depth_in, f.depth, f.depth_x, f.depth_y, f.guide_w, f.guide_h, "depth");
	const auto motion_rect = compact ? guide_footprint(0, 0, f.motion_w, f.motion_h, g.motion.w, g.motion.h) :
		guide(g.motion_in, f.motion, f.motion_x, f.motion_y, f.motion_w, f.motion_h, "motion vectors");
	const auto save_capture = [&]() {
		auto *slot = g_prepared;
		if (!save_prepared_guides())
		{
			set_reason("could not preserve Present guides before reusing the model images");
			return false;
		}
		if (!borrowed) return true;
		if (compact)
		{
			f.motion = slot->metadata.motion;
			if (!ensure_view(g.motion_in, f.motion, "saved motion")) return false;
		}
		f.depth = slot->metadata.depth;
		return ensure_view(g.depth_in, f.depth, "saved depth");
	};

	// Working size of the model. A new size applies after it holds for half a second, so a slider drag rebuilds one time.
	const ULONGLONG now = GetTickCount64();
	bool rebuilding = false;
	float scale = std::isfinite(c.work_scale) ? c.work_scale : 1.0f;
	scale = scale < 0.25f ? 0.25f : (scale > 2.0f ? 2.0f : scale);
	unsigned int ww = static_cast<unsigned int>(f.w * scale + 0.5f), wh = static_cast<unsigned int>(f.h * scale + 0.5f);
	ww = ww < 64 ? 64 : ww;
	wh = wh < 64 ? 64 : wh;
	if (ww != g.size_w || wh != g.size_h)
	{
		g.size_w = ww;
		g.size_h = wh;
		g.size_since = now;
	}
	if (g.pass[0].handle != nullptr && (ww != g.feature_w || wh != g.feature_h) && now - g.size_since < settle_ms)
	{
		ww = g.feature_w;
		wh = g.feature_h;
		rebuilding = true;
	}
	const bool scaled = ww != f.w || wh != f.h;
	// Check the actual settled work size before retiring or reusing the images.
	// A different evaluation or a new grid needs the original slot.
	if (g_prepared && (!borrowed || (f.motion && g_prepared->metadata.motion != f.motion) || g.depth.w != ww || g.depth.h != wh ||
		c.selected_stage() != stage::present || (c.mask.enabled && !g.present_mask_cs)))
	{
		if (!save_capture()) return false;
	}
	if (g.feature_w != ww || g.feature_h != wh)
	{
		if (g.feature_w != 0 && !wait_idle())
			return false;
		release_features();
		release_model_images();
		g.feature_w = ww;
		g.feature_h = wh;
	}

	const bool probe_mask = !g.probe_mask.empty();
	const bool mask_on = c.mask.enabled || probe_mask;
	const unsigned int blend = c.mask.blend_mode(g.mask_blend_supported);
	// With a mask and blend 0 the DLL ignores both automask and skin. A preview
	// would compare identical outputs and silently replace the user's later passes.
	const tuning first = c.resolve(0);
	const bool estimate = c.show_automask && first.auto_mask && first.intensity > 0.0f && (!mask_on || blend != 0);
	const auto want_tuning = [&](unsigned int i) {
		tuning t = i == 0 || estimate ? first : c.resolve(i);
		if (estimate && i == 1)
		{
			const float skin = t.skin < 0.0f ? t.structure : t.skin;
			t.skin = skin > 0.5f ? 0.0f : 1.0f;
		}
		return t;
	};

	// Features: pass 1 always, and at most one more pass feature for each frame. A creation value applies after it
	// holds for half a second.
	const unsigned int want = estimate ? 2 : c.pass_count();
	// Retire the unused tail and any associated images under one drain.
	const bool drop_second = want == 1 && g.model[1].t11;
	const bool drop_mask = !mask_on && g.mask.t11;
	bool retire = drop_second || drop_mask;
	for (unsigned int i = want; !retire && i < max_passes; ++i)
		retire = g.pass[i].handle != nullptr;
	if (retire)
	{
		if (!wait_idle()) return false;
		for (unsigned int i = want; i < max_passes; ++i)
			if (g.pass[i].handle) release_pass(i);
		if (drop_second) release_shared_tex(g.model[1]);
		if (drop_mask) release_shared_tex(g.mask);
	}
	bool created_this_frame = false;
	for (unsigned int i = 0; i < want; ++i)
	{
		pass_feature &p = g.pass[i];
		const tuning t = want_tuning(i);
		if (!g.probe && t.preset != p.pending.preset)
			p.pending_since = now;
		p.pending = t;
		const bool missing = p.handle == nullptr;
		const bool stale = !missing && needs_rebuild(p.built, t);
		if (!missing && !stale)
			continue;
		if (stale && now - p.pending_since < settle_ms)
		{
			rebuilding = true;
			continue;
		}
		if (created_this_frame && i > 0)
		{
			rebuilding = true;
			continue;
		}
		if (!create_pass(i, ww, wh, t))
			return false;
		created_this_frame = true;
	}
	unsigned int passes = 0;
	while (passes < want && g.pass[passes].handle != nullptr)
		++passes;
	if (passes == 0)
		return false;
	// A pending rebuild can leave the second feature on a different network.
	// Compare only a matched pair, starting both histories on the same frame.
	if (estimate && passes > 1 && g.pass[0].built.preset != g.pass[1].built.preset)
		passes = 1;
	const bool preview = estimate && passes > 1;

	// The control mask: the probe picture when the test hook set one, otherwise painted at the working size
	const unsigned int mw = probe_mask ? g.probe_w : ww, mh = probe_mask ? g.probe_h : wh;
	const DXGI_FORMAT mf = probe_mask ? g.probe_format : mask_format;
	const bool show_groups = mask_on && !probe_mask && c.mask.show;
	if (!ensure_shared(g.proxy, ww, wh, DXGI_FORMAT_R16G16B16A16_FLOAT, "model input") ||
		!ensure_shared(g.model[0], ww, wh, DXGI_FORMAT_R16G16B16A16_FLOAT, "model output") ||
		(passes > 1 && !ensure_shared(g.model[1], ww, wh, DXGI_FORMAT_R16G16B16A16_FLOAT, "second model output")) ||
		(f.depth != nullptr && !ensure_shared(g.depth, ww, wh, DXGI_FORMAT_R32_FLOAT, "depth")) ||
		(f.motion != nullptr && !ensure_shared(g.motion, ww, wh, motion_format, "motion vector")) ||
		(mask_on && !ensure_shared(g.mask, mw, mh, mf, "control mask")) ||
		(show_groups && !ensure_groups(ww, wh)))
		return false;
	if (!show_groups && g.groups) release_groups();
	if (mask_on && !g.mask_logged)
	{
		g.mask_logged = true;
		FORGE_LOG("DLSS NR: control mask %ux%u format %d (%s), blend mode %u", mw, mh, static_cast<int>(mf), probe_mask ? "probe picture" : "painted", blend);
	}
	if (!mask_on)
		g.mask_logged = false;

	// 1. Game context: pack the frame, depth, vectors and optional painted mask.
	cb_data cb;
	fill_cb(cb, f, c, ww, wh, show_groups, preview);
	cb.set_guide_limits(depth_rect[2], depth_rect[3], motion_rect[2], motion_rect[3]);
	history_key key;
	key.source = reinterpret_cast<uintptr_t>(f.source);
	key.context = reinterpret_cast<uintptr_t>(f.ctx);
	key.image = { f.x, f.y, f.w, f.h };
	key.depth = depth_rect;
	key.motion = motion_rect;
	key.render = { f.render_w, f.render_h };
	key.motion_low_res = f.motion_low_res;
	key.motion_jittered = f.motion_jittered;
	key.motion_scale = { cb.encoding[1], cb.encoding[2] };
	key.format = static_cast<unsigned int>(typed_uav_format(image_desc.Format));
	key.position = c.selected_stage();
	key.hdr = f.hdr;
	key.white = f.hdr ? cb.encoding[0] : 1.0f;
	key.temporal = f.motion != nullptr;
	key.estimate = preview;
	key.mask = mask_on;
	if (mask_on)
	{
		key.mask_blend = blend;
		key.mask_revision = g.probe_revision;
		key.mask_values = { cb.mask_env[0], cb.mask_env[1], cb.mask_near[0], cb.mask_near[1], cb.mask_near[2], cb.mask_near[3],
			cb.mask_far[0], cb.mask_far[1], cb.mask_far[2], cb.mask_far[3], cb.mask_depth[0], cb.mask_depth[1] };
	}
	// Frame counter for the history gap: the frame's DLSS evaluation, presents for frames without one (test harness)
	const uint64_t present = in.serial != 0 ? in.serial : g_present.load(std::memory_order_relaxed);
	unsigned int reset_bits = history_reset(f.reset, previous_valid, present, g.history_present, key, g.history);
	bool chain_reset = reset_bits != 0;
	for (unsigned int axis = 0; axis < 2; ++axis)
	{
		// Depth follows the raster grid. Output-resolution motion is already
		// sampled on the stable grid, independent of the MVJittered flag.
		const bool before = key.position == stage::before_upscaling;
		cb.motion_map[axis] = before ? 0.0f : jitter[axis];
		cb.motion_offset[axis] = f.motion_low_res ? cb.motion_map[axis] : (before ? -jitter[axis] : 0.0f);
		if (!chain_reset)
			cb.motion_map[axis + 2] = motion_jitter_offset(c.selected_stage(), f.motion_jittered, jitter[axis], g.history_jitter[axis]);
	}
	const char *eye_issue = nullptr;
	ID3D11ShaderResourceView *eyes = eye_view(f, c, finite_jitter, cb, eye_issue);
	if (c.needs_eye_mask() && c.apply && !c.debug_view)
	{
		static const char *previous = nullptr;
		static unsigned logs = 0;
		const char *state = eye_issue ? eye_issue : "material bound";
		if (state != previous && logs < 20)
		{
			FORGE_LOG("Eye preservation: %s, evaluation %llu", state, static_cast<unsigned long long>(f.serial));
			previous = state;
			++logs;
		}
	}
	// Keep edit history in stage pixels, independent of model size. Previews
	// and side-by-side remap the image; wipe and eye protection follow the edit.
	auto &edits = g.edits;
	set_stage(f, image_desc.Format, key.position);
	const bool pointwise = !f.hdr && c.apply && !c.debug_view && c.compare != 1 && !estimate && !show_groups && !c.show_eyes;
	const bool track_edits = pointwise && c.stabilize && key.position == stage::after_upscaling &&
		f.motion && f.depth && !rebuilding && passes == want;
	if (!track_edits && edits.width) edits.release();
	const bool edit_targets = track_edits && edits.ensure(g.dev11, f.w, f.h, g.typed_stage && (image_desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS));
	if (edit_targets && !chain_reset && edits.passes == passes && edits.inverted == f.depth_inverted &&
		present == g.history_present + 1)
		cb.encoding[3] = 1.0f;

	// Even the sign of a zero correction can affect the packed RG16F bytes.
	if (g_prepared && f.motion && std::memcmp(g_prepared->correction, cb.motion_map + 2, sizeof(g_prepared->correction)))
	{
		if (!save_capture()) return false;
	}
	resolve_target target;
	if (!target.prepare(f, image_desc, cb, pointwise, eyes != nullptr, edit_targets)) return false;
	ID3D11DeviceContext4 *ctx4 = nullptr;
	if (!g.v.on && FAILED(f.ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), reinterpret_cast<void **>(&ctx4))))
	{
		fail("the game's context has no fence support");
		return false;
	}
	cs_state saved;
	if (!saved.save(f.ctx))
	{
		safe_release(ctx4);
		set_reason("DLSS 5 requires a D3D11.1 immediate context");
		return false;
	}
	const bool prepared = std::exchange(g_prepared, nullptr) != nullptr;
	// Let short runs of overlapping captures or late resets reuse their spill
	// images. Once 32 consecutive frames need neither slot, retire the spares.
	if (!prepared || !compact || g_captures[0].ready || g_captures[1].ready)
		g.compact_frames = 0;
	else if (g.compact_frames < 32 && ++g.compact_frames == 32)
		for (auto &slot : g_captures)
		{
			slot.depth.release();
			slot.motion.release();
		}
	pack_frame(f, target, cb, scaled, mask_on && !probe_mask, show_groups, prepared);
	// Frame log probe: image a (aw, ah) against image b (bw, bh), both starting at (0, 0)
	const bool logging = g.frame_log && g.stats_cs != nullptr && ensure_stats();
	// near_depth restricts the probe to the near band of the developer mask (the character in third person and gpose)
	const auto probe = [&](unsigned int row, ID3D11ShaderResourceView *a, unsigned int aw, unsigned int ah,
		ID3D11ShaderResourceView *b, unsigned int bw, unsigned int bh, bool srgb_luma, bool motion,
		ID3D11ShaderResourceView *near_depth = nullptr, bool near_band = false) {
		struct { uint32_t a[4], b[4], mode[4]; float scale[4]; } params = {
			{ 0, 0, aw, ah }, { 0, 0, bw, bh }, { row, srgb_luma ? 1u : 0u, motion ? 1u : 0u, near_band ? 1u : 0u },
			{ static_cast<float>(f.w), static_cast<float>(f.h), cb.mask_near[3], cb.mask_depth[1] } };
		f.ctx->UpdateSubresource(g.stats_cb, 0, nullptr, &params, 0, 0);
		f.ctx->CSSetConstantBuffers(1, 1, &g.stats_cb);
		dispatch(f.ctx, g.stats_cs, { a, b, near_depth }, { g.stats_uav }, 1, 1);
	};
	if (logging)
		probe(row_motion, f.motion != nullptr ? g.motion.srv : nullptr, ww, wh, nullptr, 1, 1, false, true);
	if (probe_mask && g.probe_dirty)
		upload_probe_mask(f.ctx);
	uint64_t packed = 0;
	if (ctx4 != nullptr)
	{
		packed = ++g.fence_value;
		if (FAILED(ctx4->Signal(g.fence11, packed)))
		{
			ctx4->Release();
			fail("D3D11 could not signal the packed frame");
			return false;
		}
	}

	// 2. The model passes in one submission. Each pass reads the output of the pass before it.
	// Packed motion is UV displacement. NGX divides these scales by the guide rectangle.
	const float mv_x = static_cast<float>(ww);
	const float mv_y = static_cast<float>(wh);
	Result r = result_success;
	unsigned int ran = 0;
	uint64_t evaluated = 0;
	const auto run_pass = [&](unsigned int i, void *input_res, void *depth_res, void *motion_res, void *output_res, void *mask_res, auto &&eval_fn) -> bool {
		pass_feature &pf = g.pass[i];
		const tuning active = evaluate_tuning(pf.built, pf.pending);
		const bool changed = output_changed(pf.evaluated, active);
		const bool pass_reset = chain_reset || pf.reset;
		reset_bits |= pf.reset ? 16u : 0u;
		write_pass_params(g.params, input_res, depth_res, motion_res, output_res, ww, wh, f, pass_reset, mv_x, mv_y);
		write_mask_params(g.params, mask_res, mw, mh, blend);
		write_tuning(g.params, active);
		reset_bits |= changed ? 32u : 0u;
		r = eval_fn(pf.handle);
		if (!succeeded(r))
			return false;
		chain_reset = chain_reset || (!estimate && (pf.reset || changed));
		pf.evaluated = active;
		pf.reset = false;
		ran = i + 1;
		return true;
	};
	if (g.v.on)
	{
		// Let DXVK submit the pack while we record NGX. The interop flush in
		// vk_submit still guarantees ordering even if DXVK ignores Flush().
		LARGE_INTEGER start, sent;
		QueryPerformanceCounter(&start);
		f.ctx->Flush();
		QueryPerformanceCounter(&sent);
		const unsigned int s = g.slot;
		if (!vk_slot_ready(s, 5000))
		{
			fail("DXVK's queue stopped responding");
			return false;
		}
		vk_begin(s);
		const VkCommandBuffer cmd = g.v.cmd[s];
		if (g.v.queries != VK_NULL_HANDLE)
		{
			g.v.reset_queries(cmd, g.v.queries, 2 * s, 2);
			g.v.timestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g.v.queries, 2 * s);
		}
		vk_memory_barrier(cmd);
		// NGX sees no parameter change when we update the network in place.
		// Start fresh on the exact submission that uses the new weights.
		if (forge::nr::sliders::apply(cmd, c.sliders))
		{
			chain_reset = true;
			reset_bits |= 32u;
		}
		for (unsigned int i = 0; i < passes; ++i)
		{
			const unsigned int out = i & 1;
			shared_tex &input = i == 0 || estimate ? g.proxy : g.model[out ^ 1];
			if (i > 0)
				vk_memory_barrier(cmd);
			if (!run_pass(i, &input.res, f.depth != nullptr ? &g.depth.res : nullptr, f.motion != nullptr ? &g.motion.res : nullptr,
				&g.model[out].res, mask_on ? &g.mask.res : nullptr,
				[&](const Handle *handle) { return g.v.evaluate(cmd, handle, g.params, nullptr); }))
				break;
		}
		if (g.v.queries != VK_NULL_HANDLE)
			g.v.timestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g.v.queries, 2 * s + 1);
		vk_memory_barrier(cmd);
		g.v.end(cmd);
		g.slot = (s + 1) % ring;
		if (!vk_submit(s, sent.QuadPart - start.QuadPart))
		{
			fail("the submission to DXVK's queue failed");
			return false;
		}
		g.v.timed[s] = g.v.queries != VK_NULL_HANDLE;
	}
	else
	{
		// D3D12 bridge queue: waits for the game context's work through the shared fence
		const unsigned int s = g.slot;
		if (!wait_value(g.alloc_done[s], 5000))
		{
			ctx4->Release();
			fail("the D3D12 queue stopped responding");
			return false;
		}
		read_timing(s);
		g.alloc[s]->Reset();
		g.list->Reset(g.alloc[s], nullptr);
		constexpr D3D12_RESOURCE_STATES common = D3D12_RESOURCE_STATE_COMMON;
		constexpr D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		constexpr D3D12_RESOURCE_STATES write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		D3D12_RESOURCE_STATES model_state[2] = { common, common };
		transitions barriers;
		const auto inputs = [&](D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
			barriers.add(g.proxy.t12, from, to);
			if (f.depth) barriers.add(g.depth.t12, from, to);
			if (f.motion) barriers.add(g.motion.t12, from, to);
			if (mask_on) barriers.add(g.mask.t12, from, to);
		};
		inputs(common, read);
		barriers.flush();
		const bool have_queries = g.queries != nullptr && g.query_readback != nullptr;
		if (have_queries)
			g.list->EndQuery(g.queries, D3D12_QUERY_TYPE_TIMESTAMP, 2 * s);
		for (unsigned int i = 0; i < passes; ++i)
		{
			const unsigned int out = i & 1;
			const bool chained = i > 0 && !estimate;
			ID3D12Resource *input = chained ? g.model[out ^ 1].t12 : g.proxy.t12;
			if (chained)
			{
				barriers.add(g.model[out ^ 1].t12, model_state[out ^ 1], read);
				model_state[out ^ 1] = read;
			}
			barriers.add(g.model[out].t12, model_state[out], write);
			barriers.flush();
			model_state[out] = write;
			if (!run_pass(i, input, f.depth != nullptr ? g.depth.t12 : nullptr, f.motion != nullptr ? g.motion.t12 : nullptr,
				g.model[out].t12, mask_on ? static_cast<void *>(g.mask.t12) : nullptr,
				[&](const Handle *handle) { return g.evaluate(g.list, handle, g.params, nullptr); }))
				break;
		}
		if (have_queries)
		{
			g.list->EndQuery(g.queries, D3D12_QUERY_TYPE_TIMESTAMP, 2 * s + 1);
			g.list->ResolveQueryData(g.queries, D3D12_QUERY_TYPE_TIMESTAMP, 2 * s, 2, g.query_readback, sizeof(uint64_t) * 2 * s);
		}
		inputs(read, common);
		barriers.add(g.model[0].t12, model_state[0], common);
		barriers.add(g.model[1].t12, model_state[1], common);
		barriers.flush();
		g.list->Close();
		evaluated = submit(packed);
		if (evaluated == 0)
		{
			ctx4->Release();
			fail("D3D12 could not synchronize the model submission");
			return false;
		}
		g.alloc_done[s] = evaluated;
		g.query_done[s] = have_queries ? evaluated : 0;
		g.slot = (s + 1) % ring;
	}
	const unsigned int final_out = ran > 0 && !estimate ? (ran - 1) & 1 : 0;

	// 3. Game context: (D3D12) waits for the model on the GPU, then composes the final answer into the DLSS output
	if (ctx4 != nullptr)
	{
		const HRESULT waited = ctx4->Wait(g.fence11, evaluated);
		ctx4->Release();
		if (FAILED(waited))
		{
			fail("D3D11 could not wait for the model output");
			return false;
		}
	}
	// A pass rebuild, weight update or tuning change can invalidate the edit
	// during submission. Never seed the next frame from a partial chain.
	const bool use_edits = edit_targets && ran == passes;
	const bool reproject = use_edits && !reset_bits && cb.encoding[3] != 0.0f;
	if (logging && ran > 0)
		probe(row_chain, g.proxy.srv, ww, wh, g.model[final_out].srv, ww, wh, true, false);
	if (ran > 0 && !target.skip)
		resolve_frame(f, target, cb, g.model[final_out].srv, eyes, pointwise && !c.compare, scaled, use_edits, reproject, ran);
	if (logging && ran > 0)
	{
		probe(row_frame, g.keep_srv, f.w, f.h, g.output_srv, f.w, f.h, cb.modes[0] != 0, false);
		probe(row_near, g.keep_srv, f.w, f.h, g.output_srv, f.w, f.h, cb.modes[0] != 0, false, f.depth != nullptr ? g.depth.srv : nullptr, true);
		if (g.stats_next - g.stats_done >= stats_ring)
		{
			// The GPU is too far behind. The log skips the oldest record.
			g.records[g.stats_done % stats_ring].pending = false;
			g.stats_done = g.stats_next - stats_ring + 1;
		}
		const unsigned int slot = static_cast<unsigned int>(g.stats_next % stats_ring);
		f.ctx->CopyResource(g.stats_read[slot], g.stats);
		LARGE_INTEGER tick = {}, freq = {};
		QueryPerformanceCounter(&tick);
		QueryPerformanceFrequency(&freq);
		frame_record &rec = g.records[slot];
		rec.pending = true;
		rec.frame = g.stats_next;
		rec.time_ms = freq.QuadPart != 0 ? 1000.0 * static_cast<double>(tick.QuadPart - g.log_start.QuadPart) / static_cast<double>(freq.QuadPart) : 0.0;
		rec.reset_bits = reset_bits;
		rec.stage = c.selected_stage() == stage::before_upscaling ? 'B' : c.selected_stage() == stage::present ? 'P' : 'A';
		rec.mode = cb.modes[0];
		rec.passes = ran;
		g.stats_next++;
	}
	saved.restore();
	if (g.frame_log && g.stats_read[0] != nullptr)
		harvest(f.ctx);

	AcquireSRWLockExclusive(&g.lock);
	g.st.last_result = r;
	g.st.active = ran > 0;
	g.st.passes = ran;
	g.st.rebuilding = rebuilding;
	g.st.work_w = ww;
	g.st.work_h = wh;
	g.st.frame_w = f.w;
	g.st.frame_h = f.h;
	g.st.guide_w = f.motion != nullptr ? ww : 0;
	g.st.guide_h = f.motion != nullptr ? wh : 0;
	g.st.hdr = f.hdr;
	g.st.position = c.selected_stage();
	g.st.temporal = f.motion != nullptr;
	g.st.stabilizing = use_edits;
	g.st.reprojecting = reproject;
	g.st.eye_issue = eye_issue;
	g.st.reset_bits = reset_bits;
	g.st.mask = mask_on;
	g.st.gpu_ms = g.gpu_ms;
	g.st.sync_ms = g.v.on ? g.v.sync_ms : -1.0;
	if (ran > 0)
		g.st.frames++;
	ReleaseSRWLockExclusive(&g.lock);
	if (!succeeded(r))
	{
		set_reason("DLSS NR evaluate failed (0x%08X) on pass %u", r, ran + 1);
		return ran > 0;
	}
	g.history = key;
	g.history_jitter = jitter;
	g.history_present = present;
	g.history_valid = ran == passes;
	if (g.st.reason[0] != 0 && !g.st.failed)
		set_reason("%s", "");
	return true;
}

void forge::nr::capture_present(const frame &f)
{
	present_capture &g_capture = g_captures[g_capture_next];
	g_capture_next ^= 1;
	present_capture &previous = g_captures[g_capture_next];
	// Allocate the second pair of guides only if two frames actually overlap.
	if (!g_capture.device && !previous.ready) std::swap(g_capture, previous);
	g_capture.ready = false;
	if (g_prepared && !g_prepared->ready) g_prepared = nullptr;
	if (f.ctx == nullptr) return;
	ID3D11Device *device = nullptr;
	f.ctx->GetDevice(&device);
	if (device == nullptr) return;
	if (device != g_capture.device)
	{
		g_capture.release();
		g_capture.device = device;
	}
	else
		device->Release();
	const auto describe = [](ID3D11Resource *source) {
		D3D11_TEXTURE2D_DESC desc = {};
		ID3D11Texture2D *texture = nullptr;
		if (source && SUCCEEDED(source->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&texture))))
		{
			texture->GetDesc(&desc);
			texture->Release();
		}
		return desc;
	};
	const auto depth = describe(f.depth), motion = describe(f.motion);
	const UINT mw = f.motion_w ? f.motion_w : f.guide_w, mh = f.motion_h ? f.motion_h : f.guide_h;
	const auto z = guide_footprint(f.depth_x, f.depth_y, f.guide_w, f.guide_h, depth.Width, depth.Height);
	const auto mv = guide_footprint(f.motion_x, f.motion_y, mw, mh, motion.Width, motion.Height);
	const auto copy = [&](ID3D11Resource *source, capture_surface &target, D3D11_TEXTURE2D_DESC desc, const auto &area) {
		if (desc.SampleDesc.Count != 1 || !area[2]) return false;
		// Depth-stencil subresources require a whole copy. Restrict partial
		// copies to ordinary, uncompressed guide formats with texel addressing.
		const bool crop = !(desc.BindFlags & D3D11_BIND_DEPTH_STENCIL) &&
			(area[2] != desc.Width || area[3] != desc.Height) &&
			(desc.Format == DXGI_FORMAT_R16G16_FLOAT || desc.Format == DXGI_FORMAT_R16G16_TYPELESS ||
			 desc.Format == DXGI_FORMAT_R32G32_FLOAT || desc.Format == DXGI_FORMAT_R32G32_TYPELESS ||
			 desc.Format == DXGI_FORMAT_R32_FLOAT || desc.Format == DXGI_FORMAT_R16_FLOAT || desc.Format == DXGI_FORMAT_R16_UNORM);
		if (desc.Format == DXGI_FORMAT_D32_FLOAT) desc.Format = DXGI_FORMAT_R32_TYPELESS;
		if (desc.Format == DXGI_FORMAT_D24_UNORM_S8_UINT) desc.Format = DXGI_FORMAT_R24G8_TYPELESS;
		if (desc.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) desc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
		if (desc.Format == DXGI_FORMAT_D16_UNORM) desc.Format = DXGI_FORMAT_R16_TYPELESS;
		if (!target.ensure(g_capture.device, desc, false)) return false;
		if (crop)
		{
			// Retain the origin and full allocation. All reads clamp to this box.
			const UINT x = area[0], y = area[1];
			const D3D11_BOX box = { x, y, 0, x + area[2], y + area[3], 1 };
			f.ctx->CopySubresourceRegion(target.image, 0, x, y, 0, source, 0, &box);
		}
		else
			f.ctx->CopySubresourceRegion(target.image, 0, 0, 0, 0, source, 0, nullptr);
		return true;
	};
	// FFXIV's D24S8 is shader-readable. Read just the active depth rectangle,
	// with the same normalized view as the regular packer. Stencil stays put.
	const auto capture_depth = [&]() {
		if (!g.capture_cs || g.st.failed || g_capture.device != g.dev11 || f.ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE ||
			!z[2] || depth.Format != DXGI_FORMAT_R24G8_TYPELESS || depth.ArraySize != 1 || depth.SampleDesc.Count != 1 ||
			!(depth.BindFlags & D3D11_BIND_SHADER_RESOURCE) || !ensure_view(g.depth_in, f.depth, "scene depth")) return false;
		const UINT w = z[2], h = z[3];
		const float jx = motion_to_uv(f.jitter_x, f.render_w ? f.render_w : mw);
		const float jy = motion_to_uv(f.jitter_y, f.render_h ? f.render_h : mh);
		// With a frame in front of this one the model images belong to it.
		// Use a private snapshot here to avoid copying them back every frame.
		const bool native = !previous.ready && g.depth.t11 && g.depth.w == w && g.depth.h == h &&
			!f.depth_x && !f.depth_y && w == f.guide_w && h == f.guide_h &&
			std::isfinite(f.jitter_x) && std::isfinite(f.jitter_y) && identity_guide_axis(w, jx) && identity_guide_axis(h, jy);
		const bool vectors = native && g.motion.t11 && g.motion.w == w && g.motion.h == h &&
			mw == w && mh == h && !f.motion_x && !f.motion_y && mv[2] == w && mv[3] == h &&
			motion.Format == motion_format && motion.ArraySize == 1 && motion.SampleDesc.Count == 1 &&
			(motion.BindFlags & D3D11_BIND_SHADER_RESOURCE) && std::isfinite(f.mv_scale_x) && std::isfinite(f.mv_scale_y) &&
			ensure_view(g.motion_in, f.motion, "scene motion");
		// With unit vector scale and no baked jitter, the packed motion plus two
		// sign bits per texel can reproduce every late correction. Other grids
		// and scales keep raw RG16F in the slot, including jittered inputs.
		bool compact = vectors && !f.motion_jittered && f.mv_scale_x == float(mw) && f.mv_scale_y == float(mh) && g.spill_cs;
		if (compact && !g.motion_signs.uav && !g.motion_signs.create(g.dev11, w, h, DXGI_FORMAT_R8_UINT, true, false))
		{
			g.motion_signs.release();
			compact = false;
		}
		if (vectors && !compact && !g_capture.motion.ensure(g.dev11, motion, true)) return false;
		if (compact && g_capture.motion.image && !g_capture.motion.uav) g_capture.motion.release();
		const bool prepare = native && (vectors || !f.motion);
		if (!prepare)
		{
			auto desc = depth;
			desc.Format = DXGI_FORMAT_R32_FLOAT;
			if (!g_capture.depth.ensure(g.dev11, desc, true)) return false;
		}
		else if (g_capture.depth.image && !g_capture.depth.uav)
			g_capture.depth.release(); // retire the startup copy
		cs_state saved;
		if (!saved.save(f.ctx)) return false;
		cb_data cb = {};
		cb.guides[0] = z[0]; cb.guides[1] = z[1];
		cb.sizes[0] = w; cb.sizes[1] = h;
		if (vectors)
		{
			cb.motion_size[2] = 1;
			cb.motion_size[3] = compact;
			cb.encoding[1] = motion_to_uv(f.mv_scale_x, mw);
			cb.encoding[2] = motion_to_uv(f.mv_scale_y, mh);
			if (g.history_valid && !f.reset)
			{
				cb.motion_map[2] = motion_jitter_offset(stage::present, f.motion_jittered, jx, g.history_jitter[0]);
				cb.motion_map[3] = motion_jitter_offset(stage::present, f.motion_jittered, jy, g.history_jitter[1]);
			}
			std::memcpy(g_capture.correction, cb.motion_map + 2, sizeof(g_capture.correction));
		}
		f.ctx->UpdateSubresource(g.cb, 0, nullptr, &cb, 0, 0);
		f.ctx->CSSetConstantBuffers(0, 1, &g.cb);
		dispatch(f.ctx, g.capture_cs, { g.depth_in->srv, vectors ? g.motion_in->srv : nullptr },
			{ prepare ? g.depth.uav : g_capture.depth.uav, vectors ? g.motion.uav : nullptr,
				vectors && !compact ? g_capture.motion.uav : nullptr, compact ? g.motion_signs.uav : nullptr }, w, h);
		if (prepare)
		{
			g_prepared = &g_capture;
			g_capture.metadata.motion = compact ? g.motion.t11 : (vectors ? g_capture.motion.image : nullptr);
		}
		return true;
	};
	g_capture.metadata = f;
	g_capture.metadata.image = nullptr;
	g_capture.metadata.ctx = nullptr;
	const bool have_depth = capture_depth() || copy(f.depth, g_capture.depth, depth, z);
	const bool prepared = g_prepared == &g_capture;
	g_capture.metadata.depth = prepared ? g.depth.t11 : (have_depth ? g_capture.depth.image : nullptr);
	if (!prepared)
		g_capture.metadata.motion = copy(f.motion, g_capture.motion, motion, mv) ? g_capture.motion.image : nullptr;
	g_capture.serial = g_present.load(std::memory_order_relaxed);
	g_capture.ready = true;
}

bool forge::nr::run_present(ID3D11DeviceContext *ctx, ID3D11Resource *image, const config &c, bool linear_hdr, uint64_t frame_serial)
{
	if (image == nullptr || ctx == nullptr) return false;
	// The guides of the frame in `image`: by its DLSS evaluation when known, else the capture of this presentation interval
	present_capture *pick = nullptr;
	present_capture &latest = g_captures[g_capture_next ^ 1];
	if (frame_serial != 0)
	{
		for (present_capture &slot : g_captures)
			if (slot.ready && slot.metadata.serial == frame_serial)
				pick = &slot;
	}
	else if (latest.ready && latest.serial == g_present.load(std::memory_order_relaxed))
		pick = &latest;
	frame f = pick != nullptr ? pick->metadata : frame {};
	if (pick != nullptr)
		pick->ready = false;
	ID3D11Device *device = nullptr;
	ctx->GetDevice(&device);
	if (pick != nullptr && device != pick->device) f = frame {};
	safe_release(device);
	ID3D11Texture2D *texture = nullptr;
	if (FAILED(image->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&texture)))) return false;
	D3D11_TEXTURE2D_DESC desc = {};
	texture->GetDesc(&desc);
	texture->Release();
	f.ctx = ctx;
	f.image = image;
	f.x = f.y = 0;
	f.w = desc.Width;
	f.h = desc.Height;
	f.hdr = linear_hdr;
	return run(f, c);
}

void forge::nr::invalidate(uint64_t serial)
{
	g.history_valid = false;
	for (present_capture &slot : g_captures)
		if (serial == 0 || slot.metadata.serial == serial)
			slot.ready = false;
	if (g_prepared && !g_prepared->ready) g_prepared = nullptr;
}

void forge::nr::end_frame()
{
	g_present.fetch_add(1, std::memory_order_relaxed);
}

void forge::nr::release()
{
	clear_eye_targets();
	release_captures();
	g.history_valid = false;
	if (g.dev12 == nullptr && g.dev11 == nullptr && !g.v.on)
		return;
	if (!release_resources())
		return;
	AcquireSRWLockExclusive(&g.lock);
	g.st.active = g.st.stabilizing = g.st.reprojecting = false;
	g.st.passes = 0;
	ReleaseSRWLockExclusive(&g.lock);
	FORGE_LOG("DLSS NR: model and textures released; bridge device kept");
}

void forge::nr::detach()
{
	clear_eye_targets();
	release_captures();
	g.history_valid = false;
	if (g.dev11 == nullptr)
		return;
	if (!detach_d3d11())
		return;
	AcquireSRWLockExclusive(&g.lock);
	g.st.active = g.st.stabilizing = g.st.reprojecting = false;
	g.st.passes = 0;
	ReleaseSRWLockExclusive(&g.lock);
	FORGE_LOG("DLSS NR: detached from the game's D3D11 device; bridge device kept");
}

void forge::nr::retry()
{
	g_retry.store(true);
}

forge::nr::status forge::nr::get_status()
{
	AcquireSRWLockShared(&g.lock);
	status copy = g.st;
	ReleaseSRWLockShared(&g.lock);
	return copy;
}

void forge::nr::set_skip_device_factory(bool skip)
{
	g_skip_device_factory = skip;
}

void forge::nr::set_probe(bool all_live)
{
	g.probe = all_live;
}

ID3D11Texture2D *forge::nr::debug_texture(int which)
{
	switch (which)
	{
	case 0: return g.keep;
	case 1: return g.proxy.t11;
	case 2: return g.model[0].t11;
	case 3: return g.model[1].t11;
	case 4: return g.mask.t11;
	case 5: return g.motion.t11;
	default: return nullptr;
	}
}

void forge::nr::set_probe_mask(const float *rgba, unsigned int w, unsigned int h, DXGI_FORMAT format)
{
	++g.probe_revision;
	if (rgba == nullptr || w == 0 || h == 0 || mask_pixel_bytes(format) == 0)
	{
		g.probe_mask.clear();
		g.probe_w = g.probe_h = 0;
		g.probe_format = DXGI_FORMAT_UNKNOWN;
		g.probe_dirty = false;
		return;
	}
	g.probe_mask.assign(rgba, rgba + static_cast<size_t>(w) * h * 4);
	g.probe_w = w;
	g.probe_h = h;
	g.probe_format = format;
	g.probe_dirty = true;
}
