///////////////////////////////////////////////////////////
//
// Author 2024 Matt Jones
// Subject to the MIT license, see LICENSE file.
//
///////////////////////////////////////////////////////////

#pragma once

#ifdef JAMMA_VST3_ENABLED
#include <array>
#include <cstddef>
#include <cstdint>
#include "../midi/MidiBlockTiming.h"
#include "../midi/MidiEvent.h"
#include "ReservedMidiEvents.h"
#include "vst3sdk/pluginterfaces/vst/ivstevents.h"
#include "vst3sdk/pluginterfaces/vst/ivstmidicontrollers.h"
#include "vst3sdk/pluginterfaces/vst/ivstparameterchanges.h"

namespace vst::vst3
{
	using Steinberg::int8;
	using Steinberg::int32;
	using Steinberg::uint8;
	using Steinberg::tresult;
	using Steinberg::kInvalidArgument;
	using Steinberg::kOutOfMemory;
	using Steinberg::kResultOk;
	using Steinberg::Vst::Event;
	using Steinberg::Vst::IEventList;
	using Steinberg::Vst::IParameterChanges;
	using Steinberg::Vst::IParamValueQueue;
	using Steinberg::Vst::kAfterTouch;
	using Steinberg::Vst::kCtrlProgramChange;
	using Steinberg::Vst::kPitchBend;
	using Steinberg::Vst::ParamID;
	using Steinberg::Vst::ParamValue;

	// Result of classifying a MIDI event's sample offset against the current
	// process block window. Shared by FixedEventList::AddMidiEvent (native VST3
	// events) and Vst3Plugin::SendMidiEvent (mapped controller parameter points)
	// so the two paths cannot drift apart.
	struct MidiBlockPlacement
	{
		bool Accepted = false; // false => drop entirely (late arrival, non-realtime)
		int32 SampleOffset = 0;
	};

	class FixedEventList final : public IEventList
	{
	public:
		static constexpr int32 MaxEvents = 256;

		FixedEventList() :
			_blockStartSample(0u),
			_blockNumSamples(0u),
			_events{}
		{
			FUNKNOWN_CTOR
		}

		~FixedEventList() noexcept { FUNKNOWN_DTOR }

		void BeginBlock(std::uint32_t blockStartSample, std::uint32_t numSamples) noexcept
		{
			_blockStartSample = blockStartSample;
			_blockNumSamples = numSamples;
			ClearEvents();
		}

		std::uint32_t BlockStartSample() const noexcept { return _blockStartSample; }
		std::uint32_t BlockNumSamples() const noexcept { return _blockNumSamples; }

		// Classifies midiEvent's sample offset against [blockStartSample,
		// blockStartSample + blockNumSamples). Static so both the native-event path
		// (below) and the mapped-parameter path in Vst3Plugin::SendMidiEvent reuse
		// the exact same rule.
		static MidiBlockPlacement ComputeBlockPlacement(const midi::MidiEvent& midiEvent,
			std::uint32_t blockStartSample, std::uint32_t blockNumSamples, bool isRealtime) noexcept
		{
			MidiBlockPlacement placement;
			if (blockNumSamples == 0u)
				return placement;

			const auto position = midi::ClassifyMidiSampleInBlock(midiEvent.sampleOffset,
				blockStartSample, blockNumSamples);
			const bool inWindow = position == midi::MidiBlockSamplePosition::Due;
			if (!inWindow && !isRealtime)
				return placement;

			placement.Accepted = true;
			placement.SampleOffset = inWindow
				? static_cast<int32>(midi::MidiSampleDelta(midiEvent.sampleOffset, blockStartSample))
				: 0;
			return placement;
		}

