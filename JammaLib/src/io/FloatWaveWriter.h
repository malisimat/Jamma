#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>

namespace io
{
	struct FloatWaveFormat
	{
		unsigned int SampleRate;
		unsigned int Channels;
		bool IsValid() const noexcept;
	};

	struct OutputRecordingResult
	{
		std::filesystem::path Path;
		std::string Error;
	};

	class OutputRecordingSink
	{
	public:
		virtual ~OutputRecordingSink() = default;
		virtual OutputRecordingResult Open(FloatWaveFormat format) = 0;
		virtual bool Write(std::span<const float> samples) = 0;
		// A published incomplete file can carry a capture error together with its path.
		virtual OutputRecordingResult Close(bool publish, bool incomplete, std::string error) = 0;
	};

	class FloatWaveWriter final : public OutputRecordingSink
	{
	public:
		explicit FloatWaveWriter(std::filesystem::path directory);
		static OutputRecordingResult WriteFileSamples(const std::filesystem::path& path, unsigned int sampleRate,
			std::span<const float> left, std::span<const float> right = {});
		~FloatWaveWriter() override;
		FloatWaveWriter(const FloatWaveWriter&) = delete;
		FloatWaveWriter& operator=(const FloatWaveWriter&) = delete;
		OutputRecordingResult Open(FloatWaveFormat format) override;
		bool Write(std::span<const float> samples) override;
		OutputRecordingResult Close(bool publish, bool incomplete, std::string error) override;

	private:
		friend class FloatWaveWriterTestAccess;
		struct FileOperations
		{
			bool (*Write)(void*, const void*, std::uint32_t, std::uint32_t&);
			bool (*Flush)(void*);
			bool (*Close)(void*);
		};
		static const FileOperations Win32FileOperations;
		OutputRecordingResult OpenTemporary();
		bool WriteHeader();
		bool WriteBytes(const void* data, std::size_t bytes);
		std::filesystem::path _directory, _temporary, _filename, _incompleteFilename;
		void* _file = nullptr;
		FloatWaveFormat _format{};
		std::uint64_t _frames = 0;
		FileOperations _operations = Win32FileOperations;
	};
}
