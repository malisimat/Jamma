#pragma once

#include "../midi/MidiEvent.h"
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace io
{
	// Values only. No engine, editor or device lifetime extends into publication.
	struct ProjectSnapshot
	{
		struct Effect
		{
			std::string Name, Module, ClassId;
			std::uint32_t UniqueId = 0;
			bool Bypass = false, Instrument = false;
			std::vector<std::uint8_t> State;
			std::string GroupId;
			std::uint16_t MidiChannels = 0xffff;
			unsigned int OutputChannels = 2;
		};
		struct Send
		{
			unsigned int Source, Destination;
			double Gain = 1.0;
		};
		struct Channel
		{
			std::string Name;
			double Gain = 1.0;
			bool Muted = false;
			unsigned int Width = 2;
			std::vector<Send> Sends;
			std::vector<Effect> Effects;
		};
		struct Leaf : Channel
		{
			unsigned long Length = 0;
			double Phase = 0;
			bool Midi = false;
			std::vector<float> Samples, RightSamples;
			float Balance = 0;
			std::vector<midi::MidiEvent> Events;
		};
		struct Take : Channel
		{
			double RecordingRate = 1;
			std::vector<Leaf> Leaves;
		};
		struct Station : Channel
		{
			std::vector<Take> Takes;
		};

		std::wstring Name;
		unsigned int SampleRate = 0, Beats = 0;
		unsigned long MasterLength = 0;
		double MasterRecordingRate = 1, Rate = 1, MasterPhase = 0;
		std::vector<Station> Stations;
		std::vector<std::string> Warnings, Omissions;
	};

	class ProjectExporter
	{
	public:
		struct Result
		{
			std::filesystem::path Path;
			std::vector<std::string> Warnings;
			std::string Error;
			bool Cancelled = false;
		};
		virtual ~ProjectExporter() = default;
		virtual Result Export(const ProjectSnapshot& project, const std::filesystem::path& parent) const = 0;
	};
}
