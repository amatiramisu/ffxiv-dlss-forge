// FFXIV DLSS Forge: ReShade add-on that takes control of FFXIV's own DLSS (D3D11 NGX).
#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

#include "desktop.h"
#include "log.h"
#include "motion_vectors.h"
#include "motion_diagnostics.h"
#include "ngx_hook.h"
#include "nr_bridge.h"
#include "nr_dll.h"
#include "settings.h"
#include "updates.h"

#include <array>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_set>
#include <unordered_map>
#include <vector>

extern "C" __declspec(dllexport) const char *NAME = "FFXIV DLSS Forge";
extern "C" __declspec(dllexport) const char *DESCRIPTION =
	"Runs FFXIV's native DLSS the way you configure it: locked DLAA, model presets, DSR desktop resolutions, DLSS 5 neural rendering.";

namespace
{
	constexpr const char *section = "FFXIV_DLSS_FORGE";
	constexpr const char *slider_keys[forge::nr::neural_slider_count] = {
		"LightingBoost", "LocalShadows", "ToneCompression", "Detail", "Coolness", "Warmness"
	};
	bool g_registered = false;

	float clamp_f(float v, float lo, float hi)
	{
		return v < lo ? lo : (v > hi ? hi : v);
	}

	int clamp_i(int v, int lo, int hi)
	{
		return v < lo ? lo : (v > hi ? hi : v);
	}

	float read_float(const char *key, float fallback)
	{
		char buf[32] = {};
		size_t size = sizeof(buf);
		if (!reshade::get_config_value(nullptr, section, key, buf, &size))
			return fallback;
		char *end = nullptr;
		const float v = std::strtof(buf, &end);
		return end != buf && std::isfinite(v) ? v : fallback;
	}

	int read_int(const char *key, int fallback)
	{
		int v = fallback;
		return reshade::get_config_value(nullptr, section, key, v) ? v : fallback;
	}

	void write_float(const char *key, float v)
	{
		char buf[32];
		snprintf(buf, sizeof(buf), "%.4f", v);
		reshade::set_config_value(nullptr, section, key, static_cast<const char *>(buf));
	}

	// Per-pass overrides as "preset,style,intensity,structure,tone,skin,mask", "-" where the pass inherits
	void read_profile(const char *key, forge::nr::profile &p)
	{
		char buf[128] = {};
		size_t size = sizeof(buf);
		if (!reshade::get_config_value(nullptr, section, key, buf, &size))
			return;
		char *field[7] = {};
		int n = 0;
		for (char *c = buf; n < 7;)
		{
			field[n++] = c;
			c = std::strchr(c, ',');
			if (c == nullptr)
				break;
			*c++ = '\0';
		}
		if (n != 7)
			return;
		const auto is_set = [](const char *f) { return f[0] != '\0' && std::strcmp(f, "-") != 0; };
		const auto parse_f = [&](const char *f, float lo, float hi) -> float {
			if (!is_set(f))
				return NAN;
			char *end = nullptr;
			const float v = std::strtof(f, &end);
			return end != f && std::isfinite(v) ? clamp_f(v, lo, hi) : NAN;
		};
		p.preset = is_set(field[0]) ? std::atoi(field[0]) : -1;
		p.style = is_set(field[1]) ? std::atoi(field[1]) : -1;
		p.intensity = parse_f(field[2], 0.0f, 1.0f);
		p.structure = parse_f(field[3], 0.0f, 1.0f);
		p.tone = parse_f(field[4], 0.0f, 1.0f);
		p.skin = parse_f(field[5], -1.0f, 1.0f);
		p.auto_mask = is_set(field[6]) ? std::atoi(field[6]) : -1;
	}

	void write_profile(const char *key, const forge::nr::profile &p)
	{
		char f[7][16];
		const auto put_i = [](char *b, int v) { if (v < 0) std::strcpy(b, "-"); else snprintf(b, 16, "%d", v); };
		const auto put_f = [](char *b, float v) { if (std::isnan(v)) std::strcpy(b, "-"); else snprintf(b, 16, "%.4f", v); };
		put_i(f[0], p.preset);
		put_i(f[1], p.style);
		put_f(f[2], p.intensity);
		put_f(f[3], p.structure);
		put_f(f[4], p.tone);
		put_f(f[5], p.skin);
		put_i(f[6], p.auto_mask);
		char buf[128];
		snprintf(buf, sizeof(buf), "%s,%s,%s,%s,%s,%s,%s", f[0], f[1], f[2], f[3], f[4], f[5], f[6]);
		reshade::set_config_value(nullptr, section, key, static_cast<const char *>(buf));
	}

	void load_nr(forge::nr::config &c)
	{
		c.enabled = read_int("NREnabled", c.enabled ? 1 : 0) != 0;
		c.position = static_cast<forge::nr::stage>(read_int("NRStage", static_cast<int>(c.position)));
		c.position = c.selected_stage();
		c.temporal = read_int("NRTemporal", c.temporal ? 1 : 0) != 0;
		c.stabilize = read_int("NRStabilize", c.stabilize ? 1 : 0) != 0;
		const char *backend = getenv("FORGE_NR_BACKEND");
		c.device = backend != nullptr && _stricmp(backend, "d3d12") == 0 ? 1 : 0;
		c.passes = static_cast<unsigned int>(read_int("NRPasses", static_cast<int>(c.passes)));
		c.unlock_passes = read_int("NRUnlockPasses", c.unlock_passes ? 1 : 0) != 0;
		forge::nr::profile &b = c.pass[0];
		b.preset = read_int("NRPreset", b.preset);
		b.style = read_int("NRModel", b.style);
		b.intensity = clamp_f(read_float("NRIntensity", b.intensity), 0.0f, 1.0f);
		b.structure = clamp_f(read_float("NRStructure", b.structure), 0.0f, 1.0f);
		b.tone = clamp_f(read_float("NRTone", b.tone), 0.0f, 1.0f);
		c.eye_intensity = clamp_f(read_float("NREyeIntensity", c.eye_intensity), 0.0f, 1.0f);
		b.skin = clamp_f(read_float("NRCharacterStructure", b.skin), -1.0f, 1.0f);
		b.auto_mask = read_int("NRAutoMask", b.auto_mask);
		for (unsigned int i = 1; i < forge::nr::max_passes; ++i)
		{
			char key[16];
			snprintf(key, sizeof(key), "NRPass%u", i + 1);
			read_profile(key, c.pass[i]);
		}
		c.work_scale = clamp_f(read_float("NRModelResolution", c.work_scale), 0.25f, 2.0f);
		c.paper_white = clamp_f(read_float("NRPaperWhite", c.paper_white), 0.1f, 16.0f);
		forge::nr::masking &m = c.mask;
		m.enabled = read_int("NRMask", m.enabled ? 1 : 0) != 0;
		m.blend = clamp_i(read_int("NRMaskBlend", m.blend), 0, 3);
		const auto read_group = [&](const char *name, forge::nr::mask_group &g, bool switchable) {
			char key[48];
			if (switchable)
			{
				snprintf(key, sizeof(key), "NRMask%s", name);
				g.on = read_int(key, g.on ? 1 : 0) != 0;
			}
			snprintf(key, sizeof(key), "NRMask%sStructure", name);
			g.structure = clamp_f(read_float(key, g.structure), 0.0f, 1.0f);
			snprintf(key, sizeof(key), "NRMask%sTone", name);
			g.tone = clamp_f(read_float(key, g.tone), 0.0f, 1.0f);
		};
		read_group("Near", m.near_band, true);
		read_group("Far", m.far_band, true);
		read_group("Environment", m.environment, false);
		m.near_end = clamp_f(read_float("NRMaskNearEnd", m.near_end), 1.0f, 10000.0f);
		m.far_start = clamp_f(read_float("NRMaskFarStart", m.far_start), 1.0f, 10000.0f);
		m.feather = clamp_f(read_float("NRMaskFeather", m.feather), 0.0f, 2.0f);
		c.apply = read_int("NRApply", c.apply ? 1 : 0) != 0;
		c.compare = clamp_i(read_int("NRCompare", c.compare), 0, 2);
		c.split = clamp_f(read_float("NRCompareSplit", c.split), 0.0f, 1.0f);
		c.swap = read_int("NRCompareSwap", c.swap ? 1 : 0) != 0;
		for (unsigned int i = 0; i < forge::nr::neural_slider_count; ++i)
		{
			char key[48];
			snprintf(key, sizeof(key), "NRSlider_%s", slider_keys[i]);
			c.sliders.values[i] = clamp_f(read_float(key, c.sliders.values[i]), 0.0f, 2.0f);
		}
	}

	// Mask preview and debug views are not saved
	void save_nr(const forge::nr::config &c)
	{
		reshade::set_config_value(nullptr, section, "NREnabled", c.enabled ? 1 : 0);
		reshade::set_config_value(nullptr, section, "NRStage", static_cast<int>(c.selected_stage()));
		reshade::set_config_value(nullptr, section, "NRTemporal", c.temporal ? 1 : 0);
		reshade::set_config_value(nullptr, section, "NRStabilize", c.stabilize ? 1 : 0);
		reshade::set_config_value(nullptr, section, "NRPasses", static_cast<int>(c.passes));
		reshade::set_config_value(nullptr, section, "NRUnlockPasses", c.unlock_passes ? 1 : 0);
		const forge::nr::profile &b = c.pass[0];
		reshade::set_config_value(nullptr, section, "NRPreset", b.preset);
		reshade::set_config_value(nullptr, section, "NRModel", b.style);
		write_float("NRIntensity", b.intensity);
		write_float("NRStructure", b.structure);
		write_float("NRTone", b.tone);
		write_float("NREyeIntensity", c.eye_intensity);
		write_float("NRCharacterStructure", b.skin);
		reshade::set_config_value(nullptr, section, "NRAutoMask", b.auto_mask);
		for (unsigned int i = 1; i < forge::nr::max_passes; ++i)
		{
			char key[16];
			snprintf(key, sizeof(key), "NRPass%u", i + 1);
			write_profile(key, c.pass[i]);
		}
		write_float("NRModelResolution", c.work_scale);
		write_float("NRPaperWhite", c.paper_white);
		const forge::nr::masking &m = c.mask;
		reshade::set_config_value(nullptr, section, "NRMask", m.enabled ? 1 : 0);
		reshade::set_config_value(nullptr, section, "NRMaskBlend", m.blend);
		const auto write_group = [&](const char *name, const forge::nr::mask_group &g, bool switchable) {
			char key[48];
			if (switchable)
			{
				snprintf(key, sizeof(key), "NRMask%s", name);
				reshade::set_config_value(nullptr, section, key, g.on ? 1 : 0);
			}
			snprintf(key, sizeof(key), "NRMask%sStructure", name);
			write_float(key, g.structure);
			snprintf(key, sizeof(key), "NRMask%sTone", name);
			write_float(key, g.tone);
		};
		write_group("Near", m.near_band, true);
		write_group("Far", m.far_band, true);
		write_group("Environment", m.environment, false);
		write_float("NRMaskNearEnd", m.near_end);
		write_float("NRMaskFarStart", m.far_start);
		write_float("NRMaskFeather", m.feather);
		reshade::set_config_value(nullptr, section, "NRApply", c.apply ? 1 : 0);
		reshade::set_config_value(nullptr, section, "NRCompare", c.compare);
		write_float("NRCompareSplit", c.split);
		reshade::set_config_value(nullptr, section, "NRCompareSwap", c.swap ? 1 : 0);
		for (unsigned int i = 0; i < forge::nr::neural_slider_count; ++i)
		{
			char key[48];
			snprintf(key, sizeof(key), "NRSlider_%s", slider_keys[i]);
			write_float(key, c.sliders.values[i]);
		}
	}

	void load_settings()
	{
		forge::settings s;
		s.enabled = read_int("Enabled", s.enabled ? 1 : 0) != 0;
		s.lock = static_cast<forge::render_lock>(read_int("RenderLock", static_cast<int>(s.lock)));
		if (static_cast<int>(s.lock) < 0 || static_cast<int>(s.lock) > 2)
			s.lock = forge::render_lock::native;
		s.render_scale = read_float("RenderScale", s.render_scale);
		s.preset = static_cast<unsigned int>(read_int("Preset", static_cast<int>(s.preset)));
		s.exposure = static_cast<forge::exposure_mode>(read_int("Exposure", static_cast<int>(s.exposure)));
		if (static_cast<int>(s.exposure) < 0 || static_cast<int>(s.exposure) > 2)
			s.exposure = forge::exposure_mode::game;
		s.desktop_w = static_cast<unsigned int>(read_int("DesktopWidth", static_cast<int>(s.desktop_w)));
		s.desktop_h = static_cast<unsigned int>(read_int("DesktopHeight", static_cast<int>(s.desktop_h)));
		s.dsr_method = static_cast<unsigned int>(read_int("DsrMethod", s.dsr_method));
		s.dsr_smoothness = read_int("DsrSmoothness", s.dsr_smoothness);
		s.dldsr_smoothness = read_int("DldsrSmoothness", s.dldsr_smoothness);
		s.dsr_w = static_cast<unsigned int>(read_int("DsrWidth", static_cast<int>(s.dsr_w)));
		s.dsr_h = static_cast<unsigned int>(read_int("DsrHeight", static_cast<int>(s.dsr_h)));
		s.dldsr_w = static_cast<unsigned int>(read_int("DldsrWidth", static_cast<int>(s.dldsr_w)));
		s.dldsr_h = static_cast<unsigned int>(read_int("DldsrHeight", static_cast<int>(s.dldsr_h)));
		s.indicator = read_int("Indicator", s.indicator ? 1 : 0) != 0;
		load_nr(s.nr);
		forge::set_settings(s);
	}

