///////////////////////////////////////////////////////////
//
// Author 2019 Matt Jones
// Subject to the MIT license, see LICENSE file.
//
///////////////////////////////////////////////////////////

#include "UserConfig.h"
#include "../engine/Quantiser.h"
#include <limits>
#include <cmath>

using namespace io;

namespace io
{
	class UserConfigReader
	{
	public:
		template<typename Settings>
		static std::vector<Settings> Devices(const std::vector<Json::JsonPart>& entries)
		{
			std::vector<Settings> devices;
			devices.reserve(entries.size());
			for (const auto& entry : entries)
				if (auto device = Settings::FromJson(entry))
				{
					if (device->Name.empty()) device->Name = "default";
					devices.push_back(std::move(*device));
				}
			return devices;
		}
	};
}

std::optional<UserConfig> UserConfig::FromJson(const Json::JsonPart& json)
{
	const auto audio = Json::Get<Json::JsonPart>(json, "audio");
	if (!audio) return std::nullopt;
	auto parsedAudio = AudioSettings::FromJson(*audio);
	if (!parsedAudio) return std::nullopt;

	UserConfig config;
	config.Audio = std::move(*parsedAudio);

	if (const auto loop = Json::Get<Json::JsonPart>(json, "loop"))
		if (auto settings = LoopSettings::FromJson(*loop)) config.Loop = *settings;

	if (const auto trigger = Json::Get<Json::JsonPart>(json, "trigger"))
	{
		const auto settings = TriggerSettings::FromJson(*trigger);
		if (!settings) return std::nullopt;
		config.Trigger = *settings;
	}

	if (const auto field = Json::Field(json, "midi"))
	{
		const auto midi = std::get_if<Json::JsonPart>(field);
		if (!midi) return std::nullopt;
		auto settings = MidiConfig::FromJson(*midi);
		if (!settings) return std::nullopt;
		config.Midi = std::move(*settings);
	}

	if (const auto serial = Json::Get<Json::JsonPart>(json, "serial"))
		if (auto settings = SerialConfig::FromJson(*serial)) config.Serial = std::move(*settings);

	return config;
}

bool UserConfig::AudioSettings::ReadLatencyOverride(const Json::JsonPart& json, const char* key, std::optional<int>& result)
{
	const auto field = Json::Field(json, key);
	if (!field) { result.reset(); return true; }
	const auto samples = std::get_if<unsigned long>(field);
	if (!samples || *samples > static_cast<unsigned long>((std::numeric_limits<int>::max)())) return false;
	result = static_cast<int>(*samples);
	return true;
}

std::optional<UserConfig::AudioSettings> UserConfig::AudioSettings::FromJson(const Json::JsonPart& json)
{
	AudioSettings settings{
		.Name = Json::Value<std::string>(json, "name"),
		.SampleRate = Json::GetUnsigned(json, "samplerate").value_or(constants::DefaultSampleRate),
		.BufSize = Json::GetUnsigned(json, "bufsize").value_or(constants::DefaultBufferSizeSamps),
		.NumBuffers = Json::GetUnsigned(json, "numbuffers").value_or(4u),
		.NumChannelsIn = Json::GetUnsigned(json, "numchannelsin").value_or(2u),
		.NumChannelsOut = Json::GetUnsigned(json, "numchannelsout").value_or(2u)
	};
	if (!ReadLatencyOverride(json, InputLatencyOverrideKey, settings.ManualInputLatency) ||
		!ReadLatencyOverride(json, OutputLatencyOverrideKey, settings.ManualOutputLatency)) return std::nullopt;
	if (Json::Field(json, "inlatency") || Json::Field(json, "outlatency"))
		std::clog << "[Audio] Ignoring legacy latency values; using Auto for directions without overrides.\n";
	return settings;
}

std::optional<UserConfig::LoopSettings> UserConfig::LoopSettings::FromJson(const Json::JsonPart& json)
{
	LoopSettings loop;
	loop.FadeSamps = Json::GetUnsigned(json, "fadeSamps").value_or(loop.FadeSamps);
	loop.SeedGrainMinMs = Json::GetUnsigned(json, "seedGrainMinMs").value_or(loop.SeedGrainMinMs);
	loop.SeedGrainTargetMaxMs = Json::GetUnsigned(json, "seedGrainTargetMaxMs").value_or(loop.SeedGrainTargetMaxMs);
	loop.SeedBpmMin = Json::GetUnsigned(json, "seedBpmMin").value_or(loop.SeedBpmMin);
	if (const auto quantisation = Json::Get<std::string>(json, "seedQuantisation"))
		loop.SeedUsesPowers = *quantisation != "multiple";

	if (const auto field = Json::Field(json, "midiSeamMergeWindowMs"))
	{
		const auto window = std::get_if<unsigned long>(field);
		if (!window || *window > (std::numeric_limits<unsigned int>::max)()) return std::nullopt;
		loop.MidiSeamMergeWindowMs = static_cast<unsigned int>(*window);
	}
	return loop;
}

