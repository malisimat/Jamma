#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace audio
{
	enum class LatencySource { Inactive, Device, Manual };

	struct AsioLatencyReport
	{
		bool Queried = false;
		long Status = 0;
		long RawInputSamples = 0;
		long RawOutputSamples = 0;
		std::optional<unsigned int> InputSamples;
		std::optional<unsigned int> OutputSamples;
	};

	struct AudioStreamParams
	{
		std::string Name; // The actual name of the device
		unsigned int SampleRate; // The actual sample rate of the stream, in Hz
		unsigned int NumBuffers; // The buffer size used by the device
		unsigned int BufSize; // The buffer size used by the device
		unsigned int InputLatency; // Effective input latency, in device frames
		unsigned int OutputLatency; // Effective output latency, in device frames
		unsigned int NumInputChannels; // The number of input channels for the stream
		unsigned int NumOutputChannels; // The number of output channels for the stream

		AsioLatencyReport LatencyReport;
		LatencySource InputLatencySource = LatencySource::Inactive;
		LatencySource OutputLatencySource = LatencySource::Inactive;
		std::uint64_t StreamRevision = 0u;
		std::uint64_t SettingsRevision = 0u;
		std::uint64_t LatencyRevision = 0u;
		// Program PDC is downstream from recorded Station alignment. Physical
		// latency, input history, network and OutputRecorder use the fields above.
		unsigned ProgramDelay = 0;
		unsigned HeardOutputLatency() const noexcept { return OutputLatency + ProgramDelay; }

		void PrintParams() const;
	};
}
