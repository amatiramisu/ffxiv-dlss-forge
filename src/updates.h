#pragma once

#include <array>
#include <charconv>
#include <string_view>

namespace forge::updates
{
	inline constexpr char installed[] = FORGE_VERSION;
	inline constexpr char releases[] = "https://github.com/amatiramisu/ffxiv-dlss-forge/releases/latest";
	using version = std::array<unsigned, 3>;

	inline bool parse(std::string_view tag, version &out)
	{
		for (unsigned i = 0; i < out.size(); ++i)
		{
			if (tag.empty() || tag.front() != (i == 0 ? 'v' : '.'))
				return false;
			tag.remove_prefix(1);
			auto [end, error] = std::from_chars(tag.data(), tag.data() + tag.size(), out[i]);
			if (error != std::errc{} || (tag.front() == '0' && end != tag.data() + 1))
				return false;
			tag.remove_prefix(end - tag.data());
		}
		return tag.empty();
	}

	inline bool newer(std::string_view tag)
	{
		version current, available;
		return parse(installed, current) && parse(tag, available) && available > current;
	}

	struct release { char tag[36] = {}; };
	bool start();
	bool poll(release &result);

	// Owned by the present thread for the lifetime of the game.
	struct session
	{
		enum class phase { startup, idle, checking, complete, failed };
		phase status = phase::startup;
		release latest;

		void check()
		{
			if (status != phase::checking)
				status = start() ? phase::checking : phase::failed;
		}

		void present(bool automatic)
		{
			if (status == phase::startup)
			{
				status = phase::idle;
				if (automatic)
					check();
			}
			release result;
			if (status == phase::checking && poll(result))
			{
				status = result.tag[0] ? phase::complete : phase::failed;
				if (result.tag[0])
					latest = result;
			}
		}
	};
}