std::optional<UserConfig::TriggerSettings> UserConfig::TriggerSettings::FromJson(const Json::JsonPart& json)
{
	if (const auto field = Json::Field(json, "preDelaySamps"))
	{
		const auto legacy = std::get_if<unsigned long>(field);
		if (!legacy || *legacy != 0ul) return std::nullopt;
	}
	TriggerSettings trigger;
	trigger.DebounceMs = Json::GetUnsigned(json, "debounceMs").value_or(trigger.DebounceMs);
	return trigger;
}

std::optional<UserConfig::MidiSettings> UserConfig::MidiSettings::FromJson(const Json::JsonPart& json)
{
	MidiSettings midi;
	if (const auto name = Json::Get<std::string>(json, "name")) midi.Name = *name;
	midi.Enabled = Json::Value(json, "enabled", midi.Enabled);
	return midi;
}

std::optional<UserConfig::MidiConfig> UserConfig::MidiConfig::FromJson(const Json::JsonPart& json)
{
	const auto field = Json::Field(json, "devices");
	const auto array = std::get_if<Json::JsonArray>(field);
	if (!array) return std::nullopt;

	MidiConfig midi;
	midi.ChannelOverrideTriggers = Json::Value(json, "channelOverrideTriggers", midi.ChannelOverrideTriggers);
	midi.ChannelOverrideLive = Json::Value(json, "channelOverrideLive", midi.ChannelOverrideLive);
	if (array->Length == 0u) return midi;

	// The legacy reader represents [] as one token with no bool elements.
	const auto entries = array->Length == 1u ? Json::ArrayOrEmpty<Json::JsonPart>(field) : Json::Array<Json::JsonPart>(field);
	if (!entries) return std::nullopt;

	// Repeated names request distinct physical ports with the same display name.
	midi.Devices = UserConfigReader::Devices<MidiSettings>(*entries);
	return midi;
}

std::optional<UserConfig::SerialSettings> UserConfig::SerialSettings::FromJson(const Json::JsonPart& json)
{
	SerialSettings serial;
	if (const auto name = Json::Get<std::string>(json, "name"); name && !name->empty()) serial.Name = *name;
	if (const auto port = Json::Get<std::string>(json, "port")) serial.Port = *port;
	serial.BaudRate = Json::GetUnsigned(json, "baudrate").value_or(serial.BaudRate);
	serial.Enabled = Json::Value(json, "enabled", serial.Enabled);
	return serial;
}

std::optional<UserConfig::SerialConfig> UserConfig::SerialConfig::FromJson(const Json::JsonPart& json)
{
	SerialConfig serial;
	const auto field = Json::Field(json, "devices");
	if (std::get_if<Json::JsonArray>(field))
	{
		if (const auto entries = Json::Array<Json::JsonPart>(field))
			serial.Devices = UserConfigReader::Devices<SerialSettings>(*entries);
	}
	else if (auto single = SerialSettings::FromJson(json))
		serial.Devices.push_back(std::move(*single));

	return serial;
}

// Checked conversion: milliseconds remain canonical until capture begins.
std::optional<std::int32_t> UserConfig::TriggerPreDelaySamples(double milliseconds, unsigned int sampleRate) noexcept
{
	if (!std::isfinite(milliseconds) || milliseconds < -static_cast<double>(constants::MaxTriggerPreDelayMs) ||
		milliseconds > constants::MaxTriggerPreDelayMs || sampleRate == 0u) return std::nullopt;
	const auto samples = std::round(milliseconds * static_cast<double>(sampleRate) / 1000.0);
	if (samples < (std::numeric_limits<std::int32_t>::min)() ||
		samples > (std::numeric_limits<std::int32_t>::max)()) return std::nullopt;
	const auto capacity = TriggerHistorySamples(sampleRate);
	if (!capacity || std::abs(samples) > *capacity ||
		samples < -static_cast<double>(constants::MaxLoopFadeSamps)) return std::nullopt;
	return static_cast<std::int32_t>(samples);
}

