#include "updates.h"
#include <windows.h>
#include <winhttp.h>
#include <atomic>

namespace
{
	using namespace forge::updates;

	struct http_handle
	{
		HINTERNET value;
		~http_handle() { if (value) WinHttpCloseHandle(value); }
	};

	release from_location(std::wstring_view url)
	{
		constexpr std::wstring_view host = L"https://github.com";
		constexpr std::wstring_view path = L"/amatiramisu/ffxiv-dlss-forge/releases/tag/";
		if (url.starts_with(host))
			url.remove_prefix(host.size());
		if (!url.starts_with(path))
			return {};
		url.remove_prefix(path.size());
		release result;
		if (url.size() >= sizeof(result.tag))
			return {};
		for (size_t i = 0; i < url.size(); ++i)
		{
			if (!url[i] || url[i] > 127)
				return {};
			result.tag[i] = static_cast<char>(url[i]);
		}
		version parsed;
		return parse(result.tag, parsed) ? result : release{};
	}

	// GitHub redirects /latest to the stable tag. Read only the redirect header.
	release fetch()
	{
		http_handle session { WinHttpOpen(L"FFXIV-DLSS-Forge", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0) };
		if (!session.value || !WinHttpSetTimeouts(session.value, 4000, 4000, 4000, 4000))
			return {};
		http_handle server { WinHttpConnect(session.value, L"github.com", INTERNET_DEFAULT_HTTPS_PORT, 0) };
		if (!server.value)
			return {};
		http_handle request { WinHttpOpenRequest(server.value, L"HEAD", L"/amatiramisu/ffxiv-dlss-forge/releases/latest",
			nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE) };
		DWORD disable = WINHTTP_DISABLE_REDIRECTS;
		if (!request.value || !WinHttpSetOption(request.value, WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof(disable)) ||
			!WinHttpSendRequest(request.value, nullptr, 0, nullptr, 0, 0, 0) || !WinHttpReceiveResponse(request.value, nullptr))
			return {};
		DWORD status = 0, bytes = sizeof(status);
		if (!WinHttpQueryHeaders(request.value, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &bytes, nullptr) || status != 302)
			return {};
		wchar_t location[256] = {};
		bytes = sizeof(location);
		if (!WinHttpQueryHeaders(request.value, WINHTTP_QUERY_LOCATION, nullptr, location, &bytes, nullptr))
			return {};
		return from_location({ location, bytes / sizeof(wchar_t) });
	}

	// Forge is pinned until process exit. The worker only touches this mailbox, even if
	// ReShade unloads during a check. Only the overlay/present thread starts and polls.
	enum class state { idle, running, ready };
	std::atomic<state> status = state::idle;
	release pending;

	DWORD WINAPI worker(void *)
	{
		pending = fetch();
		status.store(state::ready, std::memory_order_release);
		return 0;
	}
}

bool forge::updates::start()
{
	state expected = state::idle;
	if (!status.compare_exchange_strong(expected, state::running))
		return false;
	HANDLE thread = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr);
	if (!thread)
	{
		status.store(state::idle);
		return false;
	}
	CloseHandle(thread);
	return true;
}

bool forge::updates::poll(release &result)
{
	if (status.load(std::memory_order_acquire) != state::ready)
		return false;
	result = pending;
	status.store(state::idle);
	return true;
}
