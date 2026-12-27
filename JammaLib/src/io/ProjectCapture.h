#pragma once

#include "ProjectExporter.h"
#include "IoSessionExporter.h"

namespace io
{
	class ProjectCapture
	{
	public:
		// Caller holds the lifecycle writer and has drained audio and MIDI.
		static ProjectSnapshot Capture(const std::vector<std::shared_ptr<engine::Station>>& stations,
			std::mutex& sceneMutex, const engine::Quantiser& quantiser, const audio::AudioHost& host,
			unsigned int frequency, const std::function<bool()>& busyLocked);
	};
}
