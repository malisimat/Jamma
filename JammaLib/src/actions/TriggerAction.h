#pragma once

#include <cstdint>
#include <optional>
#include <vector>
#include "Action.h"
#include "CommonTypes.h"
#include "../base/BounceWriter.h"

namespace actions
{
	class TriggerAction :
		public base::Action
	{
	public:
		TriggerAction() = default;

	public:
		enum TriggerActionType
		{
			TRIGGER_REC_START,
			TRIGGER_REC_END,
			TRIGGER_DITCH,
			TRIGGER_DITCH_UNMUTE,
			TRIGGER_OVERDUB_START,
			TRIGGER_OVERDUB_END,
			TRIGGER_PUNCHIN_START,
			TRIGGER_PUNCHIN_END
		};

	public:
		struct MidiCaptureSource
		{
			std::uint8_t EffectiveChannel = 0u;
			std::optional<std::uint16_t> DeviceIndex;
		};

		TriggerActionType ActionType = TRIGGER_REC_START;
		std::string TargetId;
		std::string SourceId;
		unsigned long SampleCount = 0ul;
		std::optional<std::uint32_t> MidiSample;
		std::optional<MidiCaptureSource> CaptureMidiSource;
		std::uint64_t CaptureToken = 0u;
		double PreDelayMs = 0.0;
		std::vector<unsigned int> InputChannels;
		// Capture-slot indices of left members; each right member is left + 1.
		std::vector<unsigned int> StereoLinks;
		std::vector<std::string> MidiInputDevices;
		std::shared_ptr<base::BounceWriter> OverdubWriter;
		bool ApplyToTargetTake = true;
		bool ApplyToSourceTake = true;
		bool ApplyToTargetAudio = true;
		bool ApplyToTargetMidi = true;
		bool IsSourceLossCancellation = false;
	};
}
