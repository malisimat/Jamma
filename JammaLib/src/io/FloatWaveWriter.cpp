#include "FloatWaveWriter.h"
#include <Windows.h>
#include <mmreg.h>
#include <objbase.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <utility>

using namespace io;

static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);

bool FloatWaveFormat::IsValid() const noexcept
{
	return SampleRate && Channels && Channels <= UINT16_MAX / sizeof(float) &&
		static_cast<std::uint64_t>(SampleRate) * Channels * sizeof(float) <= UINT32_MAX;
}

FloatWaveWriter::FloatWaveWriter(std::filesystem::path directory) : _directory(std::move(directory)) {}

const FloatWaveWriter::FileOperations FloatWaveWriter::Win32FileOperations{
	[](void* file, const void* data, std::uint32_t bytes, std::uint32_t& written) {
		DWORD count = 0;
		const bool success = WriteFile(file, data, bytes, &count, nullptr);
		written = count;
		return success;
	},
	[](void* file) { return FlushFileBuffers(file) != FALSE; },
	[](void* file) { return CloseHandle(file) != FALSE; }
};

FloatWaveWriter::~FloatWaveWriter()
{
	if (_file) CloseHandle(_file);
}

OutputRecordingResult FloatWaveWriter::Open(FloatWaveFormat format)
{
	if (!format.IsValid()) return {{}, "Unsupported recording stream format"};
	_format = format;
	std::error_code error;
	if (_directory.empty()) return {{}, "Windows Music folder unavailable"};
	std::filesystem::create_directories(_directory, error);
	if (error) return {{}, "Cannot prepare recording directory: " + error.message()};

	SYSTEMTIME time{};
	GetLocalTime(&time);
	wchar_t stamp[32]{};
	swprintf_s(stamp, L"%04u-%02u-%02u_%02u-%02u-%02u", unsigned(time.wYear),
		unsigned(time.wMonth), unsigned(time.wDay), unsigned(time.wHour),
		unsigned(time.wMinute), unsigned(time.wSecond));
	GUID unique{};
	wchar_t id[40]{};
	if (FAILED(CoCreateGuid(&unique)) || !StringFromGUID2(unique, id, 40))
		return {{}, "Cannot generate a recording filename"};
	_filename = _directory / (std::wstring(L"Jamma_") + stamp + L"_" + id);
	_temporary = _filename;
	_temporary += L".wav.part";
	_incompleteFilename = _filename;
	_incompleteFilename += L".incomplete.wav";
	_filename += L".wav";
	return OpenTemporary();
}

OutputRecordingResult FloatWaveWriter::WriteFileSamples(const std::filesystem::path& path, unsigned int sampleRate,
	std::span<const float> left, std::span<const float> right)
{
	if (!right.empty() && right.size() != left.size()) return {{}, "Unequal WAV channel lengths"};
	FloatWaveWriter writer(path.parent_path());
	writer._format = {sampleRate, right.empty() ? 1u : 2u};
	if (!writer._format.IsValid()) return {{}, "Invalid WAV sample rate"};
	writer._filename = path;
	writer._temporary = path;
	writer._temporary += L".part";
	if (auto open = writer.OpenTemporary(); !open.Error.empty()) return open;
	if (right.empty())
	{
		if (!writer.Write(left)) return writer.Close(false, false, "Cannot write mono WAV data");
	}
	else
	{
		std::array<float, 8192> block;
		while (!left.empty())
		{
			const auto frames = (std::min)(left.size(), block.size() / 2);
			for (size_t i = 0; i < frames; ++i)
			{
				block[2 * i] = left[i];
				block[2 * i + 1] = right[i];
			}
			if (!writer.Write(std::span(block).first(2 * frames)))
				return writer.Close(false, false, "Cannot write stereo WAV data");
			left = left.subspan(frames);
			right = right.subspan(frames);
		}
	}
	return writer.Close(true, false, {});
}