	void save_settings(const forge::settings &s)
	{
		reshade::set_config_value(nullptr, section, "Enabled", s.enabled ? 1 : 0);
		reshade::set_config_value(nullptr, section, "RenderLock", static_cast<int>(s.lock));
		write_float("RenderScale", s.render_scale);
		reshade::set_config_value(nullptr, section, "Preset", static_cast<int>(s.preset));
		reshade::set_config_value(nullptr, section, "Exposure", static_cast<int>(s.exposure));
		reshade::set_config_value(nullptr, section, "DesktopWidth", static_cast<int>(s.desktop_w));
		reshade::set_config_value(nullptr, section, "DesktopHeight", static_cast<int>(s.desktop_h));
		reshade::set_config_value(nullptr, section, "DsrMethod", static_cast<int>(s.dsr_method));
		reshade::set_config_value(nullptr, section, "DsrSmoothness", s.dsr_smoothness);
		reshade::set_config_value(nullptr, section, "DldsrSmoothness", s.dldsr_smoothness);
		reshade::set_config_value(nullptr, section, "DsrWidth", static_cast<int>(s.dsr_w));
		reshade::set_config_value(nullptr, section, "DsrHeight", static_cast<int>(s.dsr_h));
		reshade::set_config_value(nullptr, section, "DldsrWidth", static_cast<int>(s.dldsr_w));
		reshade::set_config_value(nullptr, section, "DldsrHeight", static_cast<int>(s.dldsr_h));
		reshade::set_config_value(nullptr, section, "Indicator", s.indicator ? 1 : 0);
		save_nr(s.nr);
	}

	struct preset_item { unsigned int value; const char *label; };
	constexpr preset_item presets[] = {
		{ 0, "Game / NVIDIA default" },
		{ 11, "K - transformer (DLAA and Quality default)" },
		{ 10, "J - transformer" },
		{ 13, "M - transformer 2 (Performance default)" },
		{ 12, "L - transformer 2 (Ultra Performance default)" },
		{ 6, "F - CNN" },
		{ 5, "E - CNN" },
	};

	struct level_item { float scale; const char *label; };
	constexpr level_item levels[] = {
		{ 66.7f, "Quality (66.7 %)" },
		{ 58.0f, "Balanced (58 %)" },
		{ 50.0f, "Performance (50 %)" },
		{ 33.4f, "Ultra Performance (33.4 %)" },
	};

	void preset_text(char *buf, size_t size, const unsigned int p[6])
	{
		using namespace ngx;
		snprintf(buf, size, "DLAA %c  Q %c  B %c  P %c  UP %c  UQ %c",
			preset_letter(p[perf_dlaa]), preset_letter(p[perf_max_quality]), preset_letter(p[perf_balanced]),
			preset_letter(p[perf_max_perf]), preset_letter(p[perf_ultra_performance]), preset_letter(p[perf_ultra_quality]));
	}

	void flags_text(char *buf, size_t size, int f)
	{
		using namespace ngx;
		snprintf(buf, size, "0x%X%s%s%s%s%s", f,
			(f & flag_is_hdr) ? " HDR" : " LDR",
			(f & flag_mv_low_res) ? " MV-render-res" : "",
			(f & flag_mv_jittered) ? " MV-jittered" : "",
			(f & flag_depth_inverted) ? " depth-inverted" : "",
			(f & flag_auto_exposure) ? " auto-exposure" : "");
	}

	constexpr ImVec4 colour_ok(0.55f, 0.9f, 0.55f, 1.0f);
	constexpr ImVec4 colour_issue(1.0f, 0.6f, 0.35f, 1.0f);
	constexpr float nr_width = 260.0f;

	// SliderFloat that snaps to `step` while dragged; Ctrl+click types any value
	bool snap_slider(const char *label, float *v, float lo, float hi, const char *format, ImGuiSliderFlags flags, float step = 0.05f)
	{
		const bool changed = ImGui::SliderFloat(label, v, lo, hi, format, flags);
		if (changed && ImGui::IsMouseDown(ImGuiMouseButton_Left) && step > 0.0f)
		{
			const float snapped = std::round(*v / step) * step;
			*v = snapped < lo ? lo : (snapped > hi ? hi : snapped);
		}
		return changed;
	}

	// Network list from the installed snippet: Default, then its weight sets. `presets` receives the
	// DLSSNR.Hint.Render.Preset value of each item.
	struct network_items
	{
		char text[16 * 80];
		int presets[16];
		int count = 0;

		network_items(int current)
		{
			const forge::nr::dll_info &d = forge::nr::snippet_info();
			size_t at = 0;
			const auto add = [&](int preset, const char *item) {
				const size_t len = std::strlen(item);
				if (count >= 16 || at + len + 2 > sizeof(text))
					return;
				std::memcpy(text + at, item, len + 1);
				at += len + 1;
				presets[count++] = preset;
			};
			add(0, "Default");
			bool listed = current <= 0;
			char item[96];
			if (d.table)
			{
				for (unsigned int i = 0; i < d.count; ++i)
				{
					const forge::nr::network &n = d.networks[i];
					if (n.preset <= 0)
						continue;
					snprintf(item, sizeof(item), "%d: %s, %.0f MB", n.preset, n.resource, static_cast<double>(n.bytes) / 1e6);
					add(n.preset, item);
					listed |= n.preset == current;
				}
			}
			else
			{
				for (int p = 1; p <= 3; ++p)
				{
					snprintf(item, sizeof(item), "Preset %d", p);
					add(p, item);
					listed |= p == current;
				}
			}
			if (!listed)
			{
				snprintf(item, sizeof(item), "Preset %d", current);
				add(current, item);
			}
			text[at] = 0;
		}

		int index(int preset) const
		{
			for (int i = 0; i < count; ++i)
				if (presets[i] == preset)
					return i;
			return 0;
		}
	};

	void network_tooltip()
	{
		const forge::nr::dll_info &d = forge::nr::snippet_info();
		if (!d.found)
			return;
		char tip[16 * 112 + 128];
		size_t at = static_cast<size_t>(snprintf(tip, sizeof(tip), "nvngx_dlssnr.dll%s%s", d.version[0] ? " " : "", d.version));
		for (unsigned int i = 0; i < d.count && at < sizeof(tip); ++i)
		{
			const forge::nr::network &n = d.networks[i];
			if (n.preset > 0 && n.name[0])
				at += static_cast<size_t>(snprintf(tip + at, sizeof(tip) - at, "\n%d: %s", n.preset, n.name));
		}
		ImGui::SetItemTooltip("%s", tip);
	}

	// Pass values. Later passes show inherited values dimmed until changed.
	void dim_begin(bool inherited)
	{
		if (inherited)
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
	}

	void dim_end(bool inherited)
	{
		if (inherited)
			ImGui::PopStyleColor();
	}