std::optional<unsigned int> UserConfig::TriggerHistorySamples(unsigned int sampleRate) noexcept
{
	if (sampleRate == 0u) return std::nullopt;
	const auto samples = std::ceil(constants::MaxTriggerPreDelayMs * static_cast<double>(sampleRate) / 1000.0);
	// Both the signed storage cursor and its retained fade prefix must fit.
	if (samples > (std::numeric_limits<std::int32_t>::max)() - constants::MaxLoopFadeSamps ||
		samples + constants::MaxLoopFadeSamps >= constants::MaxLoopBufferSize) return std::nullopt;
	return static_cast<unsigned int>(samples);
}

unsigned int UserConfig::AdcBufferDelay(unsigned int inLatency, unsigned int sampleRate) const {
	const auto alignment = TriggerLoopAlignmentSamps(sampleRate);
	return inLatency >= alignment ? 0u : alignment - inLatency;
}

// How long to continue recording after trigger to end loop recording, in samples
unsigned int UserConfig::EndRecordingSamps(int error) const {
	if (error > 0)
	{
		if (error > (int)constants::MaxLoopFadeSamps)
			return 0;
	}

	return constants::MaxLoopFadeSamps - error;
}

// The index at which to start playing a loop after trigger to end recording,
// in samples (includes intro, so zero is first index of intro, not the loop)
unsigned long UserConfig::LoopPlayPos(int error,
	unsigned long loopLength,
	unsigned int outLatency) const {
	auto loopStart = (unsigned long)constants::MaxLoopFadeSamps;
	auto fadeSamps = 0u;// Loop.FadeSamps;
	auto playPos = (loopStart - fadeSamps) + outLatency;
	auto bufSize = loopLength + loopStart;
	
	if (loopLength > 0)
	{
		if (error >= 0)
		{
			// If positive error, move playpos forward to skip time
			// already lost due to late trigger
			playPos += error;

			while (playPos >= bufSize)
				playPos -= loopLength;
		}
		else
		{
			// If negative error, then move position backwards
			// to fill in time until trigger should have been pressed
			auto appliedError = false;
			auto foundPos = false;

			while (!foundPos)
			{
				if (!appliedError)
				{
					if (playPos < (unsigned long)(-error))
						playPos += loopLength;
					else
					{
						playPos += error;
						appliedError = true;
					}
				}
				else
				{
					if (playPos < loopStart)
						playPos += loopLength;
					else
						foundPos = true;
				}
			}
		}

		// For first play, since buffers may still be filling up
		// then play from before the loop starts to avoid glitches
		if (playPos > loopLength)
			playPos -= loopLength;
	}

	return playPos;
}

unsigned int UserConfig::TriggerLoopAlignmentSamps(unsigned int sampleRate) const
{
	const auto rate = sampleRate ? sampleRate : (Audio.SampleRate ? Audio.SampleRate : constants::DefaultSampleRate);
	return constants::MaxLoopFadeSamps + TriggerHistorySamples(rate).value_or(0u);
}

long UserConfig::OverdubSourceReadOffset(unsigned int outLatency, unsigned int sampleRate) const
{
	return -static_cast<long>(TriggerLoopAlignmentSamps(sampleRate) + outLatency);
}

unsigned long UserConfig::OverdubPlayPos(int error, unsigned long loopLength) const
{
	return LoopPlayPos(error, loopLength, 0u);
}

std::optional<UserConfig::SeedLoopTiming> UserConfig::DeduceLoopTiming(unsigned long loopLengthSamps,
	unsigned int sampleRate) const
{
	if ((0ul == loopLengthSamps) || (0u == sampleRate))
		return std::nullopt;

	engine::QuantisationPolicy policy;
	policy.SeedGrainMinMs = Loop.SeedGrainMinMs;
	policy.SeedGrainTargetMaxMs = Loop.SeedGrainTargetMaxMs;
	policy.SeedBpmMin = Loop.SeedBpmMin;
	policy.SeedUsesPowers = Loop.SeedUsesPowers;

	auto timingOpt = engine::Quantiser::DeduceSeedTiming(loopLengthSamps, sampleRate, policy);
	if (!timingOpt.has_value())
		return std::nullopt;

	const auto timingValue = timingOpt.value();
	SeedLoopTiming timing;
	timing.GrainSamps = timingValue.SeedSamps;
	timing.LoopGrains = timingValue.SeedCount;
	timing.Bpm = timingValue.Bpm;
	timing.Bpi = timingValue.Bpi;
	return timing;
}
