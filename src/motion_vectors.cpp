#include "motion_vectors.h"
#include "log.h"
#include <cmath>
#include <cstring>
#include <utility>
#include <reshade_api.hpp>

namespace
{
	template <typename T>
	void safe_release(T *&p)
	{
		if (p != nullptr)
		{
			p->Release();
			p = nullptr;
		}
	}

	struct vector_view
	{
		ID3D11Resource *source = nullptr; // identity only; the SRV retains the resource
		ID3D11ShaderResourceView *srv = nullptr;
		UINT width = 0, height = 0;

		void release()
		{
			safe_release(srv);
			source = nullptr;
			width = height = 0;
		}
	};

	struct state
	{
		SRWLOCK lock = SRWLOCK_INIT;
		ID3D11DeviceContext *ctx = nullptr; // no reference: the immediate context of the game's device
		vector_view active, previous; // the game can alternate vector textures
		ID3D11Texture2D *info = nullptr;
		ID3D11ShaderResourceView *info_view = nullptr;
		float values[8] = {};
		bool valid = false;     // the info texture says valid
		bool published = false; // a DLSS evaluate since the last present
		uint64_t generation = 0;
	} g;

	struct guard
	{
		guard() { AcquireSRWLockExclusive(&g.lock); }
		~guard() { ReleaseSRWLockExclusive(&g.lock); }
	};

	// For the present thread: holds the lock only when it is free
	struct try_guard
	{
		const bool held = TryAcquireSRWLockExclusive(&g.lock) != 0;
		~try_guard() { if (held) ReleaseSRWLockExclusive(&g.lock); }
	};

	DXGI_FORMAT typed(DXGI_FORMAT f)
	{
		switch (f)
		{
		case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
		case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
		case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
		default: return f;
		}
	}

	// Called with the lock held
	bool ensure_info(ID3D11Device *dev)
	{
		if (g.info != nullptr)
			return true;
		D3D11_TEXTURE2D_DESC d = {};
		d.Width = 2;
		d.Height = 1;
		d.MipLevels = 1;
		d.ArraySize = 1;
		d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		d.SampleDesc.Count = 1;
		d.Usage = D3D11_USAGE_DEFAULT;
		d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		const float zero[8] = {};
		const D3D11_SUBRESOURCE_DATA init = { zero, sizeof(zero), 0 };
		if (FAILED(dev->CreateTexture2D(&d, &init, &g.info)) || FAILED(dev->CreateShaderResourceView(g.info, nullptr, &g.info_view)))
		{
			safe_release(g.info);
			FORGE_LOG("motion vectors: info texture not created");
			return false;
		}
		return true;
	}
}

void forge::motion::publish(ID3D11DeviceContext *ctx, ID3D11Resource *vectors, unsigned int x, unsigned int y, unsigned int w, unsigned int h,
	float scale_x, float scale_y)
{
	if (ctx == nullptr || vectors == nullptr || w == 0 || h == 0 || !std::isfinite(scale_x) || !std::isfinite(scale_y))
		return;
	guard l;

	if (vectors != g.active.source && vectors != g.previous.source)
	{
		D3D11_TEXTURE2D_DESC d = {};
		ID3D11Texture2D *tex = nullptr;
		if (FAILED(vectors->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&tex))))
			return;
		tex->GetDesc(&d);
		tex->Release();
		if (x >= d.Width || y >= d.Height) return;
		ID3D11Device *dev = nullptr;
		ctx->GetDevice(&dev);
		if (dev == nullptr)
			return;
		D3D11_SHADER_RESOURCE_VIEW_DESC vd = {};
		vd.Format = typed(d.Format);
		vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		vd.Texture2D.MipLevels = 1;
		ID3D11ShaderResourceView *view = nullptr;
		const bool ok = ensure_info(dev) && SUCCEEDED(dev->CreateShaderResourceView(vectors, &vd, &view));
		dev->Release();
		if (!ok)
		{
			FORGE_LOG("motion vectors: no view of the game's vector texture (%ux%u format %d)", d.Width, d.Height, static_cast<int>(d.Format));
			return;
		}
		g.previous.release();
		g.previous = { vectors, view, d.Width, d.Height };
		FORGE_LOG("motion vectors: game texture %p (%ux%u format %d) bound as %s, rectangle %u,%u %ux%u, scale %.3f %.3f",
			static_cast<void *>(vectors), d.Width, d.Height, static_cast<int>(d.Format), semantic_vectors, x, y, w, h, scale_x, scale_y);
	}
	const bool change = vectors != g.active.source;
	const auto &selected = change ? g.previous : g.active;
	if (x >= selected.width || y >= selected.height) return;
	if (change)
	{
		// A cache hit still changes the descriptors visible to each runtime.
		std::swap(g.active, g.previous);
		if (g.previous.width != g.active.width || g.previous.height != g.active.height)
			g.previous.release();
		g.generation++;
	}
	g.ctx = ctx;
	g.published = true;

	const float values[8] = {
		scale_x / static_cast<float>(w), scale_y / static_cast<float>(h), 1.0f, 0.0f,
		static_cast<float>(x) / static_cast<float>(g.active.width), static_cast<float>(y) / static_cast<float>(g.active.height),
		static_cast<float>(w) / static_cast<float>(g.active.width), static_cast<float>(h) / static_cast<float>(g.active.height),
	};
	if (!g.valid || std::memcmp(values, g.values, sizeof(values)) != 0)
	{
		std::memcpy(g.values, values, sizeof(values));
		ctx->UpdateSubresource(g.info, 0, nullptr, g.values, sizeof(g.values), 0);
		g.valid = true;
	}
}