	bool value_slider(const char *label, float &v, float inherited, float lo, float hi)
	{
		const bool inh = std::isnan(v);
		float shown = inh ? inherited : v;
		dim_begin(inh);
		ImGui::SetNextItemWidth(nr_width);
		const bool changed = snap_slider(label, &shown, lo, hi, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		dim_end(inh);
		if (changed)
			v = shown;
		return changed;
	}

	// Base Character: NaN inherits, -1 follows Structure Intensity, other values are the slider value
	bool character_control(float &v, float inherited, float structure)
	{
		const bool inh = std::isnan(v);
		const float value = inh ? inherited : v;
		bool follow = value < 0.0f;
		float shown = follow ? structure : value;
		bool changed = false;
		dim_begin(inh);
		ImGui::BeginDisabled(follow);
		ImGui::SetNextItemWidth(nr_width);
		if (snap_slider("Base Character", &shown, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp))
		{
			v = shown;
			changed = true;
		}
		ImGui::EndDisabled();
		ImGui::SameLine();
		if (ImGui::Checkbox("Same as Structure Intensity", &follow))
		{
			v = follow ? -1.0f : structure;
			changed = true;
		}
		dim_end(inh);
		return changed;
	}

	// A sub-heading inside the DLSS 5 block, named as in NVIDIA's DLSS 5 Developer Controls panel
	void nr_heading(const char *text)
	{
		ImGui::Spacing();
		ImGui::TextColored(ImVec4(0.75f, 0.85f, 1.0f, 1.0f), "%s", text);
	}

	// The controls of one pass, the same for every pass
	void draw_pass(forge::nr::config &c, unsigned int i, bool mask_blend_supported, const forge::nr::status &st, bool &changed)
	{
		const forge::nr::tuning now = c.resolve(i);
		forge::nr::tuning inh = i == 0 ? now : c.resolve(0);
		if (i > 0)
			inh.tone = 0.0f;
		forge::nr::profile &p = c.pass[i];

		nr_heading("Global Controls");
		changed |= value_slider("Intensity", p.intensity, inh.intensity, 0.0f, 1.0f);
		changed |= value_slider("Structure Intensity", p.structure, inh.structure, 0.0f, 1.0f);
		changed |= value_slider("Tone Intensity", p.tone, inh.tone, 0.0f, 1.0f);
		changed |= value_slider("Eye Intensity", c.eye_intensity, 1.0f, 0.0f, 1.0f);
		ImGui::SetItemTooltip("Applies after all passes. 0.00 keeps the original eyes. 1.00 uses the full DLSS 5 result.");

		nr_heading("Model Automask");
		const bool mask_only = c.mask.enabled && c.mask.blend_mode(mask_blend_supported) == 0;
		if (mask_only)
			ImGui::TextDisabled("Developer masking replaces automask.");
		ImGui::BeginDisabled(mask_only);
		{
			const bool inh_mask = p.auto_mask < 0;
			bool mask = inh_mask ? inh.auto_mask : p.auto_mask != 0;
			dim_begin(inh_mask);
			if (ImGui::Checkbox("Automask", &mask))
			{
				p.auto_mask = mask ? 1 : 0;
				changed = true;
			}
			dim_end(inh_mask);
		}
		if (i == 0)
		{
			ImGui::SameLine();
			ImGui::BeginDisabled(!now.auto_mask || now.intensity == 0.0f);
			if (ImGui::Checkbox("Show Mask", &c.show_automask))
			{
				if (c.show_automask) c.show_eyes = false;
				changed = true;
			}
			ImGui::SetItemTooltip("Estimates character influence in red at the current intensity and mask settings. Pauses later passes.");
			ImGui::EndDisabled();
		}
		ImGui::EndDisabled();
		ImGui::SameLine();
		if (ImGui::Checkbox("Show eye mask", &c.show_eyes))
		{
			if (c.show_eyes) c.show_automask = false;
			changed = true;
		}
		ImGui::SetItemTooltip("Pink marks the visible eye surface at any eye intensity.");
		if (c.needs_eye_mask())
		{
			if (!c.apply || c.debug_view != 0)
				ImGui::TextDisabled("Enable Apply model and turn off Debug view to see the eye effect.");
			else if (c.enabled && st.active && st.eye_issue)
				ImGui::TextDisabled("Eyes: %s", st.eye_issue);
		}
		ImGui::BeginDisabled(mask_only || !now.auto_mask);
		changed |= character_control(p.skin, inh.skin, now.structure);
		ImGui::EndDisabled();

		nr_heading("Models");
		{
			const bool inh_style = p.style < 0;
			int style = static_cast<int>(inh_style ? inh.style : static_cast<unsigned int>(p.style));
			dim_begin(inh_style);
			bool style_changed = ImGui::RadioButton("Model A", &style, 0);
			ImGui::SameLine();
			style_changed |= ImGui::RadioButton("Model B", &style, 1);
			ImGui::SameLine();
			style_changed |= ImGui::RadioButton("Model C", &style, 2);
			dim_end(inh_style);
			if (style_changed)
			{
				p.style = style;
				changed = true;
			}
		}
		{
			const bool inh_net = p.preset < 0;
			const int current = inh_net ? static_cast<int>(inh.preset) : p.preset;
			const network_items items(current);
			int index = items.index(current);
			dim_begin(inh_net);
			ImGui::SetNextItemWidth(nr_width);
			if (ImGui::Combo("Network", &index, items.text, -1))
			{
				p.preset = items.presets[index];
				changed = true;
			}
			dim_end(inh_net);
			network_tooltip();
		}

		ImGui::Spacing();
		if (ImGui::Button("Reset pass to defaults"))
		{
			c.reset_pass(i);
			changed = true;
		}
	}

	// One row of the Developer Masking table: the group's switch, its structure and tone values, and an
	// optional distance control
	bool mask_row(const char *name, forge::nr::mask_group &g, bool switchable, float *distance, const char *distance_label)
	{
		bool changed = false;
		ImGui::PushID(name);
		ImGui::TableNextRow();
		ImGui::TableSetColumnIndex(0);
		if (switchable)
			changed |= ImGui::Checkbox(name, &g.on);
		else
			ImGui::TextUnformatted(name);
		ImGui::BeginDisabled(!g.on);
		ImGui::TableSetColumnIndex(1);
		ImGui::SetNextItemWidth(-FLT_MIN);
		changed |= snap_slider("##structure", &g.structure, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::TableSetColumnIndex(2);
		ImGui::SetNextItemWidth(-FLT_MIN);
		changed |= snap_slider("##tone", &g.tone, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::TableSetColumnIndex(3);
		if (distance != nullptr)
		{
			ImGui::SetNextItemWidth(-FLT_MIN);
			changed |= ImGui::SliderFloat("##distance", distance, 1.0f, 10000.0f, distance_label, ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
			ImGui::SetItemTooltip("Distance in multiples of the camera near plane.");
		}
		ImGui::EndDisabled();
		ImGui::PopID();
		return changed;
	}

	void draw_neural_sliders(forge::nr::config &c, bool &changed, const forge::nr::status &st)
	{
		if (!ImGui::TreeNode("Neural sliders"))
			return;
		if (st.ready && !st.vulkan)
		{
			ImGui::TextDisabled("Neural sliders require the Vulkan backend.");
			ImGui::TreePop();
			return;
		}

		static constexpr const char *slider_labels[forge::nr::neural_slider_count] = {
			"Lighting Boost",
			"Local Shadows",
			"Tone Compression",
			"Detail",
			"Coolness",
			"Warmness",
		};
		for (unsigned int i = 0; i < forge::nr::neural_slider_count; ++i)
		{
			int pct = static_cast<int>(std::lround(c.sliders.values[i] * 100.0f));
			ImGui::SetNextItemWidth(420.0f);
			if (ImGui::SliderInt(slider_labels[i], &pct, 0, 200, "%d %%", ImGuiSliderFlags_AlwaysClamp))
			{
				c.sliders.values[i] = static_cast<float>(pct) / 100.0f;
				changed = true;
			}
		}

		ImGui::BeginDisabled(c.sliders.is_default());
		if (ImGui::Button("Reset sliders"))
		{
			c.sliders.reset();
			changed = true;
		}
		ImGui::EndDisabled();
		ImGui::TreePop();
	}

	// True while the model produced a frame within the last second; the status keeps the values of its last frame
	bool nr_live(const forge::nr::status &st)
	{
		static uint64_t seen = 0;
		static ULONGLONG since = 0;
		const ULONGLONG now = GetTickCount64();
		if (st.frames != seen)
		{
			seen = st.frames;
			since = now;
		}
		return now - since < 1000;
	}

	void draw_nr(forge::nr::config &c, bool &changed)
	{
		const forge::nr::status st = forge::nr::get_status();
		ImGui::SeparatorText("DLSS 5 neural rendering");
		changed |= ImGui::Checkbox("DLSS 5", &c.enabled);
		ImGui::SameLine();
		if (st.failed)
		{
			ImGui::TextColored(colour_issue, "stopped: %s", st.reason);
			ImGui::SameLine();
			if (ImGui::SmallButton("Retry"))
				forge::nr::retry();
		}
		else if (!c.enabled)
			ImGui::TextDisabled("off");
		else if (st.active && !nr_live(st))
			ImGui::TextColored(colour_issue, "idle: no DLSS 5 frame in the last second");
		else if (st.active)
		{
			char gpu[64] = "";
			if (st.gpu_ms >= 0.0)
				snprintf(gpu, sizeof(gpu), ", %.2f ms GPU", st.gpu_ms);
			if (st.sync_ms >= 0.0)
				snprintf(gpu + std::strlen(gpu), sizeof(gpu) - std::strlen(gpu), ", %.2f ms sync", st.sync_ms);
			ImGui::TextColored(colour_ok, "running: %u pass%s, model %u x %u%s%s%s", st.passes, st.passes == 1 ? "" : "es", st.work_w, st.work_h, gpu,
				st.mask ? ", control mask" : "", st.rebuilding ? ", rebuilding" : "");
		}
		else if (st.reason[0] != '\0')
			ImGui::TextColored(colour_issue, "%s", st.reason);
		else
			ImGui::TextDisabled("starts at the next DLSS frame");

		if (st.d3d12_builtin)
			ImGui::TextColored(colour_issue, "FORGE_NR_BACKEND=d3d12 needs the DLL overrides d3d12,d3d12core=n. The model runs on Vulkan.");

		if (ImGui::Button("Reset DLSS 5 to defaults"))
		{
			c.reset_defaults();
			changed = true;
		}

		ImGui::BeginDisabled(!c.enabled);
		int position = static_cast<int>(c.selected_stage());
		ImGui::SetNextItemWidth(nr_width);
		if (ImGui::Combo("DLSS 5 stage", &position, "Before upscaling\0After upscaling\0Present\0"))
		{
			c.position = static_cast<forge::nr::stage>(position);
			changed = true;
		}
		ImGui::SetItemTooltip("Present runs before the game UI (after REST pre-UI effects).");
		const uint64_t input_effects = forge::ngx_hook::effects_in_dlss_input();
		if (c.selected_stage() != forge::nr::stage::present && input_effects != 0 && GetTickCount64() - input_effects < 2000)
			ImGui::TextColored(colour_issue, "ReShade effects reach DLSS input (e.g. a REST group on the last tonemap pass). Limit that group or use Present.");

		int passes = static_cast<int>(c.pass_count());
		ImGui::SetNextItemWidth(nr_width);
		if (ImGui::SliderInt("Passes", &passes, 1, static_cast<int>(c.pass_limit()), "%d", ImGuiSliderFlags_AlwaysClamp))
		{
			c.passes = static_cast<unsigned int>(passes);
			changed = true;
		}
		ImGui::SameLine();
		if (ImGui::Checkbox("Up to 30", &c.unlock_passes))
		{
			c.passes = c.pass_count();
			changed = true;
		}
		const bool mask_blend_supported = forge::nr::snippet_info().mask_blend;
		if (ImGui::BeginTabBar("##passes", ImGuiTabBarFlags_FittingPolicyScroll))
		{
			for (unsigned int i = 0; i < c.pass_count(); ++i)
			{
				char name[16];
				snprintf(name, sizeof(name), "Pass %u", i + 1);
				if (ImGui::BeginTabItem(name))
				{
					ImGui::PushID(static_cast<int>(i));
					draw_pass(c, i, mask_blend_supported, st, changed);
					ImGui::PopID();
					ImGui::EndTabItem();
				}
			}
			ImGui::EndTabBar();
		}

		ImGui::Spacing();
		draw_neural_sliders(c, changed, st);

		nr_heading("Developer Masking");
		forge::nr::masking &m = c.mask;
		changed |= ImGui::Checkbox("Developer masking", &m.enabled);
		ImGui::SetItemTooltip("Depth mask multiplying pass structure and tone.");
		ImGui::SameLine();
		ImGui::BeginDisabled(!m.enabled);
		changed |= ImGui::Checkbox("Show Masks", &m.show);
		ImGui::SetItemTooltip("Near band: blue. Far band: violet.");
		ImGui::SameLine();
		if (mask_blend_supported)
		{
			ImGui::SetNextItemWidth(220.0f);
			changed |= ImGui::Combo("##blend", &m.blend, "Mask only (automask off)\0Average with automask\0Minimum with automask\0Maximum with automask\0", -1);
		}
		else
			ImGui::TextDisabled("Mask only (this DLL has no blend modes)");
		if (ImGui::BeginTable("##groups", 4, ImGuiTableFlags_SizingStretchProp))
		{
			ImGui::TableSetupColumn("Group", ImGuiTableColumnFlags_WidthFixed, 150.0f);
			ImGui::TableSetupColumn("Structure", ImGuiTableColumnFlags_WidthStretch, 1.0f);
			ImGui::TableSetupColumn("Tone", ImGuiTableColumnFlags_WidthStretch, 1.0f);
			ImGui::TableSetupColumn("Distance", ImGuiTableColumnFlags_WidthStretch, 1.0f);
			ImGui::TableHeadersRow();
			changed |= mask_row("Near", m.near_band, true, &m.near_end, "up to %.0f");
			changed |= mask_row("Far", m.far_band, true, &m.far_start, "from %.0f");
			changed |= mask_row("Environment", m.environment, false, nullptr, nullptr);
			ImGui::EndTable();
		}
		ImGui::SetNextItemWidth(nr_width);
		changed |= snap_slider("Band feather", &m.feather, 0.0f, 2.0f, "%.2f octaves", ImGuiSliderFlags_AlwaysClamp);
		ImGui::EndDisabled();

		if (ImGui::TreeNode("Input and resolution"))
		{
			changed |= ImGui::Checkbox("Motion-guided history", &c.temporal);
			changed |= ImGui::Checkbox("Stabilize neural edits", &c.stabilize);
			ImGui::SetItemTooltip("Reduces flicker after upscaling. Requires SDR, motion-guided history and depth.\n"
				"Adds about 95 MiB at 4K. May soften moving details. Paused in side-by-side and inspection views.");
			if (c.stabilize)
			{
				if (c.selected_stage() != forge::nr::stage::after_upscaling || !c.temporal)
					ImGui::TextDisabled("Requires After upscaling and Motion-guided history");
				else if (st.active)
					ImGui::TextDisabled("Edit stabilization: %s", st.reprojecting ? "active" : st.stabilizing ? "starting" : "paused");
			}
			if (st.hdr)
			{
				ImGui::SetNextItemWidth(nr_width);
				changed |= ImGui::SliderFloat("Paper white", &c.paper_white, 0.1f, 16.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
			}
			float pct = c.work_scale * 100.0f;
			ImGui::SetNextItemWidth(nr_width);
			if (ImGui::SliderFloat("Model resolution", &pct, 25.0f, 200.0f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp))
			{
				c.work_scale = pct / 100.0f;
				changed = true;
			}
			ImGui::TreePop();
		}

		if (ImGui::TreeNode("Compare and inspect"))
		{
			changed |= ImGui::Checkbox("Apply model", &c.apply);
			ImGui::SetItemTooltip("Off shows the original frame while the model still runs.");
			ImGui::SetNextItemWidth(nr_width);
			changed |= ImGui::Combo("Compare", &c.compare, "Off\0Side by side\0Wipe\0", -1);
			if (c.compare == 2)
			{
				ImGui::SetNextItemWidth(nr_width);
				changed |= snap_slider("Split", &c.split, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp, 0.01f);
				ImGui::SameLine();
			}
			if (c.compare != 0)
				changed |= ImGui::Checkbox("Swap sides", &c.swap);
			ImGui::SetNextItemWidth(nr_width);
			changed |= ImGui::Combo("Debug view", &c.debug_view, "Off\0Model input\0Model output\0Difference x20\0", -1);
			changed |= ImGui::Checkbox("Frame log", &c.frame_log);
			ImGui::SetItemTooltip("Writes per-frame values to ffxiv-dlss-forge.log.");
			if (st.ready)
			{
				char guides[48] = "";
				if (st.guide_w != 0 && (st.guide_w != st.frame_w || st.guide_h != st.frame_h))
					snprintf(guides, sizeof(guides), ", guides %u x %u", st.guide_w, st.guide_h);
				ImGui::TextDisabled("%s%s%s, %s, %llu frames, %llu model builds, last 0x%08X", st.backend, guides,
					st.mask ? ", control mask" : "", st.hdr ? "HDR" : "display-referred", static_cast<unsigned long long>(st.frames), static_cast<unsigned long long>(st.creates), st.last_result);
			}
			ImGui::TreePop();
		}
		ImGui::EndDisabled();
	}

	void draw_desktop(forge::settings &s, bool &changed)
	{
		ImGui::SeparatorText("Display supersampling");
		const auto ds = forge::desktop::get();
		if (ds.native.w)
			ImGui::Text("Display  %u x %u @ %u Hz", ds.native.w, ds.native.h, ds.native.hz);
		else
			ImGui::TextDisabled("Waiting for the display");

		struct choice { unsigned int w = 0, h = 0; int smoothness = 0; };
		static unsigned int method = WINE_DSR_OFF, width = 0, height = 0;
		static choice last[WINE_DSR_NEURAL + 1]; // last choice per filter, by method
		static int smoothness = 0;
		static bool pending = false, smooth_active = false;
		// Without the Wine control, the driver owns the filter and Forge only picks the desktop mode.
		const bool live = ds.dsr_control;
		const int startup_smoothness = ds.dsr_startup_smoothness;
		const unsigned int selected_w = s.desktop_w ? s.desktop_w : ds.original.w;
		const unsigned int selected_h = s.desktop_h ? s.desktop_h : ds.original.h;
		unsigned int current_method = s.dsr_method;
		if (current_method == WINE_DSR_AUTO)
			current_method = !selected_w || (selected_w == ds.native.w && selected_h == ds.native.h) ? WINE_DSR_OFF :
				ds.dsr.active_method == WINE_DSR_NEURAL ? WINE_DSR_NEURAL : WINE_DSR_GAUSSIAN;
		const unsigned int wanted_w = current_method == WINE_DSR_OFF ? ds.native.w : selected_w;
		const unsigned int wanted_h = current_method == WINE_DSR_OFF ? ds.native.h : selected_h;
		const auto saved_smoothness = [&](unsigned int value) { return forge::filter_smoothness(s, value, startup_smoothness); };
		if (!pending && !smooth_active)
		{
			method = current_method;
			width = selected_w;
			height = selected_h;
			smoothness = saved_smoothness(method);
			last[WINE_DSR_GAUSSIAN] = { s.dsr_w, s.dsr_h, saved_smoothness(WINE_DSR_GAUSSIAN) };
			last[WINE_DSR_NEURAL] = { s.dldsr_w, s.dldsr_h, saved_smoothness(WINE_DSR_NEURAL) };
		}
		const auto remember = [&] {
			if (method != WINE_DSR_OFF) last[method] = { width, height, smoothness };
		};
		const auto eligible = [&](const forge::desktop::mode &m) {
			return m.w > ds.native.w && m.h > ds.native.h &&
				(method != WINE_DSR_NEURAL || forge::desktop::neural_mode(m, ds.native));
		};
		const auto select_resolution = [&] {
			for (unsigned int i = 0; i < ds.count; ++i)
				if (eligible(ds.modes[i]) && ds.modes[i].w == width && ds.modes[i].h == height) return;
			width = height = 0;
			for (unsigned int i = 0; i < ds.count; ++i)
			{
				const auto &m = ds.modes[i];
				if (!eligible(m)) continue;
				if (!width || (m.w == (static_cast<uint64_t>(ds.native.w) * 15000 + 5000) / 10000 &&
					m.h == (static_cast<uint64_t>(ds.native.h) * 15000 + 5000) / 10000))
				{
					width = m.w;
					height = m.h;
				}
			}
		};
		const bool neural = ds.dsr_control && ds.physical && (ds.dsr.capabilities & WINE_DSR_CAP_NEURAL);
		const char *names[] = {"Off", "DSR", "DL-DSR"};
		for (unsigned int i = WINE_DSR_OFF; live && i <= WINE_DSR_NEURAL; ++i)
		{
			if (i != WINE_DSR_OFF) ImGui::SameLine();
			ImGui::BeginDisabled(i == WINE_DSR_NEURAL && !neural);
			if (ImGui::RadioButton(names[i - WINE_DSR_OFF], method == i) && method != i)
			{
				remember();
				method = i;
				pending = true;
				if (method == WINE_DSR_OFF)
					smoothness = saved_smoothness(method);
				else
				{
					smoothness = last[method].smoothness;
					if (last[method].w)
					{
						width = last[method].w;
						height = last[method].h;
					}
					select_resolution();
				}
			}
			ImGui::EndDisabled();
			if (i == WINE_DSR_NEURAL && !neural && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
				ImGui::SetTooltip("Needs a supported NVIDIA GPU and DL-DSR assets.");
		}

		bool valid = method == WINE_DSR_OFF, larger = false;
		for (unsigned int i = 0; i < ds.count; ++i)
		{
			valid |= eligible(ds.modes[i]) && ds.modes[i].w == width && ds.modes[i].h == height;
			larger |= ds.modes[i].w > ds.native.w && ds.modes[i].h > ds.native.h;
		}
		char preview[96];
		const auto resolution_text = [&](char *text, size_t size, unsigned int w, unsigned int h) {
			const double factor = ds.native.w && ds.native.h ? static_cast<double>(w) * h / (static_cast<double>(ds.native.w) * ds.native.h) : 0.0;
			snprintf(text, size, "%u x %u - %.2fx", w, h, factor);
		};
		if (method == WINE_DSR_OFF) snprintf(preview, sizeof(preview), "Native");
		else if (width == 0 || height == 0) snprintf(preview, sizeof(preview), "Unavailable");
		else
		{
			resolution_text(preview, sizeof(preview), width, height);
			if (!valid) std::strcat(preview, " (unavailable)");
		}
		ImGui::BeginDisabled(live && method == WINE_DSR_OFF);
		ImGui::SetNextItemWidth(420.0f);
		if (ImGui::BeginCombo("Game output", preview))
		{
			if (!live && ImGui::Selectable("Native", method == WINE_DSR_OFF))
			{
				method = WINE_DSR_OFF;
				valid = true;
				pending = true;
			}
			for (unsigned int i = 0; i < ds.count; ++i)
			{
				const auto &m = ds.modes[i];
				if (!eligible(m)) continue;
				char label[96];
				resolution_text(label, sizeof(label), m.w, m.h);
				if (ImGui::Selectable(label, m.w == width && m.h == height))
				{
					if (!live) method = WINE_DSR_GAUSSIAN;
					width = m.w;
					height = m.h;
					valid = true;
					pending = true;
				}
			}
			ImGui::EndCombo();
		}
		ImGui::EndDisabled();

		smooth_active = false;
		if (live)
		{
			ImGui::BeginDisabled(method == WINE_DSR_OFF);
			ImGui::SetNextItemWidth(420.0f);
			const bool smooth_changed = ImGui::SliderInt("Smoothness", &smoothness, 0, 100, "%d %%", ImGuiSliderFlags_AlwaysClamp);
			smooth_active = ImGui::IsItemActive();
			if (!pending && (ImGui::IsItemDeactivatedAfterEdit() || (smooth_changed && !smooth_active)))
			{
				s.dsr_method = method;
				(method == WINE_DSR_NEURAL ? s.dldsr_smoothness : s.dsr_smoothness) = smoothness;
				changed = true;
			}
			ImGui::SetItemTooltip("%s", method == WINE_DSR_NEURAL ?
				"Higher reduces sharpening; applies on release." : "Higher softens the filter; applies on release.");
			ImGui::EndDisabled();
		}

		if (pending)
		{
			ImGui::BeginDisabled(!valid || (method == WINE_DSR_NEURAL && !neural));
			if (ImGui::Button("Apply display settings"))
			{
				remember();
				s.dsr_method = method;
				s.desktop_w = width;
				s.desktop_h = height;
				s.dsr_w = last[WINE_DSR_GAUSSIAN].w;
				s.dsr_h = last[WINE_DSR_GAUSSIAN].h;
				s.dldsr_w = last[WINE_DSR_NEURAL].w;
				s.dldsr_h = last[WINE_DSR_NEURAL].h;
				if (live)
				{
					s.dsr_smoothness = last[WINE_DSR_GAUSSIAN].smoothness;
					s.dldsr_smoothness = last[WINE_DSR_NEURAL].smoothness;
				}
				changed = true;
				pending = false;
			}
			ImGui::EndDisabled();
			ImGui::SameLine();
			if (ImGui::Button("Cancel display changes")) pending = false;
		}

		if (live && ds.dsr_error == ERROR_NOT_READY)
			ImGui::TextDisabled("Waiting for the game's Vulkan surface");
		else if (live && ds.dsr_error)
			ImGui::TextColored(colour_issue, "Display control failed with error %lu", ds.dsr_error);
		else if (live && ds.dsr.applied_generation != ds.dsr.generation)
			ImGui::TextDisabled("Applying display settings");
		else if (ds.switched && !ds.borderless)
			ImGui::TextColored(colour_issue, "The game needs Borderless Windowed mode.");
		else if (wanted_w && (ds.current.w != wanted_w || ds.current.h != wanted_h ||
			 (ds.borderless && (ds.buffer_w != wanted_w || ds.buffer_h != wanted_h))))
			ImGui::TextDisabled("Updating game output");
		else if (!live)
		{
			if (ds.attached && !larger)
				ImGui::TextDisabled("%ls lists no mode above %u x %u", ds.device, ds.native.w, ds.native.h);
		}
		else if (ds.dsr.reason == WINE_DSR_WAITING)
			ImGui::TextDisabled("Waiting for presentation");
		else if (ds.dsr.reason != WINE_DSR_READY && ds.dsr.reason != WINE_DSR_NATIVE && ds.dsr.reason != WINE_DSR_DISABLED)
			ImGui::TextColored(colour_issue, "%s: %s", ds.dsr.active_method == WINE_DSR_GAUSSIAN ? "DSR fallback" : "Downsampling unavailable",
				forge::desktop::dsr_reason(ds.dsr.reason));
		else if (ds.dsr.active_method == WINE_DSR_NEURAL || ds.dsr.active_method == WINE_DSR_GAUSSIAN)
			ImGui::TextColored(colour_ok, "%s active", ds.dsr.active_method == WINE_DSR_NEURAL ? "DL-DSR" : "DSR");
		else if (current_method != WINE_DSR_OFF)
			ImGui::TextColored(colour_issue, "Downsampling is inactive on this presentation path");
		if (ds.reason[0]) ImGui::TextColored(colour_issue, "%s", ds.reason);
	}

	// FileVersion of the loaded DLSS SR snippet, read once it is loaded
	const char *dlss_version()
	{
		static char version[32] = {};
		static ULONGLONG last_try = 0;
		if (version[0] != 0)
			return version;
		const ULONGLONG now = GetTickCount64();
		if (now - last_try < 2000)
			return "";
		last_try = now;
		const HMODULE m = GetModuleHandleW(L"nvngx_dlss.dll");
		wchar_t path[MAX_PATH] = {};
		if (m == nullptr || GetModuleFileNameW(m, path, MAX_PATH) == 0)
			return "";
		forge::nr::read_file_version(path, version, sizeof(version));
		return version;
	}

	// The on-screen indicator, bottom left, every frame after the effects
	void on_reshade_overlay(reshade::api::effect_runtime *)
	{
		const forge::settings s = forge::get_settings();
		if (!s.indicator)
			return;
		const forge::ngx_hook::stats st = forge::ngx_hook::get_stats();
		const forge::nr::status ns = forge::nr::get_status();
		char line1[200] = {}, line2[200] = {};
		const auto &f = st.feature;
		if (f.valid)
		{
			const int perf = f.eff_perf >= 0 && f.eff_perf < 6 ? f.eff_perf : 0;
			if (st.render_w == f.eff_out_w && st.render_h == f.eff_out_h)
				snprintf(line1, sizeof(line1), "DLSS %s  preset %c  %u x %u  %s", dlss_version(), ngx::preset_letter(f.eff_presets[perf]),
					f.eff_out_w, f.eff_out_h, ngx::perf_quality_label(f.eff_perf));
			else
				snprintf(line1, sizeof(line1), "DLSS %s  preset %c  %u x %u -> %u x %u  %s", dlss_version(), ngx::preset_letter(f.eff_presets[perf]),
					st.render_w, st.render_h, f.eff_out_w, f.eff_out_h, ngx::perf_quality_label(f.eff_perf));
		}
		else
		{
			snprintf(line1, sizeof(line1), "DLSS %s  no feature", dlss_version());
		}
		if (s.enabled)
		{
			if (ns.active)
			{
				const char *network = ns.pass[0].network[0] ? ns.pass[0].network : "?";
				char timing[32] = "";
				if (ns.gpu_ms >= 0.0)
					snprintf(timing, sizeof(timing), "  %.1f ms", ns.gpu_ms);
				snprintf(line2, sizeof(line2), "DLSS 5  %.40s  %u pass%s  %u x %u%s", network, ns.passes, ns.passes == 1 ? "" : "es", ns.work_w, ns.work_h, timing);
			}
			else if (s.nr.enabled)
			{
				snprintf(line2, sizeof(line2), "DLSS 5  %s", ns.failed ? ns.reason : "starting");
			}
		}
		ImDrawList *dl = ImGui::GetForegroundDrawList(nullptr);
		if (dl == nullptr)
			return;
		const float line_h = ImGui::GetFontSize() + 2.0f;
		const ImVec2 display = ImGui::GetIO().DisplaySize;
		float y = display.y - 10.0f - line_h * (line2[0] ? 2.0f : 1.0f);
		const char *lines[2] = { line1, line2 };
		for (int i = 0; i < 2; ++i)
		{
			if (lines[i][0] == 0)
				continue;
			dl->AddText(ImVec2(11.0f, y + 1.0f), IM_COL32(0, 0, 0, 220), lines[i], nullptr);
			dl->AddText(ImVec2(10.0f, y), IM_COL32(120, 255, 120, 255), lines[i], nullptr);
			y += line_h;
		}
	}

	bool check_updates = true;
	forge::updates::session update;

	void draw_version()
	{
		ImGui::TextDisabled("DLSS Forge %s", forge::updates::installed);
		const auto &latest = update.latest;
		if (forge::updates::newer(latest.tag))
		{
			char label[64];
			snprintf(label, sizeof(label), "%s available", latest.tag);
			ImGui::SameLine();
			ImGui::TextLinkOpenURL(label, forge::updates::releases);
		}
	}

	void draw_update_controls()
	{
		using phase = forge::updates::session::phase;
		if (ImGui::Checkbox("Check for updates at startup", &check_updates))
			reshade::set_config_value(nullptr, section, "CheckForUpdates", check_updates);
		ImGui::SetItemTooltip("Check GitHub once when the game starts.");
		ImGui::BeginDisabled(update.status == phase::checking);
		if (ImGui::Button("Check now"))
			update.check();
		ImGui::EndDisabled();
		if (update.status == phase::checking)
		{
			ImGui::SameLine();
			ImGui::TextDisabled("Checking...");
		}
		else if (update.status == phase::failed)
		{
			ImGui::SameLine();
			ImGui::TextUnformatted("Update check failed.");
		}
		else if (update.status == phase::complete)
		{
			ImGui::SameLine();
			if (forge::updates::newer(update.latest.tag))
				ImGui::TextLinkOpenURL(update.latest.tag, forge::updates::releases);
			else
				ImGui::TextUnformatted("Up to date");
		}
	}

	void draw_overlay(reshade::api::effect_runtime *)
	{
		draw_version();
		const forge::settings before = forge::get_settings();
		forge::settings s = before;
		const forge::ngx_hook::stats st = forge::ngx_hook::get_stats();
		bool changed = false;

		if (forge::desktop::available())
			draw_desktop(s, changed);
		ImGui::SeparatorText("DLSS");

		changed |= ImGui::Checkbox("Forge active", &s.enabled);
		ImGui::SameLine();
		if (!st.hooked)
			ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "NGX hook not installed. See ffxiv-dlss-forge.log.");
		else if (!s.enabled)
			ImGui::TextDisabled("off");
		else if (!st.feature.valid)
			ImGui::TextDisabled("waiting for DLSS. Select NVIDIA DLSS in Graphics Settings.");
		else
			ImGui::TextColored(colour_ok, "active");

		ImGui::BeginDisabled(!s.enabled);

		ImGui::SeparatorText("Render resolution");
		int lock = static_cast<int>(s.lock);
		changed |= ImGui::RadioButton("DLAA (render = output)", &lock, 1);
		changed |= ImGui::RadioButton("DLSS upscaling", &lock, 2);
		ImGui::SameLine();
		ImGui::SetNextItemWidth(200.0f);
		int level = -1;
		for (int i = 0; i < 4; ++i)
			if (std::fabs(levels[i].scale - s.render_scale) < 0.05f)
				level = i;
		if (ImGui::Combo("##level", &level, [](void *, int i) { return levels[i].label; }, nullptr, 4, -1))
		{
			lock = 2;
			s.render_scale = levels[level].scale;
			changed = true;
		}
		ImGui::SameLine();
		ImGui::SetNextItemWidth(160.0f);
		if (ImGui::SliderFloat("##scale", &s.render_scale, 33.4f, 100.0f, "%.1f %%", ImGuiSliderFlags_AlwaysClamp))
		{
			lock = 2;
			changed = true;
		}
		const bool scale_active = ImGui::IsItemActive();
		const bool scale_released = ImGui::IsItemDeactivatedAfterEdit();
		changed |= ImGui::RadioButton("Game decides (in-game scale + dynamic resolution)", &lock, 0);
		s.lock = static_cast<forge::render_lock>(lock);
		if (st.feature.valid && (st.render_w != st.feature.eff_out_w || st.render_h != st.feature.eff_out_h))
			ImGui::TextDisabled("Scene resolution  %u x %u", st.render_w, st.render_h);

		ImGui::SeparatorText("DLSS model");
		int preset_index = 0;
		for (int i = 0; i < static_cast<int>(sizeof(presets) / sizeof(presets[0])); ++i)
			if (presets[i].value == s.preset)
				preset_index = i;
		ImGui::SetNextItemWidth(420.0f);
		if (ImGui::Combo("Preset", &preset_index, [](void *, int i) { return presets[i].label; }, nullptr, static_cast<int>(sizeof(presets) / sizeof(presets[0])), -1))
		{
			s.preset = presets[preset_index].value;
			changed = true;
		}
		int exposure = static_cast<int>(s.exposure);
		ImGui::SetNextItemWidth(420.0f);
		if (ImGui::Combo("Exposure", &exposure, "As the game sets it\0DLSS auto-exposure on\0DLSS auto-exposure off\0", -1))
		{
			s.exposure = static_cast<forge::exposure_mode>(exposure);
			changed = true;
		}

		changed |= ImGui::Checkbox("DLSS on-screen indicator", &s.indicator);

		draw_nr(s.nr, changed);
		ImGui::EndDisabled();
		ImGui::Spacing();
		static bool pending_scale_resetup = false;
		if (changed)
		{
			forge::set_settings(s);
			save_settings(forge::get_settings());
			if (before.lock != s.lock || before.enabled != s.enabled || (!scale_active && before.render_scale != s.render_scale))
			{
				pending_scale_resetup = false;
				forge::desktop::resetup();
			}
			else if (scale_active && before.render_scale != s.render_scale)
			{
				pending_scale_resetup = true;
			}
		}
		if (pending_scale_resetup && (scale_released || !scale_active))
		{
			pending_scale_resetup = false;
			forge::desktop::resetup();
		}

		if (ImGui::TreeNode("Diagnostics"))
		{
			draw_update_controls();
			const auto ds = forge::desktop::get();
			if (ds.attached)
			{
				// Each size once: window, buffer and the Wine image appear only where they differ
				char sizes[160] = "";
				int n = snprintf(sizes, sizeof(sizes), "Desktop %u x %u", ds.current.w, ds.current.h);
				if (ds.client_w != ds.current.w || ds.client_h != ds.current.h)
					n += snprintf(sizes + n, sizeof(sizes) - n, ", window %u x %u", ds.client_w, ds.client_h);
				if (ds.buffer_w != ds.client_w || ds.buffer_h != ds.client_h)
					snprintf(sizes + n, sizeof(sizes) - n, ", buffer %u x %u", ds.buffer_w, ds.buffer_h);
				ImGui::TextUnformatted(sizes);
				if (ds.dsr_control)
				{
					char image[64] = "";
					if (ds.dsr.source_width != ds.dsr.target_width || ds.dsr.source_height != ds.dsr.target_height)
						snprintf(image, sizeof(image), ", image %u x %u -> %u x %u", ds.dsr.source_width, ds.dsr.source_height,
							ds.dsr.target_width, ds.dsr.target_height);
					ImGui::Text("Wine: method %u, active %u, smoothness %u%%%s, generation %u/%u, result %d",
						ds.dsr.method, ds.dsr.active_method, ds.dsr.active_smoothness, image, ds.dsr.applied_generation, ds.dsr.generation, ds.dsr.result);
				}
			}
			const auto &f = st.feature;
			char buf[160];
			if (f.valid)
			{
				float lo = st.history_count > 0 ? 1000.0f : 0.0f, hi = 0.0f;
				for (int i = 0; i < st.history_count; ++i)
				{
					const float v = st.history[(st.history_pos - 1 - i + forge::ngx_hook::history_size) % forge::ngx_hook::history_size];
					lo = v < lo ? v : lo;
					hi = v > hi ? v : hi;
				}
				snprintf(buf, sizeof(buf), "render scale, last %d evaluations: %.1f .. %.1f %%  (%llu size changes)", st.history_count, lo, hi, static_cast<unsigned long long>(st.render_size_changes));
				ImGui::PlotLines("##hist", st.history, forge::ngx_hook::history_size, st.history_pos, buf, 0.0f, 105.0f, ImVec2(0.0f, 60.0f), sizeof(float));

				// Rendered size now -> DLSS output; the feature's input size and the share only where they add something
				char pipeline[160] = "";
				int pn = snprintf(pipeline, sizeof(pipeline), "Pipeline       %u x %u  ->  DLSS %u x %u", st.render_w, st.render_h, f.eff_out_w, f.eff_out_h);
				if (st.render_w != f.eff_out_w || st.render_h != f.eff_out_h)
					pn += snprintf(pipeline + pn, sizeof(pipeline) - pn, "  (%.1f %%)", f.eff_out_w ? 100.0 * st.render_w / f.eff_out_w : 0.0);
				if (f.game_in_w != st.render_w || f.game_in_h != st.render_h)
					snprintf(pipeline + pn, sizeof(pipeline) - pn, ", feature input %u x %u", f.game_in_w, f.game_in_h);
				ImGui::TextUnformatted(pipeline);
				preset_text(buf, sizeof(buf), f.eff_presets);
				const double ratio = st.render_w != 0 ? static_cast<double>(f.eff_out_w) / st.render_w : 0.0;
				ImGui::Text("Running        %s (%.2f:1), %s", ngx::perf_quality_label(f.eff_perf), ratio, buf);
				flags_text(buf, sizeof(buf), f.eff_flags);
				ImGui::Text("Flags          %s", buf);
				preset_text(buf, sizeof(buf), f.game_presets);
				char asked[64] = "";
				if (f.game_in_w != st.render_w || f.game_in_h != st.render_h || f.game_out_w != f.eff_out_w || f.game_out_h != f.eff_out_h)
					snprintf(asked, sizeof(asked), "%u x %u -> %u x %u, ", f.game_in_w, f.game_in_h, f.game_out_w, f.game_out_h);
				ImGui::TextDisabled("Game asked for %s%s, %s", asked, ngx::perf_quality_label(f.game_perf), buf);
				flags_text(buf, sizeof(buf), f.game_flags);
				ImGui::TextDisabled("Game flags     %s%s", buf, f.game_output_subrects ? ", output subrects" : "");
				ImGui::TextDisabled("Feature        %s, re-creates %llu", f.using_own_feature ? "forge-created" : "game-created",
					static_cast<unsigned long long>(f.recreates));
			}
			if (st.optimal_calls != 0)
			{
				// The answer once; NGX's own size only where it differs from the answer
				char ngx_size[48] = "";
				if (st.opt_ngx_w != st.opt_ret_w || st.opt_ngx_h != st.opt_ret_h)
					snprintf(ngx_size, sizeof(ngx_size), ", NGX %u x %u", st.opt_ngx_w, st.opt_ngx_h);
				ImGui::TextDisabled("Size query     %s: %s %u x %u%s, dynamic %u..%u x %u..%u",
					ngx::perf_quality_label(st.opt_perf), st.opt_overridden ? "locked to" : "game uses", st.opt_ret_w, st.opt_ret_h, ngx_size,
					st.opt_ngx_min_w, st.opt_ngx_max_w, st.opt_ngx_min_h, st.opt_ngx_max_h);
			}
			ImGui::TextDisabled("Evaluations    %llu (resets %llu), jitter %.3f %.3f, last 0x%08X",
				static_cast<unsigned long long>(st.evaluations), static_cast<unsigned long long>(st.resets),
				st.jitter_x, st.jitter_y, st.last_result);
			ImGui::TextDisabled("NGX core       %s (%u entry points routed%s)", st.core_path[0] ? st.core_path : "not loaded yet", st.resolved, st.callback_wrapped ? ", size query wrapped" : "");
			if (st.last_error[0] != '\0')
				ImGui::TextColored(colour_issue, "Last issue: %s", st.last_error);

			ImGui::Spacing();
			if (ImGui::TreeNode("Debug"))
			{
				forge::settings d = forge::get_settings();
				bool debug_changed = ImGui::Checkbox("Motion capture", &d.motion_capture);
				ImGui::SetItemTooltip("Captures diagnostics into forge-captures (session only).");
				ImGui::SetNextItemWidth(260.0f);
				debug_changed |= ImGui::Combo("Capture test", &d.motion_capture_test,
					"Static scene\0Camera pan\0Moving character\0Resolution change\0DLSS upscaling\0NR comparison\0ReShade comparison\0Other\0");
				if (debug_changed)
					forge::set_settings(d);
				const auto capture = forge::motion_diagnostics::get_status();
				if (capture.folder[0] != 0) ImGui::TextWrapped("Capture: %s", capture.folder);
				if (capture.active || capture.frames || capture.surfaces)
					ImGui::Text("Frames %llu, measured %llu, surfaces %llu, dropped %llu, copies %.0f MiB", static_cast<unsigned long long>(capture.frames),
						static_cast<unsigned long long>(capture.measured), static_cast<unsigned long long>(capture.surfaces), static_cast<unsigned long long>(capture.dropped), capture.memory_mib);
				if (capture.issue[0] != 0) ImGui::TextWrapped("Capture: %s", capture.issue);
				ImGui::TreePop();
			}
			ImGui::TreePop();
		}
	}

	// ReShade docks add-on windows only into a fresh layout; with a saved layout, join the Home tab's dock node.
	void dock_into_reshade_tabs()
	{
		size_t size = 0;
		reshade::get_config_value(nullptr, "OVERLAY", "Window", nullptr, &size);
		if (size == 0)
			return;
		std::string data(size, '\0');
		reshade::get_config_value(nullptr, "OVERLAY", "Window", data.data(), &size);
		std::vector<std::string> lines;
		for (size_t i = 0, start = 0; i <= data.size(); ++i)
			if (i == data.size() || data[i] == '\0')
			{
				if (i > start)
					lines.emplace_back(data, start, i - start);
				start = i + 1;
			}

		std::string home_dock;
		bool in_home = false, in_forge = false, forge_docked = false;
		std::vector<std::string> kept;
		int siblings = 0;
		for (const std::string &l : lines)
		{
			if (!l.empty() && l[0] == '[')
			{
				in_home = l == "[Window][###home]";
				in_forge = l == "[Window][DLSS Forge]";
			}
			else if (in_home && l.rfind("DockId=", 0) == 0)
			{
				home_dock = l.substr(7, l.find(',') == std::string::npos ? std::string::npos : l.find(',') - 7);
			}
			else if (in_forge && l.rfind("DockId=", 0) == 0)
			{
				forge_docked = true;
			}
			if (!in_forge)
				kept.push_back(l);
		}
		if (forge_docked || home_dock.empty())
			return; // docked somewhere already (the user's choice), or no tab bar to join
		lines.swap(kept);
		for (const std::string &l : lines)
			if (l.rfind("DockId=" + home_dock + ",", 0) == 0)
				siblings++;

		lines.emplace_back("[Window][DLSS Forge]");
		lines.emplace_back("Collapsed=0");
		lines.emplace_back("DockId=" + home_dock + "," + std::to_string(siblings));
		std::string out;
		for (const std::string &l : lines)
		{
			out += l;
			out += '\0';
		}
		reshade::set_config_value(nullptr, "OVERLAY", "Window", out.data(), out.size());
		FORGE_LOG("docked the DLSS Forge window into ReShade's tab bar (dock %s)", home_dock.c_str());
	}

	void control_paths(HMODULE module);

	void init(HMODULE module)
	{
		wchar_t path[MAX_PATH] = {};
		GetModuleFileNameW(module, path, MAX_PATH);
		wchar_t *dot = wcsrchr(path, L'.');
		if (dot != nullptr)
			wcscpy(dot, L".log");
		forge::log::open(path);
		FORGE_LOG("FFXIV DLSS Forge %s (built " __DATE__ " " __TIME__ ")", forge::updates::installed);
		control_paths(module);
		check_updates = read_int("CheckForUpdates", 1) != 0;

		forge::ngx_hook::claim_indicator();
		load_settings();
		dock_into_reshade_tabs();
		const forge::settings s = forge::get_settings();
		forge::ngx_hook::set_indicator_registry(false); // NVIDIA's indicator stays off; ours is drawn after the effects
		FORGE_LOG("settings: active=%d lock=%d scale=%.1f preset=%c exposure=%d desktop=%ux%u indicator=%d",
			s.enabled, static_cast<int>(s.lock), s.render_scale, ngx::preset_letter(s.preset), static_cast<int>(s.exposure),
			s.desktop_w, s.desktop_h, s.indicator);
		const forge::nr::tuning t = s.nr.resolve(0);
		FORGE_LOG("DLSS 5: on=%d stage=%d temporal=%d stabilize=%d passes=%u network=%u model=%c intensity=%.2f structure=%.2f tone=%.2f automask=%d character=%.2f resolution=%.0f%% mask=%d blend=%d",
			s.nr.enabled, static_cast<int>(s.nr.selected_stage()), s.nr.temporal, s.nr.stabilize, s.nr.pass_count(), t.preset, 'A' + static_cast<char>(t.style),
			t.intensity, t.structure, t.tone, t.auto_mask, t.skin, s.nr.work_scale * 100.0f, s.nr.mask.enabled, s.nr.mask.blend);

		forge::ngx_hook::install(GetModuleHandleW(nullptr));
	}

	void on_init_swapchain(reshade::api::swapchain *swapchain, bool)
	{
		if (swapchain->get_device()->get_api() == reshade::api::device_api::d3d11)
			forge::desktop::attach(static_cast<HWND>(swapchain->get_hwnd()));
	}

	// Present-stage DLSS 5 keeps one order with ReShade's effects in every frame. With game UI, the model runs right
	// before the first UI draw: after the effects an add-on such as REST renders before the UI, ahead of ReShade's own
	// pass at present. Without UI, it runs in the present callback, behind the other add-ons' (g_present_last) and ahead
	// of ReShade's own pass. When the frames with UI had add-on effects ahead of the model, it waits for ReShade's own
	// pass instead: REST renders nothing in a frame without UI, and that pass renders those effects.
	reshade::api::effect_runtime *g_runtime = nullptr;
	std::atomic<uint32_t> g_addon_techniques { 0 }; // add-on effects since the last present, outside ReShade's own pass
	thread_local bool t_in_pass = false;            // this thread runs a render_effects pass
	std::atomic<DWORD> g_present_thread { 0 };      // the thread of Forge's present callback
	std::atomic<uint64_t> g_effects_eval { 0 };     // the DLSS evaluation during which an add-on last rendered effects on the render thread
	std::atomic<int> g_ui_effects_first { -1 };     // the last frame with UI had add-on effects ahead of the model (-1: none yet)
	// Present-thread state
	bool g_after_present = false;                   // between Forge's present callback and the end of ReShade's present
	bool g_effects_before_present = false;          // a render_effects pass finished before Forge's present callback
	bool g_nr_deferred = false;                     // Present-stage DLSS 5 waits for ReShade's pass of this frame

	// One log line per change of the DLSS 5 state and of the point where the Present stage ran
	struct
	{
		int on = -1, stage = -1;
		unsigned int passes = 0;
	} g_nr_logged;
	std::atomic<int> g_logged_path { -1 };

	void log_nr_state(const forge::settings &s)
	{
		const int on = s.enabled && s.nr.enabled ? 1 : 0;
		const int stage = static_cast<int>(s.nr.selected_stage());
		const unsigned int passes = s.nr.pass_count();
		if (on == g_nr_logged.on && (on == 0 || (stage == g_nr_logged.stage && passes == g_nr_logged.passes)))
			return;
		g_nr_logged.on = on;
		g_nr_logged.stage = stage;
		g_nr_logged.passes = passes;
		g_logged_path = -1;
		static const char *const names[] = { "before upscaling (DLSS input)", "after upscaling (DLSS output)", "present" };
		if (on)
			FORGE_LOG("DLSS 5 on: stage %s, %u pass%s", names[stage], passes, passes == 1 ? "" : "es");
		else
			FORGE_LOG("DLSS 5 off");
	}

	// 0 present callback after add-on effects, 1 present callback without effects before it, 2 after ReShade's effect
	// pass, 3 skipped: the pass Forge waited for did not come, 4 before the game's UI on its render thread
	void log_present_path(int path, DWORD thread = 0)
	{
		if (g_logged_path.exchange(path) == path)
			return;
		static const char *const names[] = {
			"in the present callback, after the effects an add-on rendered (REST or render_effects); no game UI this frame",
			"in the present callback, with no add-on effects before it; no game UI this frame",
			"after ReShade's own effect pass, before the overlay; no game UI this frame",
			"skipped this frame: ReShade's effect pass did not come",
			"right before the game's first UI draw, on its render thread" };
		FORGE_LOG("Present stage runs %s (thread %lu)", names[path], thread != 0 ? thread : GetCurrentThreadId());
	}
	uint64_t g_deferred_frame = 0;                  // the frame the deferred present shows
	bool g_present_last = false;                    // the present and draw callbacks are registered after the other add-ons'
	void register_behind_addons();

	void on_init_effect_runtime(reshade::api::effect_runtime *runtime)
	{
		g_runtime = runtime;
		// Every add-on registered its callbacks when it loaded, and the game draws nothing before its swapchain exists
		if (!g_present_last)
			register_behind_addons();
	}

	void on_destroy_effect_runtime(reshade::api::effect_runtime *runtime)
	{
		forge::motion::unbind(runtime);
		if (g_runtime == runtime)
			g_runtime = nullptr;
	}

	void on_begin_effects(reshade::api::effect_runtime *, reshade::api::command_list *, reshade::api::resource_view, reshade::api::resource_view)
	{
		t_in_pass = true;
	}

	// FFXIV's UI pixel shaders by the CRC32 of their bytecode, the numbers REST's FFXIV configuration and FFXIVRender use
	// for the UI pass. The game draws the UI after its scene, post-processing and REST's pre-UI effects.
	constexpr uint32_t ui_shader_crcs[] = { 3865947726u, 2966694105u, 3759127293u, 1898885941u, 4076256744u, 3915247300u, 1823062889u };
	std::atomic<uint64_t> g_ui_shaders[32] = {}; // exact pipeline handles, read without a lock

	// Writers count distinct handles under g_shader_lock. Only an empty bucket rules out a match;
	// collisions still go through the full handle lookup. Mix the aligned D3D11 pointers into the high bits.
	SRWLOCK g_shader_lock = SRWLOCK_INIT;
	struct shader_bucket
	{
		std::atomic<size_t> iris { 0 }, ui { 0 };
	};
	constexpr unsigned shader_bucket_bits = 8;
	shader_bucket g_shader_buckets[1u << shader_bucket_bits];

	shader_bucket &bucket_for(uint64_t handle)
	{
		return g_shader_buckets[(handle * 0x9E3779B97F4A7C15ull) >> (64 - shader_bucket_bits)];
	}

	uint32_t crc32(const void *data, size_t size)
	{
		static const auto table = [] {
			std::array<uint32_t, 256> t {};
			for (uint32_t i = 0; i < 256; ++i)
			{
				uint32_t c = i;
				for (int k = 0; k < 8; ++k)
					c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
				t[i] = c;
			}
			return t;
		}();
		uint32_t crc = 0xFFFFFFFFu;
		for (const uint8_t *p = static_cast<const uint8_t *>(data), *end = p + size; p != end; ++p)
			crc = (crc >> 8) ^ table[(crc ^ *p) & 0xFF];
		return ~crc;
	}

	bool is_ui_shader(uint64_t handle)
	{
		if (!handle || !bucket_for(handle).ui.load(std::memory_order_acquire))
			return false;
		for (const std::atomic<uint64_t> &slot : g_ui_shaders)
			if (slot.load(std::memory_order_relaxed) == handle)
				return true;
		return false;
	}

	// Present stage before the game's UI. On the frame's first UI draw on the immediate context, the game's render
	// thread, the render target holds the finished scene with REST's pre-UI effects. The model processes it there, and
	// the game then draws its UI over the result. Frames without a UI draw keep the Present stage in the present callback.
	std::atomic<reshade::api::command_list *> g_immediate { nullptr }; // the game's immediate context (ReShade's command list)
	using forge::nr::eye_layout;
	std::unordered_map<uint64_t, eye_layout> g_iris_shaders;
	std::atomic<eye_layout> g_imm_iris { eye_layout::none };

	eye_layout iris_layout(uint64_t handle)
	{
		if (!handle || !bucket_for(handle).iris.load(std::memory_order_acquire) || !forge::eye_tracking_enabled())
			return eye_layout::none;
		AcquireSRWLockShared(&g_shader_lock);
		const auto it = g_iris_shaders.find(handle);
		const auto layout = it == g_iris_shaders.end() ? eye_layout::none : it->second;
		ReleaseSRWLockShared(&g_shader_lock);
		return layout;
	}

	std::atomic<bool> g_imm_ui { false };           // a UI pixel shader is bound on the immediate context
	std::atomic<bool> g_before_ui_armed { false };  // the Present stage is selected
	std::atomic<bool> g_scrgb { false };            // the swapchain's colour space is scRGB
	std::atomic<uint32_t> g_bb_w { 0 }, g_bb_h { 0 }; // swapchain size; the UI target matches it
	std::atomic<uint64_t> g_before_ui_eval { 0 };   // DLSS evaluation of the last model run before the UI (0 none)
	std::atomic<uint64_t> g_ui_evals[4] = {};       // the last evaluations whose frame ran the model before its UI
	std::atomic<unsigned int> g_ui_eval_next { 0 };
	// The frame in the swapchain image: the evaluation during which the render thread last wrote the back buffer.
	// The present thread shows that frame, which tells it whether the model already ran before its UI.
	std::atomic<uint64_t> g_bb_resource { 0 };      // swapchain buffer 0
	std::atomic<uint64_t> g_bb_frame { 0 };

	bool frame_had_ui(uint64_t eval)
	{
		for (const std::atomic<uint64_t> &e : g_ui_evals)
			if (e.load(std::memory_order_acquire) == eval)
				return true;
		return false;
	}

	// The game's immediate context on the thread that evaluates DLSS: its render thread
	bool render_thread_immediate(reshade::api::command_list *cmd_list)
	{
		return cmd_list != nullptr && cmd_list == g_immediate.load(std::memory_order_relaxed) &&
			GetCurrentThreadId() == forge::ngx_hook::evaluate_thread();
	}

	// A write into the swapchain image on the render thread marks the frame it will show
	void note_back_buffer_write(uint64_t resource, const char *how)
	{
		if (resource == 0 || resource != g_bb_resource.load(std::memory_order_relaxed))
			return;
		static std::atomic<bool> logged { false };
		if (!logged.exchange(true))
			FORGE_LOG("the game writes the swapchain image by %s on its render thread (thread %lu, immediate context)", how, GetCurrentThreadId());
		g_bb_frame.store(forge::ngx_hook::evaluation_serial(), std::memory_order_release);
	}
	std::atomic<DWORD> g_render_thread { 0 };
	std::atomic<uint32_t> g_deferred_ui_binds { 0 }; // UI shaders bound in deferred command lists (diagnostics)
	std::atomic<uint32_t> g_other_ui_targets { 0 };  // first UI draws into a target of another size (diagnostics)

	// Effects an add-on renders on the game's render thread: ahead of the DLSS evaluate they are in its input, after it
	// they are in the image the model gets before the UI
	void note_render_thread_effects(reshade::api::command_list *cmd_list)
	{
		if (!render_thread_immediate(cmd_list))
			return;
		forge::ngx_hook::effects_on_queue();
		g_effects_eval.store(forge::ngx_hook::evaluation_serial(), std::memory_order_relaxed);
	}

	void on_render_technique(reshade::api::effect_runtime *, reshade::api::effect_technique, reshade::api::command_list *cmd_list,
		reshade::api::resource_view, reshade::api::resource_view)
	{
		if (t_in_pass)
			return; // a render_effects pass: ReShade's own at present, or counted at its finish
		g_addon_techniques.fetch_add(1);
		note_render_thread_effects(cmd_list);
	}

	void on_bind_pipeline(reshade::api::command_list *cmd_list, reshade::api::pipeline_stage stages, reshade::api::pipeline pipeline)
	{
		if ((static_cast<uint32_t>(stages) & static_cast<uint32_t>(reshade::api::pipeline_stage::pixel_shader)) == 0)
			return;
		const bool armed = g_before_ui_armed.load(std::memory_order_relaxed);
		if (cmd_list == g_immediate.load(std::memory_order_relaxed))
		{
			g_imm_ui.store(armed && is_ui_shader(pipeline.handle), std::memory_order_relaxed);
			g_imm_iris.store(iris_layout(pipeline.handle), std::memory_order_relaxed);
		}
		else if (armed && is_ui_shader(pipeline.handle))
			g_deferred_ui_binds.fetch_add(1, std::memory_order_relaxed);
		else if (iris_layout(pipeline.handle) != eye_layout::none)
		{
			static std::atomic<bool> reported { false };
			if (!reported.exchange(true))
				FORGE_LOG("Iris shader bound on a deferred context, render targets cannot be queried there");
		}
	}

	void on_bind_render_targets(reshade::api::command_list *cmd_list, uint32_t count, const reshade::api::resource_view *rtvs, reshade::api::resource_view)
	{
		if (cmd_list != g_immediate.load(std::memory_order_relaxed))
			return;
		const uint64_t rtv = count != 0 && rtvs != nullptr ? rtvs[0].handle : 0;
		if (rtv == 0 || !g_before_ui_armed.load(std::memory_order_relaxed) || GetCurrentThreadId() != forge::ngx_hook::evaluate_thread())
			return;
		// Republish even a duplicate with release ordering, without restoring a mark Present consumed.
		// If Present wins the exchange or the evaluation advances, resolve the view as usual.
		uint64_t marked = g_bb_frame.load(std::memory_order_relaxed);
		if (marked != 0 && marked == forge::ngx_hook::evaluation_serial() &&
			g_bb_frame.compare_exchange_strong(marked, marked, std::memory_order_acq_rel, std::memory_order_relaxed) &&
			marked == forge::ngx_hook::evaluation_serial())
			return;
		ID3D11Resource *resource = nullptr;
		reinterpret_cast<ID3D11RenderTargetView *>(rtv)->GetResource(&resource);
		if (resource == nullptr)
			return;
		note_back_buffer_write(reinterpret_cast<uint64_t>(resource), "drawing");
		resource->Release();
	}

	bool on_copy_resource(reshade::api::command_list *cmd_list, reshade::api::resource, reshade::api::resource dest)
	{
		if (g_before_ui_armed.load(std::memory_order_relaxed) && render_thread_immediate(cmd_list))
			note_back_buffer_write(dest.handle, "a copy");
		return false;
	}

	bool on_copy_texture_region(reshade::api::command_list *cmd_list, reshade::api::resource, uint32_t, const reshade::api::subresource_box *,
		reshade::api::resource dest, uint32_t, const reshade::api::subresource_box *, reshade::api::filter_mode)
	{
		if (g_before_ui_armed.load(std::memory_order_relaxed) && render_thread_immediate(cmd_list))
			note_back_buffer_write(dest.handle, "a region copy");
		return false;
	}

	void before_draw(reshade::api::command_list *cmd_list)
	{
		const auto iris = g_imm_iris.load(std::memory_order_relaxed);
		if (iris != eye_layout::none && cmd_list == g_immediate.load(std::memory_order_relaxed))
		{
			auto *ctx = reinterpret_cast<ID3D11DeviceContext *>(cmd_list->get_native());
			forge::nr::note_eye_draw(ctx, iris, forge::ngx_hook::evaluation_serial() + 1);
			return;
		}
		if (!g_imm_ui.load(std::memory_order_relaxed) || cmd_list != g_immediate.load(std::memory_order_relaxed) ||
			!g_before_ui_armed.load(std::memory_order_relaxed))
			return;
		// The first UI draw after this frame's DLSS evaluate; later UI draws of the frame pass through
		const uint64_t eval = forge::ngx_hook::evaluation_serial();
		if (eval == 0 || eval == g_before_ui_eval.load(std::memory_order_relaxed))
			return;
		auto *ctx = reinterpret_cast<ID3D11DeviceContext *>(cmd_list->get_native());
		if (ctx == nullptr)
			return;
		ID3D11RenderTargetView *rtv = nullptr;
		ctx->OMGetRenderTargets(1, &rtv, nullptr);
		if (rtv == nullptr)
			return;
		ID3D11Resource *image = nullptr;
		rtv->GetResource(&image);
		rtv->Release();
		if (image == nullptr)
			return;
		D3D11_TEXTURE2D_DESC d = {};
		ID3D11Texture2D *texture = nullptr;
		if (SUCCEEDED(image->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&texture))))
		{
			texture->GetDesc(&d);
			texture->Release();
		}
		if (d.Width != 0 && d.Width == g_bb_w.load(std::memory_order_relaxed) && d.Height == g_bb_h.load(std::memory_order_relaxed) && d.SampleDesc.Count == 1)
		{
			g_ui_evals[g_ui_eval_next.fetch_add(1, std::memory_order_relaxed) % 4].store(eval, std::memory_order_release);
			g_render_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
			// Add-on effects after this frame's DLSS evaluate are in the image ahead of the model
			g_ui_effects_first.store(g_effects_eval.load(std::memory_order_relaxed) == eval ? 1 : 0, std::memory_order_relaxed);
			g_before_ui_eval.store(eval, std::memory_order_release);
			static std::atomic<bool> logged { false };
			if (!logged.exchange(true))
				FORGE_LOG("Present stage: the game draws its UI into %s",
					reinterpret_cast<uint64_t>(image) == g_bb_resource.load(std::memory_order_relaxed) ? "the swapchain image" : "a swapchain-sized image of its own");
			forge::ngx_hook::run_before_ui(ctx, image, g_scrgb.load(std::memory_order_relaxed), eval);
		}
		else
			g_other_ui_targets.fetch_add(1, std::memory_order_relaxed);
		image->Release();
	}

	// After REST's draw callbacks (registered behind them like the present callback), so REST's pre-UI effects come first
	bool on_draw(reshade::api::command_list *cmd_list, uint32_t, uint32_t, uint32_t, uint32_t)
	{
		before_draw(cmd_list);
		return false;
	}

	bool on_draw_indexed(reshade::api::command_list *cmd_list, uint32_t, uint32_t, uint32_t, int32_t, uint32_t)
	{
		before_draw(cmd_list);
		return false;
	}

	bool on_draw_indirect(reshade::api::command_list *cmd_list, reshade::api::indirect_command type, reshade::api::resource, uint64_t, uint32_t, uint32_t)
	{
		if (type != reshade::api::indirect_command::dispatch)
			before_draw(cmd_list);
		return false;
	}

	// Once per kind: UI draws Forge cannot reach on the render thread, logged while the Present stage is selected
	void log_ui_pass_issues(bool present_stage)
	{
		static bool deferred_logged = false, target_logged = false;
		if (!present_stage)
			return;
		const uint32_t deferred = g_deferred_ui_binds.exchange(0, std::memory_order_relaxed);
		const uint32_t other = g_other_ui_targets.exchange(0, std::memory_order_relaxed);
		if (deferred != 0 && !deferred_logged)
		{
			deferred_logged = true;
			FORGE_LOG("Present stage: the game bound UI shaders in a deferred command list (%u this frame)", deferred);
		}
		if (other != 0 && !target_logged)
		{
			target_logged = true;
			FORGE_LOG("Present stage: UI draws into targets of another size than the swapchain are skipped; the model runs at the frame's first UI draw into the swapchain-sized target");
		}
	}

	void on_present(reshade::api::command_queue *queue, reshade::api::swapchain *swapchain,
		const reshade::api::rect *, const reshade::api::rect *, uint32_t, const reshade::api::rect *)
	{
		if (queue->get_device()->get_api() != reshade::api::device_api::d3d11) return;
		auto *ctx = reinterpret_cast<ID3D11DeviceContext *>(queue->get_native());
		g_present_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
		const bool effects_done = g_addon_techniques.exchange(0) != 0 || g_effects_before_present;
		forge::ngx_hook::end_effects_frame();
		const bool present_stage = forge::ngx_hook::present_stage_selected();
		log_nr_state(forge::get_settings());
		// The frame in the swapchain image, by the evaluation during which the render thread wrote it. While the game
		// draws its UI, the model already ran before it on the render thread. Without that record (another way of
		// writing it), the last two evaluations stand in for it, which covers a render thread one frame ahead.
		const uint64_t shown = g_bb_frame.exchange(0, std::memory_order_acquire);
		const uint64_t before_ui_eval = g_before_ui_eval.load(std::memory_order_acquire);
		const uint64_t cur_eval = forge::ngx_hook::evaluation_serial();
		const bool before_ui = present_stage && (shown != 0 ? frame_had_ui(shown)
			: before_ui_eval != 0 && cur_eval >= before_ui_eval && cur_eval - before_ui_eval <= 2);
		const bool here = present_stage && !before_ui;
		// A frame without UI: ReShade's own pass follows unless an add-on rendered the effects already. The model waits
		// for that pass when the frames with UI had add-on effects ahead of the model, so the order stays the same.
		g_nr_deferred = here && !effects_done && g_ui_effects_first.load(std::memory_order_relaxed) == 1 &&
			g_runtime != nullptr && g_runtime->get_effects_state();
		g_deferred_frame = shown;
		g_after_present = true;
		if (before_ui)
			log_present_path(4, g_render_thread.load(std::memory_order_relaxed));
		else if (here && !g_nr_deferred)
			log_present_path(effects_done ? 0 : 1);
		const bool scrgb = swapchain->get_color_space() == reshade::api::color_space::scrgb;
		g_scrgb.store(scrgb, std::memory_order_relaxed);
		g_before_ui_armed.store(present_stage, std::memory_order_relaxed);
		auto *native = reinterpret_cast<IDXGISwapChain *>(swapchain->get_native());
		ID3D11Texture2D *image = nullptr;
		if (native != nullptr && SUCCEEDED(native->GetBuffer(swapchain->get_current_back_buffer_index(),
			__uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&image))) && image != nullptr)
		{
			D3D11_TEXTURE2D_DESC bd = {};
			image->GetDesc(&bd);
			g_bb_w.store(bd.Width, std::memory_order_relaxed);
			g_bb_h.store(bd.Height, std::memory_order_relaxed);
			g_bb_resource.store(reinterpret_cast<uint64_t>(static_cast<ID3D11Resource *>(image)), std::memory_order_relaxed);
		}
		forge::ngx_hook::present_frame(ctx, image, here && !g_nr_deferred, scrgb, shown, true,
			image != nullptr ? static_cast<unsigned int>(swapchain->get_color_space()) : 0);
		if (image != nullptr)
			image->Release();
		log_ui_pass_issues(present_stage);
		if (!g_nr_deferred)
			forge::nr::end_frame();
	}

	void on_finish_effects(reshade::api::effect_runtime *, reshade::api::command_list *list,
		reshade::api::resource_view rtv, reshade::api::resource_view)
	{
		t_in_pass = false;
		// An add-on's render_effects pass on another thread counts like the techniques add-ons render
		if (GetCurrentThreadId() != g_present_thread.load(std::memory_order_relaxed))
		{
			g_addon_techniques.fetch_add(1);
			note_render_thread_effects(list);
			return;
		}
		if (!g_after_present)
		{
			g_effects_before_present = true;
			note_render_thread_effects(list);
			return;
		}
		if (list->get_device()->get_api() != reshade::api::device_api::d3d11) return;
		auto *ctx = reinterpret_cast<ID3D11DeviceContext *>(list->get_native());
		ID3D11Resource *image = nullptr;
		if (rtv.handle != 0)
			reinterpret_cast<ID3D11RenderTargetView *>(rtv.handle)->GetResource(&image);
		if (g_nr_deferred)
		{
			// ReShade's own pass of this frame: the effects are in `rtv`, the overlay comes later
			g_nr_deferred = false;
			if (image != nullptr)
				forge::ngx_hook::present_frame(ctx, image, true, g_scrgb.load(std::memory_order_relaxed), g_deferred_frame, false, 0);
			log_present_path(2);
			forge::nr::end_frame();
		}
		if (image != nullptr && forge::motion_diagnostics::active())
			forge::ngx_hook::capture_after_effects(ctx, image);
		if (image) image->Release();
	}

	// Session control for automated test runs (tests/motion_suite.py): forge-control.txt beside the add-on holds
	// key=value lines, applied in order without writing ReShade.ini. Forge deletes the file and answers in
	// forge-control.ack with the sequence number. The first command keeps the settings and effect state for restore=1.
	struct control_state
	{
		std::wstring command, ack;
		ULONGLONG next_poll = 0;
		bool saved = false, effects = true;
		forge::settings original;
	} g_control;

	void control_paths(HMODULE module)
	{
		wchar_t path[MAX_PATH] = {};
		GetModuleFileNameW(module, path, MAX_PATH);
		wchar_t *slash = wcsrchr(path, L'\\');
		if (slash == nullptr)
			return;
		slash[1] = 0;
		g_control.command = std::wstring(path) + L"forge-control.txt";
		g_control.ack = std::wstring(path) + L"forge-control.ack";
	}

	void poll_control(reshade::api::effect_runtime *runtime)
	{
		const ULONGLONG now = GetTickCount64();
		if (g_control.command.empty() || now < g_control.next_poll)
			return;
		g_control.next_poll = now + 250;
		FILE *file = _wfopen(g_control.command.c_str(), L"rb");
		if (file == nullptr)
			return;
		std::string text;
		char chunk[512];
		for (size_t n; text.size() < 8192 && (n = fread(chunk, 1, sizeof(chunk), file)) > 0;)
			text.append(chunk, n);
		fclose(file);
		DeleteFileW(g_control.command.c_str());

		const forge::settings before = forge::get_settings();
		if (!g_control.saved)
		{
			g_control.saved = true;
			g_control.original = before;
			g_control.effects = runtime->get_effects_state();
		}
		forge::settings s = before;
		std::string seq = "0", issues;
		int effects = -1;
		bool close_overlay = false;
		for (size_t pos = 0; pos < text.size();)
		{
			size_t end = text.find('\n', pos);
			if (end == std::string::npos)
				end = text.size();
			std::string line = text.substr(pos, end - pos);
			pos = end + 1;
			while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
				line.pop_back();
			if (line.empty() || line[0] == '#')
				continue;
			const size_t eq = line.find('=');
			const std::string key = line.substr(0, eq), value = eq == std::string::npos ? std::string() : line.substr(eq + 1);
			const int v = atoi(value.c_str());
			if (key == "seq") seq = value;
			else if (key == "restore") { if (v != 0) { s = g_control.original; effects = g_control.effects ? 1 : 0; } }
			else if (key == "dlss5") s.nr.enabled = v != 0;
			else if (key == "show_eyes")
			{
				s.nr.show_eyes = v != 0;
				if (s.nr.show_eyes) s.nr.show_automask = false;
			}
			else if (key == "eye_intensity")
			{
				char *end = nullptr;
				const float f = std::strtof(value.c_str(), &end);
				if (end != value.c_str() && *end == '\0' && f >= 0.0f && f <= 1.0f)
					s.nr.eye_intensity = f;
				else
					issues += " eye_intensity";
			}
			else if (key == "reset_dlss5") { if (v != 0) { const bool on = s.nr.enabled; s.nr.reset_defaults(); s.nr.enabled = on; } }
			else if (key == "stage" && (value == "before" || value == "after" || value == "present"))
				s.nr.position = value == "before" ? forge::nr::stage::before_upscaling : value == "present" ? forge::nr::stage::present : forge::nr::stage::after_upscaling;
			else if (key == "temporal") s.nr.temporal = v != 0;
			else if (key == "stabilize") s.nr.stabilize = v != 0;
			else if (key == "passes" && v >= 1 && static_cast<unsigned int>(v) <= forge::nr::max_passes) { s.nr.passes = static_cast<unsigned int>(v); s.nr.unlock_passes |= s.nr.passes > forge::nr::default_pass_limit; }
			else if (key == "frame_log") s.nr.frame_log = v != 0;
			else if (key == "lock" && (value == "game" || value == "dlaa" || value == "upscaling"))
				s.lock = value == "game" ? forge::render_lock::game : value == "dlaa" ? forge::render_lock::native : forge::render_lock::fixed;
			else if (key == "scale") { const float f = static_cast<float>(atof(value.c_str())); if (f >= 33.4f && f <= 100.0f) s.render_scale = f; else issues += " scale"; }
			else if (key == "capture") s.motion_capture = v != 0;
			else if (key == "test" && v >= 0 && v <= 7) s.motion_capture_test = v;
			else if (key == "effects") effects = v != 0 ? 1 : 0;
			else if (key == "overlay") close_overlay = v == 0;
			else issues += " " + key;
		}
		forge::set_settings(s);
		if (before.lock != s.lock || before.render_scale != s.render_scale || before.enabled != s.enabled)
			forge::desktop::resetup();
		if (effects >= 0)
			runtime->set_effects_state(effects != 0);
		if (close_overlay)
			runtime->open_overlay(false, reshade::api::input_source::none);
		FORGE_LOG("control %s: lock=%d scale=%.1f DLSS5=%d stage=%d temporal=%d passes=%u capture=%d test=%d effects=%d stabilize=%d%s%s", seq.c_str(),
			static_cast<int>(s.lock), s.render_scale, s.nr.enabled, static_cast<int>(s.nr.selected_stage()), s.nr.temporal, s.nr.pass_count(),
			s.motion_capture, s.motion_capture_test, effects, s.nr.stabilize, issues.empty() ? "" : " rejected:", issues.c_str());

		const std::wstring staged = g_control.ack + L".tmp";
		if (FILE *ack = _wfopen(staged.c_str(), L"wb"))
		{
			fprintf(ack, "seq=%s\nstatus=%s\n", seq.c_str(), issues.empty() ? "ok" : ("rejected" + issues).c_str());
			fclose(ack);
			MoveFileExW(staged.c_str(), g_control.ack.c_str(), MOVEFILE_REPLACE_EXISTING);
		}
	}

	// Registering again puts these callbacks after the other add-ons': the present callback follows their present-time
	// effects, the draw callbacks follow REST's pre-UI effects
	void register_behind_addons()
	{
		g_present_last = true;
		reshade::unregister_event<reshade::addon_event::present>(&on_present);
		reshade::register_event<reshade::addon_event::present>(&on_present);
		reshade::unregister_event<reshade::addon_event::draw>(&on_draw);
		reshade::register_event<reshade::addon_event::draw>(&on_draw);
		reshade::unregister_event<reshade::addon_event::draw_indexed>(&on_draw_indexed);
		reshade::register_event<reshade::addon_event::draw_indexed>(&on_draw_indexed);
		reshade::unregister_event<reshade::addon_event::draw_or_dispatch_indirect>(&on_draw_indirect);
		reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(&on_draw_indirect);
	}

	// After ReShade's effects and overlay. ReShade (MSVC) returns structures through a hidden pointer and this
	// GNU-ABI build expects them in RAX, so ReShade methods returning api:: structures are never called; the
	// back buffer comes from the native swapchain.
	void on_reshade_present(reshade::api::effect_runtime *runtime)
	{
		if (runtime->get_device()->get_api() != reshade::api::device_api::d3d11)
			return;
		if (g_nr_deferred)
		{
			// ReShade's pass did not come (effects loading or switched off): this frame goes without DLSS 5
			g_nr_deferred = false;
			log_present_path(3);
			forge::nr::end_frame();
		}
		g_effects_before_present = g_after_present = false;
		if (!g_present_last)
			register_behind_addons(); // a runtime that started before Forge loaded
		poll_control(runtime);
		update.present(check_updates);
		forge::motion::present(runtime);
		auto *swapchain = reinterpret_cast<IDXGISwapChain *>(runtime->get_native());
		ID3D11Texture2D *back_buffer = nullptr;
		if (swapchain == nullptr || FAILED(swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&back_buffer))) || back_buffer == nullptr)
			return;
		D3D11_TEXTURE2D_DESC bd = {};
		back_buffer->GetDesc(&bd);
		back_buffer->Release(); // no reference outlives the present, so the game can resize its buffers
		forge::desktop::present(bd.Width, bd.Height);
	}

