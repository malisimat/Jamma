#include "WavReadWriter.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>

using namespace io;

static_assert(std::endian::native == std::endian::little);

struct WavReadWriter::Pcm16
{
	static constexpr std::uint16_t FrameBytes = sizeof(std::int16_t);

	struct Chunk
	{
		char Id[4];
		std::uint32_t Bytes;

		bool Is(const char* id) const { return std::memcmp(Id, id, sizeof(Id)) == 0; }
	};

	struct Container
	{
		Chunk Riff;
		char Type[4];
	};

	struct Format
	{
		std::uint16_t Encoding;
		std::uint16_t Channels;
		std::uint32_t SampleRate;
		std::uint32_t ByteRate;
		std::uint16_t BlockAlign;
		std::uint16_t BitsPerSample;

		bool IsSupported() const
		{
			return Encoding == 1u && Channels == 1u && BlockAlign == FrameBytes && BitsPerSample == 16u
				&& SampleRate > 0u && SampleRate <= UINT32_MAX / FrameBytes && ByteRate == SampleRate * FrameBytes;
		}
	};

	struct Header
	{
		Container Wave;
		Chunk FormatChunk;
		Format FormatInfo;
		Chunk DataChunk;
	};

	struct Material
	{
		std::uint64_t Offset;
		std::uint32_t Bytes;
		std::uint32_t SampleRate;
	};

	static_assert(sizeof(Chunk) == 8 && sizeof(Container) == 12 && sizeof(Format) == 16 && sizeof(Header) == 44);

	template <typename T>
	static bool Read(std::istream& stream, T& value)
	{
		return static_cast<bool>(stream.read(reinterpret_cast<char*>(&value), sizeof(value)));
	}

	static std::optional<Material> FindMaterial(std::istream& stream, std::uint64_t fileSize, std::stop_token stop)
	{
		Container container{};
		if (!Read(stream, container) || !container.Riff.Is("RIFF") || std::memcmp(container.Type, "WAVE", 4) != 0)
			return std::nullopt;

		const auto declaredEnd = std::uint64_t{ container.Riff.Bytes } + sizeof(Chunk);
		// The old writer recorded the entire file length in the RIFF size field.
		const bool legacy = container.Riff.Bytes == fileSize;
		const auto end = legacy ? fileSize : declaredEnd;
		if (end < sizeof(Container) || end > fileSize)
			return std::nullopt;

		Format format{};
		std::optional<Material> material;
		std::uint64_t offset = sizeof(Container);
		while (offset < end)
		{
			if (stop.stop_requested()) return std::nullopt;
			Chunk chunk{};
			if (end - offset < sizeof(chunk) || !Read(stream, chunk))
				return std::nullopt;
			offset += sizeof(chunk);
			const auto paddedBytes = std::uint64_t{ chunk.Bytes } + (chunk.Bytes % 2u);
			if (paddedBytes > end - offset)
				return std::nullopt;

			if (chunk.Is("fmt "))
			{
				if (format.SampleRate || chunk.Bytes < sizeof(format) || !Read(stream, format) || !format.IsSupported())
					return std::nullopt;
			}
			else if (chunk.Is("data"))
			{
				if (!format.SampleRate || material || !chunk.Bytes || chunk.Bytes % FrameBytes)
					return std::nullopt;
				// Recover the historical size error only for a complete canonical header and payload.
				if (legacy && (offset != sizeof(Header) || chunk.Bytes != end - offset))
					return std::nullopt;
				material = Material{ offset, chunk.Bytes, format.SampleRate };
			}

			offset += paddedBytes;
			if (!stream.seekg(static_cast<std::streamoff>(offset)))
				return std::nullopt;
		}
		return material;
	}
};

std::optional<std::tuple<std::vector<float>, unsigned int, unsigned int>>
	WavReadWriter::_Read(const std::wstring& fileName, unsigned int maxVals) const
{
	return ReadPcm16(fileName, maxVals, 0u, {}, {}, {});
}