namespace
{
	// ReShade copies raw handles into its descriptor tables. Each runtime must own the
	// corresponding COM references until both descriptors have been replaced.
	constexpr uint8_t binding_key[16] = { 0x7b, 0x9b, 0xb6, 0x91, 0xdd, 0x34, 0x47, 0x84, 0xaa, 0x5c, 0x7a, 0x2d, 0xd8, 0x38, 0x24, 0x25 };
	struct binding
	{
		ID3D11ShaderResourceView *vectors = nullptr;
		ID3D11ShaderResourceView *info = nullptr;
		uint64_t generation = 0;

		void replace(reshade::api::effect_runtime *runtime, ID3D11ShaderResourceView *new_vectors, ID3D11ShaderResourceView *new_info)
		{
			const reshade::api::resource_view mv { reinterpret_cast<uint64_t>(new_vectors) };
			const reshade::api::resource_view meta { reinterpret_cast<uint64_t>(new_info) };
			runtime->update_texture_bindings(forge::motion::semantic_vectors, mv, mv);
			runtime->update_texture_bindings(forge::motion::semantic_info, meta, meta);
			safe_release(vectors);
			safe_release(info);
			vectors = new_vectors;
			info = new_info;
		}
	};

	binding *lookup(reshade::api::effect_runtime *runtime)
	{
		uint64_t ptr = 0;
		runtime->get_private_data(binding_key, &ptr);
		return reinterpret_cast<binding *>(ptr);
	}
}

void forge::motion::present(reshade::api::effect_runtime *runtime)
{
	binding *current = lookup(runtime);
	ID3D11ShaderResourceView *vectors, *info;
	uint64_t generation;
	{
		try_guard l;
		if (!l.held)
			return;
		if (!g.published && g.valid && g.info != nullptr && g.ctx != nullptr)
		{
			g.values[2] = 0.0f;
			g.ctx->UpdateSubresource(g.info, 0, nullptr, g.values, sizeof(g.values), 0);
			g.valid = false;
		}
		g.published = false;
		if (current ? current->generation == g.generation : g.active.srv == nullptr)
			return;

		// Take ownership under the same lock as release(), then call ReShade outside it.
		generation = g.generation;
		vectors = g.active.srv;
		info = g.info_view;
		if (vectors) vectors->AddRef();
		if (info) info->AddRef();
	}
	if (!current)
	{
		current = new binding;
		runtime->set_private_data(binding_key, reinterpret_cast<uint64_t>(current));
	}
	current->replace(runtime, vectors, info);
	current->generation = generation;
}

void forge::motion::unbind(reshade::api::effect_runtime *runtime)
{
	if (binding *current = lookup(runtime))
	{
		runtime->set_private_data(binding_key, 0);
		current->replace(runtime, nullptr, nullptr);
		delete current;
	}
}

void forge::motion::release()
{
	guard l;
	g.active.release();
	g.previous.release();
	safe_release(g.info_view);
	safe_release(g.info);
	g.ctx = nullptr;
	g.valid = false;
	g.published = false;
	g.generation++;
}