	void on_destroy_device(reshade::api::device *device)
	{
		if (device->get_api() == reshade::api::device_api::d3d11)
			forge::desktop::release();
	}

	// ReShade raises these for the immediate context only; get_native is the context below ReShade's wrapper
	void on_init_command_queue(reshade::api::command_queue *queue)
	{
		if (queue->get_device()->get_api() != reshade::api::device_api::d3d11)
			return;
		forge::ngx_hook::set_native_context(reinterpret_cast<ID3D11DeviceContext *>(queue->get_native()));
		reshade::api::command_list *none = nullptr; // the first device's, like the native context
		g_immediate.compare_exchange_strong(none, queue->get_immediate_command_list());
	}

	// D3D11 shares one state object per description, so another add-on's pipeline can hold one of the game's. REST
	// releases its pipelines in destroy_device after freeing its tracking data; if that release is the last one,
	// ReShade's destruction callback reaches the freed data. One extra reference on each state object the game
	// creates prevents that; the references end with the process.
	SRWLOCK g_states_lock = SRWLOCK_INIT;
	std::unordered_set<uint64_t> g_held_states;

	void on_init_pipeline(reshade::api::device *device, reshade::api::pipeline_layout, uint32_t count,
		const reshade::api::pipeline_subobject *subobjects, reshade::api::pipeline pipeline)
	{
		if (pipeline.handle == 0 || device->get_api() != reshade::api::device_api::d3d11)
			return;
		bool state = false;
		for (uint32_t i = 0; i < count; ++i)
		{
			const reshade::api::pipeline_subobject_type t = subobjects[i].type;
			state |= t == reshade::api::pipeline_subobject_type::blend_state || t == reshade::api::pipeline_subobject_type::rasterizer_state ||
				t == reshade::api::pipeline_subobject_type::depth_stencil_state;
			if (t == reshade::api::pipeline_subobject_type::pixel_shader && subobjects[i].count != 0 && subobjects[i].data != nullptr)
			{
				const auto *desc = static_cast<const reshade::api::shader_desc *>(subobjects[i].data);
				if (desc->code == nullptr || desc->code_size == 0)
					continue;
				const uint32_t crc = crc32(desc->code, desc->code_size);
				const auto iris = forge::nr::iris_shader(desc->code, desc->code_size);
				bool ui = false;
				for (const uint32_t known : ui_shader_crcs)
					ui |= crc == known;
				if (!ui && iris == eye_layout::none)
					continue;

				// ReShade can report init more than once for the same live D3D11 object.
				auto &bucket = bucket_for(pipeline.handle);
				bool added_ui = false;
				AcquireSRWLockExclusive(&g_shader_lock);
				if (iris != eye_layout::none && g_iris_shaders.insert_or_assign(pipeline.handle, iris).second)
					bucket.iris.fetch_add(1, std::memory_order_release);
				if (ui && !is_ui_shader(pipeline.handle))
					for (auto &slot : g_ui_shaders)
						if (slot.load(std::memory_order_relaxed) == 0)
						{
							slot.store(pipeline.handle, std::memory_order_relaxed);
							bucket.ui.fetch_add(1, std::memory_order_release);
							added_ui = true;
							break;
						}
				ReleaseSRWLockExclusive(&g_shader_lock);
				if (iris != eye_layout::none)
				{
					static std::atomic<unsigned> logged { 0 };
					if (logged.fetch_add(1) < 8)
						FORGE_LOG("Iris pixel shader %u found (%s)", crc, iris == eye_layout::target0_alpha ? "0.a" : "1.r");
				}
				if (added_ui)
					FORGE_LOG("UI pixel shader %u found", crc);
			}
		}
		if (!state)
			return;
		AcquireSRWLockExclusive(&g_states_lock);
		const bool added = g_held_states.insert(pipeline.handle).second;
		ReleaseSRWLockExclusive(&g_states_lock);
		if (added)
			reinterpret_cast<IUnknown *>(pipeline.handle)->AddRef();
	}

