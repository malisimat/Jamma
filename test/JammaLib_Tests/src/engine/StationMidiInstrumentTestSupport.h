#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "../vst/InertVstPlugin.h"
#include "actions/JobAction.h"
#include "base/AudioSink.h"
#include "engine/LoopTake.h"
#include "engine/Station.h"
#include "engine/StationLiveRacks.h"
#include "io/JamFile.h"
#include "midi/MidiEvent.h"
#include "vst/VstChain.h"

class engine::StationLiveRacksTestAccess
{
public:
	static void SetLiveRack(StationLiveRacks& racks, base::SelectDepth depth, const std::string& id, unsigned int channel,
		std::shared_ptr<vst::VstChain> chain, bool activeTemplate = false)
	{
		std::vector<io::JamFile::VstEntry> entries;
		for (std::size_t index = 0u; index < chain->NumPlugins(); ++index)
		{
			auto& entry = entries.emplace_back();
			entry.GroupId = id;
			entry.Id = chain->GetPlugin(index)->StateId();
			entry.Path = "test-live-rack.dll";
		}
		StationLiveRacks::LiveRackGroup group{{channel, std::move(entries)}, std::move(chain)};
		if (!activeTemplate)
		{
			racks._liveRackGroups[depth] = {std::move(group)};
			return;
		}
		using Mode = io::JamFile::VstRackMode;
		racks._activeRackTemplate = std::move(group);
		racks._initialTemplateEntries = racks._activeRackTemplate->Configuration.Entries;
		if (depth != base::DEPTH_STATION)
			racks.SetRackMode(depth == base::DEPTH_LOOP ? Mode::NewRackPerLoop : Mode::NewRackPerTake);
	}
};

namespace test::station_midi
{
	using actions::JobAction;
	using engine::LoopTake;
	using engine::LoopTakeParams;
	using engine::Station;
	using engine::StationParams;
	using midi::MidiEvent;

	class StationMidiInstrumentFakePlugin final : public test::InertVstPlugin
	{
	public:

		bool Load(const std::wstring&, float, unsigned int, unsigned int hostedChannels,
			vst::HostedLayoutMode = vst::HostedLayoutMode::Exact) override
		{
			_loaded = true;
			HostedChannels = hostedChannels;
			return true;
		}

		void Unload() override { _loaded = false; }
		void ProcessBlock(float* samples, int32_t count) noexcept override
		{ float* channels[]{samples}; ProcessBlockMulti(channels, 1, count); }

		void ProcessBlockMulti(float* const* channels, int32_t numChannels, int32_t numSamples) noexcept override
		{
			ProcessCalls++;
			LastBlockProcessed = !SkipNextProcess && !_bypassed && numChannels >= static_cast<int>(HostedChannels);
			SkipNextProcess = false;
			if (!LastBlockProcessed) return;
			if (channels && numChannels > 0 && channels[0] && numSamples > 0) ObservedInput = channels[0][0];
			if (ReplaceOutput)
				for (int channel = 0; channel < numChannels; ++channel)
					std::fill_n(channels[channel], numSamples, OutputValue);
			else if (OutputValue != 0.0f)
				for (int channel = 0; channel < numChannels; ++channel)
					for (int sample = 0; sample < numSamples; ++sample) channels[channel][sample] *= OutputValue;
			ProcessedEvents.insert(ProcessedEvents.end(), BlockEvents.begin(), BlockEvents.end());
			if (EchoGeneratedMidi)
				for (auto event : BlockEvents)
				{
					event.sampleOffset -= BlockStart;
					CaptureGeneratedMidi(event);
				}
			if (RenderMidiImpulses && channels && numChannels > 0 && channels[0])
				for (const auto& event : BlockEvents)
					if (event.IsNoteOn() && event.sampleOffset >= BlockStart
						&& event.sampleOffset - BlockStart < static_cast<std::uint32_t>(numSamples))
						channels[0][event.sampleOffset - BlockStart] += Patch ? *Patch / 100.0f : 1.0f;
			if (RenderAudioDelay && LatencySamps > 0 && LatencySamps < 512)
				for (auto sample = 0; sample < numSamples; ++sample)
				{
					for (auto channel = 0; channel < numChannels && channel < 2; ++channel)
					{
						if (!channels[channel]) continue;
						const auto input = channels[channel][sample];
						DelayHistory[channel][DelayIndex] = input;
						channels[channel][sample] = DelayHistory[channel][
							(DelayIndex + 512u - static_cast<unsigned int>(LatencySamps)) % 512u];
					}
					DelayIndex = (DelayIndex + 1u) % 512u;
				}
		}

		void BeginMidiBlock(std::uint32_t blockStartSample,
			std::uint32_t numSamples) noexcept override
		{
			BlockStart = blockStartSample;
			BlockSamples = numSamples;
			BeginCalls++;
			LastBlockProcessed = false;
			AcceptedThisBlock = 0u;
			BlockEvents.clear();
		}

