#include "StationMidiInstrumentTestSupport.h"
#include "engine/FreezeOperation.h"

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

	TEST_F(RackFreeze, ScopeSkipsSharedSynthKeepsSuccessAndRestoresInReverse)
	{
		using Operation = engine::FreezeOperation;
		Replay replay;
		ASSERT_NO_FATAL_FAILURE(replay.Prepare());
		const std::array<std::shared_ptr<engine::Station>, 1> stations{replay.Bus};
		Operation op;
		Operation::Scope scope{replay.Bus.get()};
		const auto reference = replay.Lap();
		const auto run = [&] {
			for (auto i = 0u; i < 20u && op.Busy(); ++i)
			{
				op.Tick(stations);
				EXPECT_EQ(reference, replay.Lap());
			}
			EXPECT_FALSE(op.Busy()) << op.Status();
		};
		ASSERT_TRUE(op.Start(stations, scope, Operation::Action::Freeze));
		op.Tick(stations);
		ASSERT_FALSE(op.Start(stations, scope, Operation::Action::Freeze));
		EXPECT_EQ(0u, Operation::Available(stations, 64u));
		op.Cancel();
		op.Tick(stations);
		EXPECT_EQ(0u, Operation::Inspect(scope).Frozen);
		ASSERT_TRUE(op.Start(stations, scope, Operation::Action::Freeze));
		run();
		EXPECT_EQ(2u, Operation::Inspect(scope).Frozen) << op.Status();
		EXPECT_NE(std::string::npos, op.Status().find("Shared"));
		ASSERT_TRUE(op.Start(stations, scope, Operation::Action::Freeze));
		run();
		ASSERT_TRUE(op.Start(stations, scope, Operation::Action::Unfreeze));
		op.Tick(stations);
		EXPECT_EQ(vst::RackFreeze::State::RestoreRequested, replay.Takes[1]->PreparedVstChain()->Freeze().AudioState());
		EXPECT_TRUE(replay.Takes[0]->MidiStreamRacks().front().Chain->Freeze().Frozen());
		run();
		EXPECT_EQ(0u, Operation::Inspect(scope).Frozen);
		EXPECT_EQ(Operation::SessionBytes, Operation::Available(stations));
	}

	TEST_F(RackFreeze, WarmupRestoresOnlyAfterCleanProcessingAndPreservesPrintOnFailure)
	{
		using Freeze = vst::RackFreeze;
		Replay replay;
		ASSERT_NO_FATAL_FAILURE(replay.Prepare());
		const auto reference = replay.Lap();
		auto& lane = replay.Takes[0]->MidiStreamRacks().front();
		auto& freeze = lane.Chain->Freeze();
		std::string reason;
		for (auto cycle : {1u, 2u})
		{
			auto pass = engine::FreezeOperation::PreparePrivate(*replay.Bus, *lane.Chain, cycle, 65536u, reason);
			ASSERT_TRUE(pass) << reason;
			for (auto i = 0u; i < 3u; ++i) replay.Lap();
			ASSERT_TRUE(freeze.Validate(cycle));
			ASSERT_EQ(reference, replay.Lap());
			ASSERT_TRUE(freeze.Restore());
			freeze.Boundary(false, false);
			EXPECT_EQ(Freeze::Failure::Headroom, pass->RestoreFailure.load());
			EXPECT_EQ(reference, replay.Lap());
			ASSERT_TRUE(freeze.Restore());
			replay.Instruments[0]->SkipNextProcess = true;
			EXPECT_EQ(reference, replay.Lap());
			EXPECT_EQ(Freeze::Failure::Processing, pass->RestoreFailure.load());
			ASSERT_TRUE(freeze.Restore());
			EXPECT_EQ(reference, replay.Lap());
			EXPECT_EQ(Freeze::State::Warming, pass->Status.load());
			freeze.Cancel();
			EXPECT_EQ(reference, replay.Lap());
			EXPECT_TRUE(freeze.Frozen());
			ASSERT_TRUE(freeze.Restore());
			EXPECT_EQ(reference, replay.Lap());
			EXPECT_EQ(reference, replay.Lap());
			ASSERT_EQ(Freeze::State::Live, pass->Status.load());
			freeze.Cancel();
			EXPECT_FALSE(freeze.Active());
		}
	}

	TEST_F(RackFreeze, ReleaseRetriesStayUnderThePrintAndFinishBeforeFrozen)
	{
		Replay replay;
		ASSERT_NO_FATAL_FAILURE(replay.Prepare());
		const auto& lane = replay.Takes[0]->MidiStreamRacks().front();
		const std::array events{MidiEvent::MakeNoteOn(8, 0, 67, 100), MidiEvent{12, 0xb0, 64, 127},
			MidiEvent::MakeNoteOff(192, 0, 67), MidiEvent{220, 0xb0, 64, 0}};
		lane.Stream->ReplaceRecordedEvents(events.data(), events.size(), Period);
		auto& freeze = lane.Chain->Freeze();
		std::string reason;
		auto pass = engine::FreezeOperation::PreparePrivate(*replay.Bus, *lane.Chain, 1u, 65536u, reason);
		ASSERT_TRUE(pass) << reason;
		for (auto i = 0u; i < 3u; ++i) replay.Lap();
		ASSERT_TRUE(freeze.Validate(1u));
		auto position = replay.Position;
		const auto step = [&] {
			RenderStationBlock(replay.Bus, position, Frames);
			position += Frames;
		};
		step();
		ASSERT_EQ(vst::RackFreeze::State::Releasing, pass->Status.load());
		auto& plugin = *replay.Instruments[0];
		plugin.MaxAcceptedPerBlock = 0;
		step();
		EXPECT_FALSE(freeze.Frozen());
		plugin.MaxAcceptedPerBlock = 64;
		step();
		ASSERT_TRUE(freeze.Frozen());
		EXPECT_TRUE(std::ranges::any_of(plugin.BlockEvents, [](const auto& e) { return e.IsNoteOff(); }));
		EXPECT_TRUE(std::ranges::any_of(plugin.BlockEvents, [](const auto& e) { return e.data1 == 64 && !e.data2; }));
		const auto calls = plugin.ProcessCalls;
		step();
		EXPECT_EQ(calls, plugin.ProcessCalls);
	}

	TEST_F(RackFreeze, PrivatePrintsKeepTheLiveKeyboardAndNeverFallBack)
	{
		Replay replay;
		ASSERT_NO_FATAL_FAILURE(replay.Prepare());
		const auto reference = replay.Lap();
		std::string reason;
		const auto shared = replay.Bus->HoldAudioState()->Midi.MidiChain;
		ASSERT_TRUE(shared);
		EXPECT_FALSE(engine::FreezeOperation::PreparePrivate(*replay.Bus, *shared, 1u, 65536u, reason));
		EXPECT_EQ("Shared or live instrument", reason);
		for (auto index : {0u, 1u})
		{
			SCOPED_TRACE(index);
			auto& take = replay.Takes[index];
			const auto chain = index ? take->PreparedVstChain() : take->MidiStreamRacks().front().Chain;
			ASSERT_TRUE(chain);
			const auto pass = engine::FreezeOperation::PreparePrivate(*replay.Bus, *chain, 2u + index, 65536u, reason);
			ASSERT_TRUE(pass) << reason;
			for (auto lap = 0u; lap < 3u; ++lap) EXPECT_EQ(reference, replay.Lap());
			ASSERT_EQ(vst::RackFreeze::State::Checking, pass->Status.load());
			ASSERT_TRUE(chain->Freeze().Validate(pass->Id));
			EXPECT_EQ(reference, replay.Lap());
			ASSERT_TRUE(chain->Freeze().Frozen());
			const auto& plugin = replay.Instruments[index];
			const auto calls = plugin->ProcessCalls;
			const auto events = plugin->Events.size();
			const auto live = replay.Instruments.back()->Events.size();
			EXPECT_EQ(reference, replay.Lap());
			EXPECT_EQ(calls, plugin->ProcessCalls);
			EXPECT_EQ(calls, plugin->BeginCalls);
			EXPECT_EQ(events, plugin->Events.size());
			EXPECT_EQ(live + 2u, replay.Instruments.back()->Events.size());
		}
	}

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
