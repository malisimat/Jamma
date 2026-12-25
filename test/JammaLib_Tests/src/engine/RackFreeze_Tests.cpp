#include "StationMidiInstrumentTestSupport.h"

namespace test::freeze
{
	using namespace station_midi;

	class RackFreeze : public ::testing::Test
	{
	protected:
		static constexpr unsigned int Period = 256u;
		static constexpr unsigned int Frames = 64u;
		struct Replay
		{
			std::shared_ptr<ChildMidiTestStation> Bus = MakeStation("Replay");
			std::array<std::shared_ptr<ChildMidiTestTake>, 2> Takes{MakeMidiTake("keys"), MakeMidiTake("bass")};
			std::array<std::shared_ptr<StationMidiInstrumentFakePlugin>, 3> Instruments;
			unsigned int Position = 0u;

			void Prepare()
			{
				Bus->SetupBuffers(Frames);
				// One live Station instrument and two recorded-only instruments. Use
				// the very same channel so an accidental fallback is audible.
				Instruments[2] = AddPlugin(Bus, L"shared.dll");
				for (auto i = 0u; i < 3u; ++i)
				{
					auto& plugin = Instruments[i];
					if (!plugin)
					{
						plugin = std::make_shared<StationMidiInstrumentFakePlugin>();
						ASSERT_TRUE(plugin->Load(L"", 44100.f, Frames, 2u));
					}
					plugin->RenderRole = vst::RenderRole::Instrument;
					plugin->RenderMidiImpulses = true;
					plugin->Patch = static_cast<std::uint8_t>(10u << i);
					if (i == 2u) continue;
					const auto& take = Takes[i];
					take->Record({}, Bus->Name(), {0u}, {"Keys"});
					take->CommitChanges();
					const auto onset = 8u + i * Frames;
					ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0, 0, 60, 100), "Keys", 0u));
					take->Play(0u, Period, 0u);
					ASSERT_EQ(1u, take->GetMidiLoops().size());
					const auto stream = take->GetMidiLoops().front();
					const std::array notes{MidiEvent::MakeNoteOn(onset, 0, 60, 100).WithFlags(MidiEvent::ExactTiming),
						MidiEvent::MakeNoteOff(onset + 16u, 0, 60).WithFlags(MidiEvent::ExactTiming)};
					stream->ReplaceRecordedEvents(notes.data(), notes.size(), Period);
					const auto id = take->Id();
					plugin->SetStateId(id);
					auto chain = std::make_shared<vst::VstChain>();
					chain->AddSlot(plugin);
					const io::JamFile::MidiStreamRack rack{{{"private.dll", false, {}, id}}, id};
					if (i == 0u)
						ASSERT_TRUE(take->SetMidiStreamRack({stream, 0u, rack, chain}, [] { return true; }));
					else
						ASSERT_TRUE(take->InstallCapturedRack(rack, 0u, stream->Id(), chain, [] { return true; }));
					take->CommitChanges();
					Bus->AddTake(take);
				}
				Bus->CommitChanges();
			}

			std::vector<float> Lap()
			{
				std::vector<float> result;
				for (auto i = 0u; i < Period; i += Frames)
				{
					if (i == 2u * Frames)
					{
						EXPECT_TRUE(Bus->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(Position + 8u, 0, 72, 90)));
						EXPECT_TRUE(Bus->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOff(Position + 24u, 0, 72)));
					}
					auto block = RenderStationAudioBlock(Bus, Position, Frames);
					result.insert(result.end(), block.begin(), block.end());
					Position += Frames;
				}
				return result;
			}
		};
	};

	TEST_F(RackFreeze, SerialReferenceHasIndependentRecordedRoutesAndALiveStation)
	{
		Replay first, second;
		for (auto* replay : {&first, &second})
		{
			ASSERT_NO_FATAL_FAILURE(replay->Prepare());
			auto state = replay->Bus->HoldAudioState();
			ASSERT_TRUE(state);
			const auto& midi = state->Midi;
			ASSERT_EQ(3u, midi.MidiDestinations.size());
			ASSERT_EQ(2u, midi.PlaybackDestinations.size());
			for (auto i = 0u; i < 3u; ++i)
			{
				const auto& plugin = replay->Instruments[i];
				const auto destination = std::ranges::find_if(midi.MidiDestinations,
					[&](const auto& target) { return target->Plugin == plugin; });
				ASSERT_NE(midi.MidiDestinations.end(), destination);
				const auto index = destination - midi.MidiDestinations.begin();
				EXPECT_EQ(i == 2u, (midi.DestinationLiveChannels[index] & 1u) != 0u);
				for (auto source = 0u; source < 2u; ++source)
					EXPECT_EQ(source == i, std::ranges::any_of(midi.PlaybackDestinations[source],
						[&](const auto& route) { return route.Index == index && (route.Channels & 1u); }));
			}
		}
		for (auto lap = 0u; lap < 4u; ++lap)
		{
			const auto reference = first.Lap();
			EXPECT_EQ(reference, second.Lap());
			for (auto i = 0u; i < 3u; ++i)
			{
				SCOPED_TRACE(i);
				EXPECT_FLOAT_EQ(reference[8u + i * Frames], 0.1f * (1u << i));
				const auto& plugin = first.Instruments[i];
				EXPECT_EQ((lap + 1u) * Period / Frames, plugin->ProcessCalls);
				EXPECT_EQ(plugin->ProcessCalls, plugin->BeginCalls);
				EXPECT_EQ((lap + 1u) * 2u, plugin->ProcessedEvents.size());
			}
			for (const auto& take : first.Takes) EXPECT_EQ(0u, take->MidiPlayIndex());
		}
	}
}
