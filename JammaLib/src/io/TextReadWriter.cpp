#include "../utils/StringUtils.h"
#include "TextReadWriter.h"

#include <algorithm>
#include <Windows.h>

using namespace io;

std::optional<std::tuple<std::string, unsigned int, unsigned int>>
	TextReadWriter::_Read(const std::wstring& fileName, unsigned int maxSamps) const
{
	std::ifstream stream;
	stream.open(fileName);
	
	if (!stream.is_open())
	{
		const auto error = errno;
		std::cerr << "[ERROR][file] read-open path='" << utils::EncodeUtf8(fileName) << "' errno=" << error << "; file unavailable" << std::endl;
		return std::nullopt;
	}

	std::string str((std::istreambuf_iterator<char>(stream)),
		(std::istreambuf_iterator<char>()));

	return std::make_tuple(std::move(str), (unsigned int)str.size(), 0);
}

bool TextReadWriter::_Write(std::wstring fileName,
	const std::string& data,
	unsigned int numVals,
	unsigned int sampleRate) const
{
	std::ofstream stream;
	stream.open(fileName);

	if (!stream.is_open())
	{
		const auto error = errno;
		std::cerr << "[ERROR][file] write-open path='" << utils::EncodeUtf8(fileName) << "' errno=" << error << std::endl;
		return false;
	}

	stream << data;
	stream.close();
	if (stream.fail())
	{
		const auto error = errno;
		std::cerr << "[ERROR][file] write/close path='" << utils::EncodeUtf8(fileName) << "' errno=" << error << std::endl;
		return false;
	}
	return true;
}

bool TextReadWriter::WriteAtomically(const std::wstring& destination, std::string_view data, PublishMode mode)
{
	const auto parent = std::filesystem::path(destination).parent_path();
	std::error_code directoryError;
	if (!parent.empty())
		std::filesystem::create_directories(parent, directoryError);
	if (directoryError)
		return false;

	const auto stagingPrefix = destination + L".tmp-" + std::to_wstring(GetCurrentProcessId()) + L"-";
	for (unsigned int suffix = 0; suffix < 100u; ++suffix)
	{
		const auto stagingPath = stagingPrefix + std::to_wstring(suffix);
		const HANDLE file = CreateFileW(stagingPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
			FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE)
		{
			if (GetLastError() == ERROR_FILE_EXISTS)
				continue;
			return false;
		}

		while (!data.empty())
		{
			const auto bytes = static_cast<DWORD>(std::min(data.size(), size_t{ 1024 * 1024 }));
			DWORD written = 0;
			if (!WriteFile(file, data.data(), bytes, &written, nullptr) || written != bytes)
				break;
			data.remove_prefix(written);
		}
		const bool flushed = data.empty() && FlushFileBuffers(file);
		const bool closed = CloseHandle(file) != 0;
		DWORD flags = MOVEFILE_WRITE_THROUGH;
		if (mode == PublishMode::ReplaceExisting)
			flags |= MOVEFILE_REPLACE_EXISTING;
		if (flushed && closed && MoveFileExW(stagingPath.c_str(), destination.c_str(), flags))
			return true;

		DeleteFileW(stagingPath.c_str());
		return false;
	}
	return false;
}
