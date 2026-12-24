#pragma once

#include <memory>
#include <string>
#include <iostream>
#include "Resource.h"
#include "../io/WavReadWriter.h"

namespace resources
{
	class WavResource :
		public Resource
	{
	public:
		WavResource(std::string name, std::vector<float> audioBuf, unsigned int numSamps, unsigned int sampleRate);
		~WavResource();

		// Delete the copy constructor/assignment
		WavResource(const WavResource&) = delete;
		WavResource& operator=(const WavResource&) = delete;

		WavResource(WavResource&&) = delete;
		WavResource& operator=(WavResource&&) = delete;

	public:
		virtual Type GetType() const override { return WAV; }

	public:
		unsigned int Length() const;
		const std::vector<float>& Buffer();
		static std::optional<std::tuple<std::vector<float>, unsigned int, unsigned int>> Load(const std::string& wavFile);

	private:
		unsigned int _numSamps;
		unsigned int _sampleRate;
		std::vector<float> _audioBuf;
	};
}