		void SendMidiEvent(const MidiEvent& event, bool isRealtime) noexcept override
		{
			Events.push_back(event);
			BlockEvents.push_back(event);
			RealtimeFlags.push_back(isRealtime);
		}

		bool TrySendMidiEvent(const MidiEvent& event, bool isRealtime) noexcept override
		{
			if (AcceptedThisBlock >= MaxAcceptedPerBlock) return false;
			++AcceptedThisBlock;
			SendMidiEvent(event, isRealtime);
			return true;
		}
		bool MidiBlockWasProcessed() const noexcept override { return LastBlockProcessed; }
		std::function<std::vector<std::uint8_t>()> ReadState;
		std::vector<std::uint8_t> GetState() const override
		{
			if (Patch) return {*Patch};
			return ReadState ? ReadState() : std::vector<std::uint8_t>{};
		}
		void SetState(const std::vector<std::uint8_t>& state) override
		{
			++RestoreCalls;
			if (!state.empty()) Patch = state.front();
		}

		void SetParameter(unsigned int index, float value) noexcept override
		{
			ParamSetCalls++;
			LastParamIndex = index;
			LastParamValue = value;
		}

		float GetParameter(unsigned int index) const noexcept override
		{
			(void)index;
			return LastParamValue;
		}

		bool IsLoaded() const noexcept override { return _loaded; }
		const std::string& Name() const noexcept override { return _name; }
		vst::RenderRole Role() const noexcept override { return RenderRole; }
		vst::MidiInputCapabilities MidiInput() const noexcept override { return MidiCapabilities; }
		vst::MidiInputCapabilities MidiCapabilities{true, true, true};
		unsigned int HostedChannelCount() const noexcept override { return HostedChannels; }
		vst::RenderRole RenderRole = vst::RenderRole::Effect;
		bool ReplaceOutput = false;
		bool EchoGeneratedMidi = false;
		bool HasMidiOutput() const noexcept override { return EchoGeneratedMidi; }
		float ObservedInput = 0.0f;
		float OutputValue = 0.0f;
		void SetBypassed(bool bypass) noexcept override { _bypassed = bypass; }
		bool IsBypassed() const noexcept override { return _bypassed; }
		int GetLatencySamples() const noexcept override { return LatencySamps; }
		void PollPendingChanges() const noexcept override { ++PollCalls; }
		mutable unsigned int PollCalls = 0u;

		std::uint32_t BlockStart = 0u;
		std::uint32_t BlockSamples = 0u;
		unsigned int BeginCalls = 0u;
		unsigned int HostedChannels = 0u;
		unsigned int ProcessCalls = 0u;
		unsigned int ParamSetCalls = 0u;
		unsigned int LastParamIndex = 0u;
		float LastParamValue = 0.0f;
		int LatencySamps = 0;
		bool RenderMidiImpulses = false;
		std::optional<std::uint8_t> Patch;
		unsigned int RestoreCalls = 0u;
		bool RenderAudioDelay = false;
		std::array<std::array<float, 512u>, 2u> DelayHistory{};
		unsigned int DelayIndex = 0u;
		std::size_t MaxAcceptedPerBlock = static_cast<std::size_t>(-1);
		std::size_t AcceptedThisBlock = 0u;
		bool SkipNextProcess = false;
		bool LastBlockProcessed = true;
		std::vector<MidiEvent> BlockEvents;
		std::vector<MidiEvent> ProcessedEvents;
		std::vector<MidiEvent> Events;
		std::vector<bool> RealtimeFlags;

	private:
		bool _loaded = false;
		bool _bypassed = false;
		std::string _name = "fake-midi-plugin";
	};

	class StationMidiInstrumentCaptureSink : public base::AudioSink
	{
	public:
		explicit StationMidiInstrumentCaptureSink(unsigned int bufSize) : Samples(bufSize, 0.0f) {}

		void OnBlockWrite(const base::AudioWriteRequest& request, int writeOffset) override
		{
			for (auto sampleIndex = 0u; sampleIndex < request.numSamps; ++sampleIndex)
			{
				auto bufferIndex = _writeIndex + writeOffset + sampleIndex;
				// Several Station buses can feed one DAC. Match AudioBuffer's mix
				// so a silent later bus cannot overwrite the instrument.
				if (bufferIndex < Samples.size())
					Samples[bufferIndex] = request.fadeCurrent * Samples[bufferIndex] +
						request.fadeNew * request.samples[sampleIndex * request.stride];
			}
		}

		void EndWrite(unsigned int numSamps, bool updateIndex) override
		{
			if (updateIndex)
				_writeIndex += numSamps;
		}

		std::vector<float> Samples;
	};

