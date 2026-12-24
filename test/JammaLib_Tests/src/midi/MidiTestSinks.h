#pragma once

#include <vector>

#include "midi/MidiLoop.h"

namespace test
{
	class MidiLoopCapturingSink : public midi::IMidiSink
	{
	public:
		std::vector<midi::MidiEvent> events;
		void OnEvent(const midi::MidiEvent& ev) noexcept override { events.push_back(ev); }
		void Clear() noexcept { events.clear(); }
	};

	class MidiLoopCapturingOutputSink : public midi::IMidiOutputSink
	{
	public:
		struct CapturedEvent
		{
			unsigned int outputIndex;
			midi::MidiEvent event;
		};

		std::vector<CapturedEvent> events;
		void OnEvent(unsigned int outputIndex, const midi::MidiEvent& ev) noexcept override
		{
			events.push_back({ outputIndex, ev });
		}
	};
}