	void on_destroy_pipeline(reshade::api::device *, reshade::api::pipeline pipeline)
	{
		if (!pipeline.handle)
			return;
		auto &bucket = bucket_for(pipeline.handle);
		AcquireSRWLockExclusive(&g_shader_lock);
		if (g_iris_shaders.erase(pipeline.handle))
			bucket.iris.fetch_sub(1, std::memory_order_release);
		if (bucket.ui.load(std::memory_order_relaxed))
			for (auto &slot : g_ui_shaders)
				if (slot.load(std::memory_order_relaxed) == pipeline.handle)
				{
					slot.store(0, std::memory_order_relaxed);
					bucket.ui.fetch_sub(1, std::memory_order_release);
					break;
				}
		ReleaseSRWLockExclusive(&g_shader_lock);
	}

	void on_destroy_command_queue(reshade::api::command_queue *queue)
	{
		if (queue->get_device()->get_api() != reshade::api::device_api::d3d11)
			return;
		forge::ngx_hook::clear_native_context(reinterpret_cast<ID3D11DeviceContext *>(queue->get_native()));
		reshade::api::command_list *mine = queue->get_immediate_command_list();
		if (!g_immediate.compare_exchange_strong(mine, nullptr))
			return;
		g_imm_ui.store(false, std::memory_order_relaxed);
		g_imm_iris.store(eye_layout::none);
		forge::nr::clear_eye_targets();
		forge::motion::release();
		AcquireSRWLockShared(&g_states_lock);
		const size_t held = g_held_states.size();
		ReleaseSRWLockShared(&g_states_lock);
		FORGE_LOG("device teardown: %zu game state objects kept until the process ends", held);
	}
}