	class StationMidiInstrumentCaptureMultiSink : public base::MultiAudioSink
	{
	public:
		StationMidiInstrumentCaptureMultiSink(unsigned int numChannels, unsigned int bufSize)
		{
			for (auto channel = 0u; channel < numChannels; ++channel)
				_sinks.push_back(std::make_shared<StationMidiInstrumentCaptureSink>(bufSize));
		}

		unsigned int NumInputChannels(base::Audible::AudioSourceType) const override
		{
			return static_cast<unsigned int>(_sinks.size());
		}

	protected:
		const std::shared_ptr<base::AudioSink> _InputChannel(unsigned int channel,
			base::Audible::AudioSourceType) override
		{
			++InputRequests;
			return channel < _sinks.size() ? _sinks[channel] : nullptr;
		}

	public:
		unsigned int InputRequests = 0u;
		const std::vector<float>& ChannelSamples(unsigned int channel) const { return _sinks.at(channel)->Samples; }

	private:
		std::vector<std::shared_ptr<StationMidiInstrumentCaptureSink>> _sinks;
	};

	class ChildMidiTestStation final : public Station
	{
	public:
		using Station::Station;
		auto HoldAudioState() const { return _BorrowAudioState(); }
		template<class State> void DeliverPrepared(const State& state, std::uint32_t start)
		{ _DeliverMidiBlock(state, 128u, start); }
		bool PublishTestRack(const std::shared_ptr<vst::VstChain>& chain,
			const std::array<midi::MidiChannelRoute, 16>& routes, std::uint16_t mask)
		{
			const StationRackPublication rack{chain, routes, mask};
			return _PublishAudioState(&rack);
		}
		void SetTestLiveRack(base::SelectDepth depth, const std::string& id, unsigned int channel,
			std::shared_ptr<vst::VstChain> chain, bool activeTemplate = false)
		{
			engine::StationLiveRacksTestAccess::SetLiveRack(LiveRacks(), depth, id, channel, std::move(chain), activeTemplate);
		}
	};

	class ChildMidiTestTake final : public LoopTake
	{
	public:
		using LoopTake::LoopTake;
		auto HoldAudioState() const { return _BorrowAudioState(); }
		auto HoldMidiSources() const { return _BorrowMidiLoopSnapshot(); }
	};

	inline void AllowAllMidiChannels(const std::shared_ptr<Station>& station)
	{
		station->SetAllowedMidiChannels({
			1, 2, 3, 4, 5, 6, 7, 8,
			9, 10, 11, 12, 13, 14, 15, 16
		});
	}

	inline std::shared_ptr<ChildMidiTestStation> MakeStation(const std::string& name)
	{
		StationParams params;
		params.Name = name;
		params.Size = { 200, 200 };
		audio::MergeMixBehaviourParams merge;
		auto mixerParams = Station::GetMixerParams(params.Size, merge);
		auto station = std::make_shared<ChildMidiTestStation>(params, mixerParams);
		AllowAllMidiChannels(station);
		station->SetupBuffers(128u);
		station->SetNumDacChannels(2u);
		station->CommitChanges();
		return station;
	}

	inline std::shared_ptr<StationMidiInstrumentFakePlugin> AddPlugin(const std::shared_ptr<Station>& station,
		const std::wstring& path)
	{
		auto plugin = std::make_shared<StationMidiInstrumentFakePlugin>();
		JobAction job;
		job.JobActionType = JobAction::JOB_LOADVST;
		job.VstPath = path;
		job.PreInitPlugin = plugin;
		if (!job.VstManaged) EXPECT_TRUE(station->StageVstJob(job));
		station->OnAction(job);
		station->CommitChanges();
		return plugin;
	}

	inline std::shared_ptr<StationMidiInstrumentCaptureMultiSink> RenderStationBlock(const std::shared_ptr<Station>& station,
		std::uint32_t blockStart,
		unsigned int numSamps = 128u)
	{
		auto sink = std::make_shared<StationMidiInstrumentCaptureMultiSink>(2u, numSamps);
		station->Zero(numSamps, base::Audible::AUDIOSOURCE_LOOPS);
		station->WriteBlock(sink, nullptr, 0, numSamps, blockStart);
		station->EndMultiPlay(numSamps);
		return sink;
	}

	inline std::vector<float> RenderStationAudioBlock(const std::shared_ptr<Station>& station,
		std::uint32_t blockStart, unsigned int numSamps)
	{
		return RenderStationBlock(station, blockStart, numSamps)->ChannelSamples(0u);
	}

	inline std::shared_ptr<ChildMidiTestTake> MakeMidiTake(const std::string& id)
	{
		LoopTakeParams params;
		params.Id = id;
		params.Size = { 100, 100 };
		audio::MergeMixBehaviourParams merge;
		auto mixerParams = LoopTake::GetMixerParams(params.Size, merge);
		return std::make_shared<ChildMidiTestTake>(params, mixerParams);
	}
}