		bool AddMidiEvent(const midi::MidiEvent& midiEvent, bool isRealtime, bool panic = false) noexcept
		{
			const auto placement = ComputeBlockPlacement(midiEvent, _blockStartSample, _blockNumSamples, isRealtime);
			if (!placement.Accepted) return false;
			// Reserve release slots without displacing an accepted attack.
			constexpr int32 ReservedReleases = 64;
			if (!panic && (_events.NormalCount() >= MaxEvents || (!midiEvent.IsNoteOff() && _events.NormalCount() >= MaxEvents - ReservedReleases)))
				return false;

			Event event{};
			event.busIndex = 0;
			event.sampleOffset = placement.SampleOffset;
			event.ppqPosition = 0.0;
			event.flags = isRealtime ? Event::kIsLive : 0;

			if (midiEvent.IsNoteOn())
			{
				event.type = Event::kNoteOnEvent;
				event.noteOn.channel = midiEvent.Channel();
				event.noteOn.pitch = midiEvent.data1;
				event.noteOn.tuning = 0.0f;
				event.noteOn.velocity = static_cast<float>(midiEvent.data2) / 127.0f;
				event.noteOn.length = 0;
				event.noteOn.noteId = -1;
			}
			else if (midiEvent.IsNoteOff())
			{
				event.type = Event::kNoteOffEvent;
				event.noteOff.channel = midiEvent.Channel();
				event.noteOff.pitch = midiEvent.data1;
				event.noteOff.tuning = 0.0f;
				event.noteOff.velocity = static_cast<float>(midiEvent.data2) / 127.0f;
				event.noteOff.noteId = -1;
			}
			else if (midiEvent.MessageType() == 0xA0) // Polyphonic Key Pressure
			{
				event.type = Event::kPolyPressureEvent;
				event.polyPressure.channel = midiEvent.Channel();
				event.polyPressure.pitch = midiEvent.data1;
				event.polyPressure.pressure = static_cast<float>(midiEvent.data2) / 127.0f;
				event.polyPressure.noteId = -1;
			}
			else if (midiEvent.MessageType() == 0xB0) // Control Change
			{
				event.type = Event::kLegacyMIDICCOutEvent;
				event.midiCCOut.controlNumber = midiEvent.data1;
				event.midiCCOut.channel = static_cast<int8>(midiEvent.Channel());
				event.midiCCOut.value = static_cast<int8>(midiEvent.data2);
				event.midiCCOut.value2 = 0;
			}
			else if (midiEvent.MessageType() == 0xC0) // Program Change
			{
				event.type = Event::kLegacyMIDICCOutEvent;
				event.midiCCOut.controlNumber = static_cast<uint8>(kCtrlProgramChange);
				event.midiCCOut.channel = static_cast<int8>(midiEvent.Channel());
				event.midiCCOut.value = static_cast<int8>(midiEvent.data1);
				event.midiCCOut.value2 = 0;
			}
			else if (midiEvent.MessageType() == 0xD0) // Channel Pressure
			{
				event.type = Event::kLegacyMIDICCOutEvent;
				event.midiCCOut.controlNumber = static_cast<uint8>(kAfterTouch);
				event.midiCCOut.channel = static_cast<int8>(midiEvent.Channel());
				event.midiCCOut.value = static_cast<int8>(midiEvent.data1);
				event.midiCCOut.value2 = 0;
			}
			else if (midiEvent.MessageType() == 0xE0) // Pitch Bend
			{
				event.type = Event::kLegacyMIDICCOutEvent;
				event.midiCCOut.controlNumber = static_cast<uint8>(kPitchBend);
				event.midiCCOut.channel = static_cast<int8>(midiEvent.Channel());
				event.midiCCOut.value = static_cast<int8>(midiEvent.data1);
				event.midiCCOut.value2 = static_cast<int8>(midiEvent.data2);
			}
			else
			{
				return false;
			}

			return _events.Append(event, panic);
		}

		void SortByOffset() noexcept { _events.SortByOffset([](const Event& event) { return event.sampleOffset; }); }
		void ClearEvents() noexcept { _events.Clear(); _overflow = false; }
		bool Overflowed() const noexcept { return _overflow; }
		int32 PLUGIN_API getEventCount() override { return static_cast<int32>(_events.Count()); }

		tresult PLUGIN_API getEvent(int32 index, Event& e) override
		{
			if (index < 0 || static_cast<std::size_t>(index) >= _events.Count())
				return kInvalidArgument;

			e = _events.At(static_cast<std::size_t>(index));
			return kResultOk;
		}

		tresult PLUGIN_API addEvent(Event& e) override
		{
			if (_events.Append(e)) return kResultOk;
			_overflow = true;
			return kOutOfMemory;
		}