std::optional<std::tuple<std::vector<float>, unsigned int, unsigned int>>
	WavReadWriter::ReadPcm16(const std::wstring& fileName, unsigned int maxVals, unsigned int minVals,
		std::optional<unsigned int> expectedSampleRate, std::stop_token stop,
		const std::function<void(std::size_t)>& reserveBytes)
{
	if (!maxVals || stop.stop_requested())
		return std::nullopt;

	std::ifstream stream(std::filesystem::path(fileName), std::ios::binary | std::ios::ate);
	if (!stream.is_open())
	{
		const auto error = errno;
		std::cerr << "[ERROR][WAV] read-open path=\"" << utils::EncodeUtf8(fileName)
			<< "\" errno=" << error << "; material skipped" << std::endl;
		return std::nullopt;
	}

	const auto end = static_cast<std::streamoff>(stream.tellg());
	const auto material = end < 0 || !stream.seekg(0) ? std::nullopt :
		Pcm16::FindMaterial(stream, static_cast<std::uint64_t>(end), stop);
	if (stop.stop_requested()) return std::nullopt;
	if (!material)
	{
		std::cerr << "[ERROR][WAV] invalid or unsupported PCM16 path=\"" << utils::EncodeUtf8(fileName)
			<< "\"; material skipped" << std::endl;
		return std::nullopt;
	}

	const auto sampleCount = material->Bytes / Pcm16::FrameBytes;
	if (sampleCount < minVals || (expectedSampleRate && material->SampleRate != *expectedSampleRate))
		return std::nullopt;
	std::vector<float> samples;
	if (sampleCount > maxVals || sampleCount > samples.max_size())
	{
		std::cerr << "[ERROR][WAV] sample count exceeds limit path=\"" << utils::EncodeUtf8(fileName)
			<< "\"; material skipped" << std::endl;
		return std::nullopt;
	}
	if (reserveBytes) reserveBytes(sampleCount * sizeof(float));
	if (stop.stop_requested()) return std::nullopt;
	samples.resize(sampleCount);
	stream.seekg(static_cast<std::streamoff>(material->Offset));
	std::array<std::int16_t, 4096> pcm{};
	for (std::size_t offset = 0; offset < sampleCount;)
	{
		if (stop.stop_requested()) return std::nullopt;
		const auto frames = std::min<std::size_t>(pcm.size(), sampleCount - offset);
		if (!stream.read(reinterpret_cast<char*>(pcm.data()), frames * Pcm16::FrameBytes))
		{
			std::cerr << "[ERROR][WAV] read-data path=\"" << utils::EncodeUtf8(fileName)
				<< "\"; incomplete material skipped" << std::endl;
			return std::nullopt;
		}
		for (std::size_t index = 0; index < frames; ++index)
			samples[offset + index] = static_cast<float>(pcm[index]) / 32768.0f;
		offset += frames;
	}
	return std::make_tuple(std::move(samples), sampleCount, material->SampleRate);
}

std::optional<std::string> WavReadWriter::EncodePcm16(std::span<const float> samples, unsigned int sampleRate)
{
	constexpr auto RiffOverhead = sizeof(Pcm16::Header) - sizeof(Pcm16::Chunk);
	if (samples.empty() || samples.size() > (UINT32_MAX - RiffOverhead) / Pcm16::FrameBytes
		|| !sampleRate || sampleRate > UINT32_MAX / Pcm16::FrameBytes)
		return std::nullopt;

	const auto dataBytes = static_cast<std::uint32_t>(samples.size() * Pcm16::FrameBytes);
	const Pcm16::Header header{
		{{{'R', 'I', 'F', 'F'}, static_cast<std::uint32_t>(dataBytes + RiffOverhead)}, {'W', 'A', 'V', 'E'}},
		{{'f', 'm', 't', ' '}, sizeof(Pcm16::Format)},
		{1u, 1u, sampleRate, sampleRate * Pcm16::FrameBytes, Pcm16::FrameBytes, 16u},
		{{'d', 'a', 't', 'a'}, dataBytes}
	};
	std::string bytes;
	const auto totalBytes = std::uint64_t{ dataBytes } + sizeof(header);
	if (totalBytes > bytes.max_size())
		return std::nullopt;
	bytes.resize(static_cast<std::size_t>(totalBytes));
	std::memcpy(bytes.data(), &header, sizeof(header));
	auto* destination = bytes.data() + sizeof(header);
	for (const auto sample : samples)
	{
		const auto bounded = std::isfinite(sample) ? std::clamp(sample, -1.0f, 1.0f) : 0.0f;
		const auto pcm = static_cast<std::int16_t>(bounded * 32767.0f);
		std::memcpy(destination, &pcm, sizeof(pcm));
		destination += sizeof(pcm);
	}
	return bytes;
}

bool WavReadWriter::_Write(std::wstring fileName,
	const std::vector<float>& data,
	unsigned int numVals,
	unsigned int sampleRate) const
{
	if (numVals > data.size())
		return false;
	const auto bytes = EncodePcm16(std::span{ data }.first(numVals), sampleRate);
	if (!bytes || bytes->size() > static_cast<std::uint64_t>(std::numeric_limits<std::streamsize>::max()))
		return false;

	std::ofstream stream(std::filesystem::path(fileName), std::ios::binary);
	if (!stream.is_open())
	{
		const auto error = errno;
		std::cerr << "[ERROR][WAV] write-open path=\"" << utils::EncodeUtf8(fileName)
			<< "\" errno=" << error << std::endl;
		return false;
	}
	stream.write(bytes->data(), static_cast<std::streamsize>(bytes->size()));
	stream.close();
	if (stream.fail())
	{
		std::cerr << "[ERROR][WAV] write/close path=\"" << utils::EncodeUtf8(fileName) << '"' << std::endl;
		return false;
	}
	return true;
}
