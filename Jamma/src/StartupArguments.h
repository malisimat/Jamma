#pragma once

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

struct StartupArguments
{
	std::wstring Jam;
	std::wstring Rig;

	static std::optional<StartupArguments> Parse(std::span<const wchar_t* const> args)
	{
		StartupArguments result;
		while (!args.empty())
		{
			if (args.size() < 2 || !args[1][0]) return std::nullopt;
			const std::wstring_view option(args[0]);
			if (option != L"--jam" && option != L"--rig") return std::nullopt;
			auto& path = option == L"--jam" ? result.Jam : result.Rig;
			if (!path.empty() || std::wstring_view(args[1]).starts_with(L"--")) return std::nullopt;
			std::error_code error;
			path = std::filesystem::absolute(args[1], error).wstring();
			if (error) return std::nullopt;
			args = args.subspan(2);
		}
		return result;
	}
};