// The game calls the NGX wrappers until it exits, also after ReShade unloads add-ons at device teardown, so
// the module is pinned and registration happens in AddonInit/AddonUninit on every ReShade load cycle.
extern "C" __declspec(dllexport) bool AddonInit(HMODULE module, HMODULE reshade_module)
{
	static bool once = false;
	if (!once)
	{
		HMODULE pinned = nullptr;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&AddonInit), &pinned);
	}
	if (!reshade::register_addon(module, reshade_module))
		return false;
	g_registered = true;
	if (!once)
	{
		once = true;
		init(module);
	}
	reshade::register_event<reshade::addon_event::init_swapchain>(&on_init_swapchain);
	reshade::register_event<reshade::addon_event::init_effect_runtime>(&on_init_effect_runtime);
	reshade::register_event<reshade::addon_event::destroy_effect_runtime>(&on_destroy_effect_runtime);
	g_present_last = false;
	g_nr_deferred = false;
	reshade::register_event<reshade::addon_event::present>(&on_present);
	reshade::register_event<reshade::addon_event::reshade_begin_effects>(&on_begin_effects);
	reshade::register_event<reshade::addon_event::reshade_render_technique>(&on_render_technique);
	reshade::register_event<reshade::addon_event::reshade_finish_effects>(&on_finish_effects);
	reshade::register_event<reshade::addon_event::reshade_present>(&on_reshade_present);
	reshade::register_event<reshade::addon_event::destroy_device>(&on_destroy_device);
	reshade::register_event<reshade::addon_event::init_command_queue>(&on_init_command_queue);
	reshade::register_event<reshade::addon_event::destroy_command_queue>(&on_destroy_command_queue);
	reshade::register_event<reshade::addon_event::init_pipeline>(&on_init_pipeline);
	reshade::register_event<reshade::addon_event::destroy_pipeline>(&on_destroy_pipeline);
	reshade::register_event<reshade::addon_event::bind_pipeline>(&on_bind_pipeline);
	reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(&on_bind_render_targets);
	reshade::register_event<reshade::addon_event::draw>(&on_draw);
	reshade::register_event<reshade::addon_event::draw_indexed>(&on_draw_indexed);
	reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(&on_draw_indirect);
	reshade::register_event<reshade::addon_event::copy_resource>(&on_copy_resource);
	reshade::register_event<reshade::addon_event::copy_texture_region>(&on_copy_texture_region);
	reshade::register_event<reshade::addon_event::reshade_overlay>(&on_reshade_overlay);
	reshade::register_overlay("DLSS Forge", &draw_overlay);
	return true;
}

