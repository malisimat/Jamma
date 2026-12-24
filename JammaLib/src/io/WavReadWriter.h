#pragma once

#include <functional>
#include <optional>
#include <stop_token>
#include <span>
#include <string>
#include <vector>
#include "FileReadWriter.h"
#include "../utils/StringUtils.h"

namespace io
{
	class WavReadWriter :
		public FileReadWriter<std::vector<float>>
	{
	public:
		static std::optional<std::string> EncodePcm16(std::span<const float> samples, unsigned int sampleRate);
		static std::optional<std::tuple<std::vector<float>, unsigned int, unsigned int>> ReadPcm16(
			const std::wstring& fileName, unsigned int maxVals, unsigned int minVals,
			std::optional<unsigned int> expectedSampleRate, std::stop_token stop,
			const std::function<void(std::size_t)>& reserveBytes);

	protected:
		std::optional<std::tuple<std::vector<float>, unsigned int, unsigned int>>
			_Read(const std::wstring& fileName, unsigned int maxVals) const override;

		bool _Write(std::wstring fileName,
			const std::vector<float>& buffer,
			unsigned int numSamps,
			unsigned int sampleRate) const override;

	private:
		struct Pcm16;
	};
}