OutputRecordingResult FloatWaveWriter::OpenTemporary()
{
	const auto file = CreateFileW(_temporary.c_str(), GENERIC_WRITE, 0, nullptr,
		CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return {{}, "Cannot open temporary recording (Windows error " + std::to_string(GetLastError()) + ")"};
	_file = file;
	if (!WriteHeader()) return Close(false, false, "Cannot write recording header");
	return {};
}

bool FloatWaveWriter::WriteBytes(const void* data, std::size_t bytes)
{
	std::uint32_t written = 0;
	return bytes <= MAXDWORD && _operations.Write(_file, data, static_cast<std::uint32_t>(bytes), written) &&
		written == bytes;
}

bool FloatWaveWriter::WriteHeader()
{
	std::array<char, 116> header{};
	std::size_t offset = 0;
	const auto tag = [&](const char* text) { std::memcpy(header.data() + offset, text, 4); offset += 4; };
	const auto value = [&]<typename T>(T number) {
		std::memcpy(header.data() + offset, &number, sizeof(T));
		offset += sizeof(T);
	};
	const bool multichannel = _format.Channels > 2;
	const std::uint16_t frameBytes = static_cast<std::uint16_t>(_format.Channels * sizeof(float));
	const std::uint64_t dataBytes = _frames * frameBytes;
	const std::uint64_t riffBytes = dataBytes + (multichannel ? 108 : 86);
	const bool rf64 = riffBytes > UINT32_MAX;
	tag(rf64 ? "RF64" : "RIFF");
	value(rf64 ? UINT32_MAX : static_cast<std::uint32_t>(riffBytes));
	tag("WAVE");
	// EBU Tech 3306 reserves the first chunk so finalization can promote it to ds64.
	tag(rf64 ? "ds64" : "JUNK");
	value(std::uint32_t{28});
	value(rf64 ? riffBytes : std::uint64_t{0});
	value(rf64 ? dataBytes : std::uint64_t{0});
	value(rf64 ? _frames : std::uint64_t{0});
	value(std::uint32_t{0});
	tag("fmt ");
	value(std::uint32_t{multichannel ? 40u : 18u});
	value(static_cast<std::uint16_t>(multichannel ? WAVE_FORMAT_EXTENSIBLE : WAVE_FORMAT_IEEE_FLOAT));
	value(static_cast<std::uint16_t>(_format.Channels));
	value(static_cast<std::uint32_t>(_format.SampleRate));
	value(static_cast<std::uint32_t>(_format.SampleRate * frameBytes));
	value(frameBytes);
	value(std::uint16_t{32});
	value(static_cast<std::uint16_t>(multichannel ? 22 : 0));
	if (multichannel)
	{
		value(std::uint16_t{32});
		value(std::uint32_t{0}); // Preserve device order with an unspecified speaker mask.
		const GUID ieeeFloat{3, 0, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
		value(ieeeFloat);
	}
	tag("fact");
	value(std::uint32_t{4});
	value(rf64 ? UINT32_MAX : static_cast<std::uint32_t>(_frames));
	tag("data");
	value(rf64 ? UINT32_MAX : static_cast<std::uint32_t>(dataBytes));
	return WriteBytes(header.data(), offset);
}

bool FloatWaveWriter::Write(std::span<const float> samples)
{
	const auto frames = samples.size() / _format.Channels;
	const auto maxFrames = (static_cast<std::uint64_t>(INT64_MAX) - 116) / (_format.Channels * sizeof(float));
	if (samples.size() % _format.Channels || frames > maxFrames - _frames ||
		!WriteBytes(samples.data(), samples.size_bytes())) return false;
	_frames += frames;
	return true;
}

OutputRecordingResult FloatWaveWriter::Close(bool publish, bool incomplete, std::string error)
{
	auto incompleteReason = publish && incomplete ? std::exchange(error, {}) : std::string{};
	if (publish)
	{
		LARGE_INTEGER start{};
		if (!SetFilePointerEx(_file, start, nullptr, FILE_BEGIN) || !WriteHeader())
			error = "Cannot finalize recording header";
		else if (!_operations.Flush(_file))
			error = "Cannot flush recording";
	}
	if (!_operations.Close(_file)) error = "Cannot close recording";
	_file = nullptr;
	if (!error.empty()) return {std::move(_temporary), std::move(error)};
	if (!publish)
	{
		if (!DeleteFileW(_temporary.c_str())) return {std::move(_temporary), "Cannot remove cancelled recording"};
		return {};
	}
	auto& final = incomplete ? _incompleteFilename : _filename;
	if (!MoveFileExW(_temporary.c_str(), final.c_str(), MOVEFILE_WRITE_THROUGH))
		return {std::move(_temporary), "Cannot publish recording (Windows error " + std::to_string(GetLastError()) + ")"};
	if (incomplete && incompleteReason.empty()) incompleteReason = "Recording incomplete: capture buffer overflow";
	return {std::move(final), std::move(incompleteReason)};
}