extern "C" __declspec(dllexport) void AddonUninit(HMODULE module, HMODULE reshade_module)
{
	if (!g_registered)
		return;
	forge::ngx_hook::stop_motion_capture();
	reshade::unregister_overlay("DLSS Forge", &draw_overlay);
	reshade::unregister_event<reshade::addon_event::reshade_overlay>(&on_reshade_overlay);
	reshade::unregister_event<reshade::addon_event::copy_texture_region>(&on_copy_texture_region);
	reshade::unregister_event<reshade::addon_event::copy_resource>(&on_copy_resource);
	reshade::unregister_event<reshade::addon_event::draw_or_dispatch_indirect>(&on_draw_indirect);
	reshade::unregister_event<reshade::addon_event::draw_indexed>(&on_draw_indexed);
	reshade::unregister_event<reshade::addon_event::draw>(&on_draw);
	reshade::unregister_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(&on_bind_render_targets);
	reshade::unregister_event<reshade::addon_event::bind_pipeline>(&on_bind_pipeline);
	reshade::unregister_event<reshade::addon_event::destroy_pipeline>(&on_destroy_pipeline);
	reshade::unregister_event<reshade::addon_event::init_pipeline>(&on_init_pipeline);
	reshade::unregister_event<reshade::addon_event::destroy_command_queue>(&on_destroy_command_queue);
	reshade::unregister_event<reshade::addon_event::init_command_queue>(&on_init_command_queue);
	reshade::unregister_event<reshade::addon_event::destroy_device>(&on_destroy_device);
	reshade::unregister_event<reshade::addon_event::present>(&on_present);
	reshade::unregister_event<reshade::addon_event::reshade_begin_effects>(&on_begin_effects);
	reshade::unregister_event<reshade::addon_event::reshade_render_technique>(&on_render_technique);
	reshade::unregister_event<reshade::addon_event::reshade_finish_effects>(&on_finish_effects);
	reshade::unregister_event<reshade::addon_event::reshade_present>(&on_reshade_present);
	reshade::unregister_event<reshade::addon_event::destroy_effect_runtime>(&on_destroy_effect_runtime);
	reshade::unregister_event<reshade::addon_event::init_effect_runtime>(&on_init_effect_runtime);
	reshade::unregister_event<reshade::addon_event::init_swapchain>(&on_init_swapchain);
	g_imm_iris.store(eye_layout::none);
	forge::nr::clear_eye_targets();
	AcquireSRWLockExclusive(&g_shader_lock);
	g_iris_shaders.clear();
	for (auto &slot : g_ui_shaders)
		slot.store(0, std::memory_order_relaxed);
	for (auto &bucket : g_shader_buckets)
	{
		bucket.iris.store(0, std::memory_order_release);
		bucket.ui.store(0, std::memory_order_release);
	}
	ReleaseSRWLockExclusive(&g_shader_lock);
	forge::desktop::release();
	if (g_runtime)
		forge::motion::unbind(g_runtime);
	g_runtime = nullptr;
	g_nr_deferred = false;
	g_imm_ui.store(false, std::memory_order_relaxed);
	g_before_ui_armed.store(false, std::memory_order_relaxed);
	g_bb_resource.store(0, std::memory_order_relaxed);
	g_bb_frame.store(0, std::memory_order_relaxed);
	g_before_ui_eval.store(0, std::memory_order_relaxed);
	for (std::atomic<uint64_t> &e : g_ui_evals)
		e.store(0, std::memory_order_relaxed);
	reshade::unregister_addon(module, reshade_module);
	g_registered = false;
	FORGE_LOG("ReShade unloaded the add-on; NGX routing stays active");
}

BOOL APIENTRY DllMain(HMODULE, DWORD reason, LPVOID reserved)
{
	if (reason == DLL_PROCESS_DETACH && reserved == nullptr)
		forge::log::close();
	return TRUE;
}
