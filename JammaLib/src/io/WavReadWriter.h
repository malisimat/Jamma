#pragma once

#include <optional>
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