		DECLARE_FUNKNOWN_METHODS

	private:
		std::uint32_t _blockStartSample;
		std::uint32_t _blockNumSamples;
		ReservedMidiEvents<Event, MaxEvents> _events;
		bool _overflow = false;
	};

	class FixedParamValueQueue final : public IParamValueQueue
	{
	public:
		static constexpr int32 MaxPoints = 32;

		FixedParamValueQueue() :
			_paramId(0),
			_count(0),
			_offsets{},
			_values{}
		{
			FUNKNOWN_CTOR
		}

		~FixedParamValueQueue() noexcept { FUNKNOWN_DTOR }

		void Begin(ParamID paramId) noexcept
		{
			_paramId = paramId;
			_count = 0;
		}

		void SortByOffset() noexcept
		{
			for (int32 index = 1; index < _count; ++index)
			{
				auto position = index;
				const auto offset = _offsets[index];
				const auto value = _values[index];
				while (position > 0 && offset < _offsets[position - 1])
				{
					_offsets[position] = _offsets[position - 1];
					_values[position] = _values[position - 1];
					--position;
				}
				_offsets[position] = offset;
				_values[position] = value;
			}
		}

		ParamID PLUGIN_API getParameterId() override
		{
			return _paramId;
		}

		int32 PLUGIN_API getPointCount() override
		{
			return _count;
		}

		tresult PLUGIN_API getPoint(int32 index, int32& sampleOffset, ParamValue& value) override
		{
			if (index < 0 || index >= _count)
				return kInvalidArgument;

			sampleOffset = _offsets[static_cast<std::size_t>(index)];
			value = _values[static_cast<std::size_t>(index)];
			return kResultOk;
		}

		tresult PLUGIN_API addPoint(int32 sampleOffset, ParamValue value, int32& index) override
		{
			if (_count >= MaxPoints)
			{
				index = _count - 1;
				if (index >= 0)
				{
					_offsets[static_cast<std::size_t>(index)] = sampleOffset;
					_values[static_cast<std::size_t>(index)] = value;
					return kResultOk;
				}
				return kOutOfMemory;
			}

			index = _count;
			_offsets[static_cast<std::size_t>(_count)] = sampleOffset;
			_values[static_cast<std::size_t>(_count)] = value;
			++_count;
			return kResultOk;
		}

		DECLARE_FUNKNOWN_METHODS

	private:
		ParamID _paramId;
		int32 _count;
		std::array<int32, MaxPoints> _offsets;
		std::array<ParamValue, MaxPoints> _values;
	};

	class FixedParameterChanges final : public IParameterChanges
	{
	public:
		static constexpr int32 MaxQueues = 256;

		FixedParameterChanges() :
			_count(0),
			_queues{}
		{
			FUNKNOWN_CTOR
		}

		~FixedParameterChanges() noexcept { FUNKNOWN_DTOR }

		void BeginBlock() noexcept
		{
			_count = 0;
		}

		void SortByOffset() noexcept
		{
			for (int32 index = 0; index < _count; ++index)
				_queues[index].SortByOffset();
		}

		int32 PLUGIN_API getParameterCount() override
		{
			return _count;
		}

		IParamValueQueue* PLUGIN_API getParameterData(int32 index) override
		{
			if (index < 0 || index >= _count)
				return nullptr;
			return &_queues[static_cast<std::size_t>(index)];
		}

		IParamValueQueue* PLUGIN_API addParameterData(const ParamID& id, int32& index) override
		{
			for (int32 i = 0; i < _count; ++i)
			{
				auto& queue = _queues[static_cast<std::size_t>(i)];
				if (queue.getParameterId() == id)
				{
					index = i;
					return &queue;
				}
			}

			if (_count >= MaxQueues)
			{
				index = _count - 1;
				return nullptr;
			}

			auto& queue = _queues[static_cast<std::size_t>(_count)];
			queue.Begin(id);
			index = _count;
			++_count;
			return &queue;
		}

		DECLARE_FUNKNOWN_METHODS

	private:
		int32 _count;
		std::array<FixedParamValueQueue, MaxQueues> _queues;
	};
}
#endif
