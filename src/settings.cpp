#include "settings.h"
#include <windows.h>
#include <atomic>
#include <cmath>

namespace
{
	SRWLOCK s_lock = SRWLOCK_INIT;
	forge::settings s_settings;
	std::atomic<bool> s_eye_tracking { false };
	std::atomic<uint64_t> s_generation { 1 };
}

forge::settings forge::get_settings(uint64_t *generation)
{
	AcquireSRWLockShared(&s_lock);
	settings copy = s_settings;
	if (generation != nullptr)
		*generation = s_generation.load(std::memory_order_relaxed);
	ReleaseSRWLockShared(&s_lock);
	return copy;
}

void forge::set_settings(const settings &s)
{
	settings n = s;
	if (!std::isfinite(n.render_scale)) n.render_scale = 100.0f;
	if (n.render_scale < 33.4f) n.render_scale = 33.4f;
	if (n.render_scale > 100.0f) n.render_scale = 100.0f;
	if (n.dsr_method > WINE_DSR_NEURAL) n.dsr_method = WINE_DSR_AUTO;
	if (n.dsr_smoothness < -1) n.dsr_smoothness = -1;
	if (n.dsr_smoothness > 100) n.dsr_smoothness = 100;
	if (n.dldsr_smoothness < -1) n.dldsr_smoothness = -1;
	if (n.dldsr_smoothness > 100) n.dldsr_smoothness = 100;

	AcquireSRWLockExclusive(&s_lock);
	const settings &o = s_settings;
	const bool recreate =
		o.enabled != n.enabled ||
		o.preset != n.preset ||
		o.exposure != n.exposure;
	s_settings = n;
	s_eye_tracking.store(n.enabled && n.nr.enabled && n.nr.needs_eye_mask(), std::memory_order_relaxed);
	if (recreate)
		s_generation.fetch_add(1, std::memory_order_release);
	ReleaseSRWLockExclusive(&s_lock);
}

bool forge::eye_tracking_enabled()
{
	return s_eye_tracking.load(std::memory_order_relaxed);
}

uint64_t forge::feature_generation()
{
	return s_generation.load(std::memory_order_acquire);
}

bool forge::wine()
{
	static const bool on_wine = [] {
		HKEY key = nullptr;
		if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Wine", 0, KEY_READ, &key) != ERROR_SUCCESS)
			return false;
		RegCloseKey(key);
		return true;
	}();
	return on_wine;
}
