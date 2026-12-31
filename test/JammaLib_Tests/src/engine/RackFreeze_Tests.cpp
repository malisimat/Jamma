#include "StationMidiInstrumentTestSupport.h"
#include "engine/FreezeOperation.h"
#include "engine/PerformanceGroupController.h"
#include "io/NativeMidiSidecar.h"
#include "../../TestPaths.h"
#include <fstream>

namespace test::freeze
{
	using namespace station_midi;

	class RackFreeze : public ::testing::Test
	{
	protected:
		static void PrintReopened(double speed, bool mixed = false);
		static constexpr unsigned int Period = 256u;
		static constexpr unsigned int Frames = 64u;
		struct Replay
		{
			std::shared_ptr<ChildMidiTestStation> Bus = MakeStation("Replay");
			std::array<std::shared_ptr<ChildMidiTestTake>, 2> Takes{MakeMidiTake("keys"), MakeMidiTake("bass")};
			std::array<std::shared_ptr<StationMidiInstrumentFakePlugin>, 3> Instruments;
			unsigned int Position = 0u;

			void Prepare(bool grouped = false, bool extraStream = false)
			{
				Bus->SetupBuffers(Frames);
				// One live Station instrument and two recorded-only instruments. Use
				// the very same channel so an accidental fallback is audible.
				if (!grouped) Instruments[2] = AddPlugin(Bus, L"shared.dll");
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
					const auto channel = grouped ? i : 0u;
					take->Record({}, Bus->Name(), extraStream && !i ? std::vector<unsigned>{channel, 3u} :
						std::vector<unsigned>{channel}, {"Keys"});
					take->CommitChanges();
					const auto onset = 8u + i * Frames;
					ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0, channel, 60, 100), "Keys", 0u));
					take->Play(0u, Period, 0u);
					ASSERT_EQ(extraStream && !i ? 2u : 1u, take->GetMidiLoops().size());
					const auto stream = take->GetMidiLoops().front();
					const std::array notes{MidiEvent::MakeNoteOn(onset, channel, 60, 100).WithFlags(MidiEvent::ExactTiming),
						MidiEvent::MakeNoteOff(onset + 16u, channel, 60).WithFlags(MidiEvent::ExactTiming)};
					stream->ReplaceRecordedEvents(notes.data(), notes.size(), Period);
					const auto id = take->Id();
					plugin->SetStateId(id);
					if (grouped) { Bus->AddTake(take); continue; }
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
				if (!grouped) return;
				auto rack = std::make_shared<vst::VstChain>();
				std::array<midi::MidiChannelRoute, 16> routes{};
				for (auto i = 0u; i < 2u; ++i)
				{
					rack->AddSlot(Instruments[i], Takes[i]->Id());
					routes[i].PluginIds.push_back(Takes[i]->Id());
				}
				Instruments[2]->RenderRole = vst::RenderRole::Effect;
				Instruments[2]->OutputValue = 2.0f;
				Instruments[2]->RenderMidiImpulses = false;
				rack->AddSlot(Instruments[2]);
				if (extraStream)
				{
					// Child edits republish from the structural owner, not the
					// one-shot test image. Keep the same chain and routes installed.
					Bus->RestoreSavedRack({}, routes, false);
					Bus->RestoreFrozen({}, rack);
					Bus->SetAllowedMidiChannels({1, 2});
				}
				ASSERT_TRUE(Bus->PublishTestRack(rack, routes, 3));
			}

			std::vector<float> Lap(bool live = true)
			{
				std::vector<float> result;
				for (auto i = 0u; i < Period; i += Frames)
				{
					if (live && i == 2u * Frames)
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

	TEST_F(RackFreeze, StreamPrintUsesProjectedArpAttacks)
	{
		using Operation = engine::FreezeOperation;
		Replay replay;
		ASSERT_NO_FATAL_FAILURE(replay.Prepare());
		const auto stream = replay.Takes[0]->GetMidiLoops().front();
		const std::array notes{MidiEvent::MakeNoteOn(0, 0, 60, 100), MidiEvent::MakeNoteOff(240, 0, 60)};
		stream->ReplaceRecordedEvents(notes.data(), notes.size(), Period);
		midi::MidiQuantisationSettings grid;
		grid.GrainSamps = Period;
		ASSERT_TRUE(stream->SetQuantisation(grid));
		midi::ArpLesson lesson;
		lesson.Accept(MidiEvent::MakeNoteOn(0, 0, 60, 77));
		ASSERT_TRUE(stream->SetArp(lesson.Finish()));
		const auto projected = stream->ProjectPlaybackEvents();
		ASSERT_EQ(8u, projected.size());
		const std::array<std::shared_ptr<engine::Station>, 1> stations{replay.Bus};
		Operation op;
		Operation::Scope scope{replay.Bus.get(), replay.Takes[0].get(), nullptr, stream.get()};
		ASSERT_TRUE(op.Start(stations, scope, Operation::Action::Freeze));
		auto revised = lesson.Finish();
		revised.Gate = 50;
		ASSERT_TRUE(stream->SetArp(revised));
		op.Tick(stations);
		EXPECT_FALSE(op.Busy());
		ASSERT_TRUE(op.Start(stations, scope, Operation::Action::Freeze));
		for (unsigned i = 0; i < 20 && op.Busy(); ++i)
		{
			op.Tick(stations);
			replay.Lap(false);
		}
		ASSERT_FALSE(op.Busy()) << op.Status();
		ASSERT_EQ(1u, Operation::Inspect(scope).Frozen);
		EXPECT_FALSE(replay.Takes[0]->PublishArp(stream, lesson.Finish()));
		replay.Instruments[0]->RenderMidiImpulses = false;
		const auto print = replay.Lap(false);
		for (auto event : projected)
			if (event.IsNoteOn()) EXPECT_FLOAT_EQ(0.1f, print.at(event.sampleOffset));
	}

	TEST_F(RackFreeze, ReopenedMidiTakesCanPrintOneStationInstrument)
	{
		for (const double speed : {1.0, 1.177, 0.75}) ASSERT_NO_FATAL_FAILURE(PrintReopened(speed));
	}

	TEST_F(RackFreeze, MixedRecordingRatesUseLongestAudibleTake)
	{
		PrintReopened(1.177, true);
	}

	void RackFreeze::PrintReopened(double speed, bool mixed)
	{
		SCOPED_TRACE(speed);
		using Operation = engine::FreezeOperation;
		struct Fixture
		{
			std::filesystem::path Directory = TestPaths::FixtureDirectory() / utils::GetGuid();
			~Fixture() { std::error_code ec; std::filesystem::remove_all(Directory, ec); }
		} files;
		ASSERT_TRUE(std::filesystem::create_directory(files.Directory));
		auto bus = MakeStation("Reopened");
		auto instrument = AddPlugin(bus, L"instrument.dll");
		instrument->RenderRole = vst::RenderRole::Instrument;
		instrument->RenderMidiImpulses = true;
		instrument->Patch = 30;
		for (const auto length : {Period, 2u * Period})
		{
			io::NativeMidiSidecar::Stream stream;
			stream.LogicalLength = length;
			stream.Events = {{8, 0x90, 60, 100}, {24, 0x80, 60, 0}};
			const auto name = std::to_string(length) + ".jammidi";
			{
				std::ofstream output(files.Directory / name, std::ios::binary);
				ASSERT_TRUE(io::NativeMidiSidecar::ToStream(stream, output));
			}
			io::JamFile::LoopTake saved{};
			saved.RecordingPlaybackRate = mixed ? (length == Period ? 2.0 : 0.75) : 1.0;
			saved.MidiPlayLength = length;
			saved.MidiPlayIndex = 17;
			saved.MidiSourcePosition = length * 3 + 17;
			saved.MidiStreams.push_back({name, 0, "recorded", length, 0});
			LoopTakeParams params;
			params.Id = name;
			params.Size = {100, 100};
			auto take = engine::LoopTake::FromFile(params, saved, files.Directory.wstring());
			ASSERT_TRUE(take);
			(*take)->CommitChanges();
			ASSERT_TRUE((*take)->HasCompletedTimingMaterial());
			bus->AddTake(*take);
		}
		bus->CommitChanges();
		const std::array<std::shared_ptr<engine::Station>, 1> session{bus};
		const Operation::Scope scope{bus.get()};
		Operation op;
		ASSERT_TRUE(op.Start(session, scope, Operation::Action::Freeze));
		bool progress = false;
		std::vector<std::string> notices;
		auto block = 0u;
		for (; block < 48u && op.Busy(); ++block)
		{
			bus->BeginPlaybackRateBlock({speed, speed, 1.0, Frames}, block * Frames, nullptr, false);
			op.Tick(session);
			if (!op.CaptureNotice().empty()) notices.push_back(op.CaptureNotice());
			progress |= op.Fraction(scope) > 0.f && op.Fraction(scope) < 1.f;
			RenderStationBlock(bus, block * Frames, Frames);
		}
		ASSERT_FALSE(op.Busy()) << op.Status();
		ASSERT_TRUE(progress) << op.Status();
		EXPECT_EQ((std::vector<std::string>{"Station rack - capture started", "Station rack - capture complete (frozen)"}), notices);
		op.Tick(session);
		EXPECT_TRUE(op.CaptureNotice().empty());
		const auto rack = Operation::StationChain(*bus);
		ASSERT_TRUE(rack->Freeze().Frozen()) << op.Status();
		const auto pass = rack->Freeze().Current();
		EXPECT_EQ(mixed ? Period : 2u * Period, pass->Audio.Layout.Length);
		EXPECT_EQ(mixed ? 0u : 1u, pass->Audio.Layout.TakeIndex);
		EXPECT_EQ(static_cast<unsigned int>(std::ceil(2.0 * Period / speed)), pass->Copied.load());
		EXPECT_TRUE(std::ranges::any_of(pass->Audio.Samples, [](float value) { return value != 0.f; }));

		// Silence the fake instrument. The recorded part must still reach
		// the output from the print, without sending any more notes.
		instrument->RenderMidiImpulses = false;
		instrument->Events.clear();
		bool audible = false;
		for (auto frames = 0u; frames < pass->Copied.load(); frames += Frames, ++block)
		{
			bus->BeginPlaybackRateBlock({speed, speed, 1.0, Frames}, block * Frames, nullptr, false);
			const auto output = RenderStationAudioBlock(bus, block * Frames, Frames);
			audible |= std::ranges::any_of(output, [](float value) { return value > 0.01f; });
		}
		EXPECT_TRUE(audible);
		EXPECT_TRUE(std::ranges::none_of(instrument->Events, [](const auto& event) { return event.IsNoteOn(); }));
	}

	TEST_F(RackFreeze, FractionalLapKeepsDeviceSamplesAndWrapsOnTheSourceClock)
	{
		using Freeze = vst::RackFreeze;
		Freeze freeze;
		Freeze::Format layout{8u, 1u, 0u};
		layout.Step = 1.5;
		layout.Rate = 200u; // One-frame fade for exact sample comparisons.
		auto pass = freeze.Prepare(layout, 1u, 4096u);
		ASSERT_TRUE(pass);
		const audio::PlaybackRateBlock rate{1.5, 1.5};
		float samples[18]{};
		float* channels[]{samples};
		for (auto i = 0u; i < 18u; ++i) samples[i] = static_cast<float>(i % 6u);
		freeze.Observe(layout, 0.0, true, true, channels, 18u, &rate);
		ASSERT_TRUE(freeze.Validate(1u));
		EXPECT_EQ(1.0, pass->Audio.Origin);
		EXPECT_EQ(6u, pass->Copied.load());
		freeze.Observe(layout, 3.0, true, true, channels, 1u, &rate);
		ASSERT_TRUE(freeze.Frozen());
		EXPECT_NEAR(4.0 / 3.0, samples[0], 1e-6);
		ASSERT_TRUE(freeze.Read(channels, 17u, 1.0, rate));
		for (auto i = 0u; i < 6u; ++i) EXPECT_FLOAT_EQ(static_cast<float>(i), samples[i]);
		EXPECT_NEAR(2.0 / 3.0, samples[6], 1e-6);
		EXPECT_NEAR(0.0, samples[16], 1e-6);
		freeze.Discard();
		pass = freeze.Prepare(layout, 2u, 4096u);
		ASSERT_TRUE(pass);
		freeze.Observe(layout, 0.0, true, true, channels, 7u, &rate);
		ASSERT_EQ(Freeze::State::Capturing, freeze.AudioState());
		freeze.Observe(layout, 2.5, true, true, channels, 1u);
		EXPECT_EQ(Freeze::State::Changed, freeze.AudioState());
	}

	TEST_F(RackFreeze, AuditionFadesPrivateOutputWithoutInterruptingItsInstrument)
	{
		Replay replay;
		ASSERT_NO_FATAL_FAILURE(replay.Prepare());
		const auto stream = replay.Takes[0]->GetMidiLoops().front();
		const auto& plugin = replay.Instruments[0];
		plugin->ReplaceOutput = true;
		plugin->OutputValue = 0.25f;
		plugin->RenderMidiImpulses = false;
		const auto reference = replay.Lap(false);
		ASSERT_GT(reference[Frames - 1u], 0.f);
		plugin->ProcessedEvents.clear();
		stream->AuditionExcludedAudio = true;
		auto faded = replay.Lap(false);
		EXPECT_GT(faded.front(), 0.f);
		EXPECT_FLOAT_EQ(0.f, faded[Frames - 1u]);
		EXPECT_FLOAT_EQ(0.2f, faded[Frames + 8u]);
		ASSERT_EQ(2u, plugin->ProcessedEvents.size());
		EXPECT_TRUE(plugin->ProcessedEvents.front().IsNoteOn());
		EXPECT_TRUE(plugin->ProcessedEvents.back().IsNoteOff());
		stream->AuditionExcludedAudio = false;
		const auto restored = replay.Lap(false);
		EXPECT_FLOAT_EQ(reference[Frames - 1u], restored[Frames - 1u]);
	}

	TEST_F(RackFreeze, TargetsOneStreamAndLeavesSharedSynthPlaying)
	{
		using Operation = engine::FreezeOperation;
		Replay replay;
		ASSERT_NO_FATAL_FAILURE(replay.Prepare());
		const std::array<std::shared_ptr<engine::Station>, 1> stations{replay.Bus};
		Operation op;
		Operation::Scope scope{replay.Bus.get(), replay.Takes[0].get(), nullptr, replay.Takes[0]->GetMidiLoops().front().get()};
		Replay serial;
		ASSERT_NO_FATAL_FAILURE(serial.Prepare());
		const auto reference = serial.Lap();
		for (auto i = 0u; i < 3u; ++i) EXPECT_FLOAT_EQ(reference[8u + i * Frames], 0.1f * (1u << i));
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
		auto retained = replay.Takes[0]->MidiStreamRacks().front().Chain->Freeze().Current();
		op.Cancel();
		EXPECT_EQ(0u, Operation::Available(stations, 64u));
		retained.reset();
		EXPECT_EQ(Operation::SessionBytes, Operation::Available(stations));
		op.Tick(stations);
		EXPECT_EQ(0u, Operation::Inspect(scope).Frozen);
		ASSERT_TRUE(op.Start(stations, scope, Operation::Action::Freeze));
		run();
		EXPECT_EQ(1u, Operation::Inspect(scope).Frozen) << op.Status();
		EXPECT_EQ(0u, Operation::Inspect({replay.Bus.get()}).Frozen);
		const auto calls = replay.Instruments[0]->ProcessCalls;
		const auto live = replay.Instruments[2]->Events.size();
		EXPECT_EQ(reference, replay.Lap());
		EXPECT_EQ(calls, replay.Instruments[0]->ProcessCalls);
		EXPECT_EQ(live + 2u, replay.Instruments[2]->Events.size());
		ASSERT_TRUE(op.Start(stations, scope, Operation::Action::Unfreeze));
		op.Tick(stations);
		EXPECT_EQ(vst::RackFreeze::State::RestoreRequested, replay.Takes[0]->MidiStreamRacks().front().Chain->Freeze().AudioState());
		EXPECT_TRUE(replay.Takes[0]->MidiStreamRacks().front().Chain->Freeze().Frozen());
		run();
		EXPECT_EQ(0u, Operation::Inspect(scope).Frozen);
		EXPECT_EQ(Operation::SessionBytes, Operation::Available(stations));
	}

	TEST_F(RackFreeze, RemovingContributingStreamWakesStationPrint)
	{
		Replay replay;
		ASSERT_NO_FATAL_FAILURE(replay.Prepare(true, true));
		const auto& take = replay.Takes[0];
		// The extra stream has no note route. Its automation alone contributes.
		const auto stream = take->GetMidiLoops().back();
		auto& effect = replay.Instruments[2];
		ASSERT_TRUE(stream->WireEditorAutomationLane(0, effect.get(), 0, "effect"));
		stream->GetLane(0).ResolveTarget(effect);
		replay.Lap();
		auto rack = engine::FreezeOperation::StationChain(*replay.Bus);
		std::string reason;
		ASSERT_TRUE(engine::FreezeOperation::PrepareEffects(*replay.Bus, *rack, 1, 65536, reason)) << reason;
		for (unsigned i = 0; i < 3; ++i) replay.Lap(false);
		ASSERT_TRUE(rack->Freeze().Validate(1));
		replay.Lap(false);
		replay.Lap(false);
		ASSERT_TRUE(rack->Freeze().Frozen());
		auto peer = MakeStation("peer");
		engine::PerformanceGroupController controller;
		std::array targets{engine::GroupTargetId{engine::GroupTargetKind::Station, peer->Id()},
			engine::GroupTargetId{engine::GroupTargetKind::Station, replay.Bus->Id()}};
		std::shared_ptr<const engine::GroupMuteApplication> pending;
		unsigned publications = 0;
		auto publish = [&](auto image) { pending = image; ++publications; };
		ASSERT_TRUE(controller.SetTargetsMuted(targets, true, {peer, replay.Bus}, publish));
		ASSERT_EQ(1u, publications);
		pending->ApplyAudio();
		EXPECT_TRUE(replay.Bus->RetainedMuted());
		EXPECT_FALSE(replay.Takes[0]->GetTweakState() & base::Tweakable::TWEAKSTATE_MUTED);
		ASSERT_TRUE(controller.SetTargetsMuted(targets, false, {peer, replay.Bus}, publish));
		pending->ApplyAudio();
		EXPECT_FALSE(replay.Bus->RetainedMuted());
		// Before adoption, a mixed peer unmute must not overwrite a pending
		// child flag on a frozen Station whose gate is already open.
		ASSERT_TRUE(controller.SetTargetMuted(targets.front(), true, {peer, replay.Bus}, publish));
		ASSERT_TRUE(controller.SetTargetMuted({engine::GroupTargetKind::Take, replay.Bus->Id(), replay.Takes[1]->Id()},
			true, {peer, replay.Bus}, publish));
		ASSERT_TRUE(controller.SetTargetsMuted(targets, false, {peer, replay.Bus}, publish));
		ASSERT_EQ(2u, pending->Takes.size());
		EXPECT_TRUE(pending->Takes[1].Muted);
		EXPECT_FALSE(controller.DesiredMuted(targets.front(), {peer, replay.Bus}));
		EXPECT_TRUE(rack->Freeze().Frozen());
		const auto before = effect->EditRevision();
		auto edit = take->PrepareChildRemoval({}, {stream});
		ASSERT_TRUE(edit);
		EXPECT_EQ(before, effect->EditRevision());
		ASSERT_TRUE(replay.Bus->RemoveChildren(take, *edit));
		EXPECT_GT(effect->EditRevision(), before);
		replay.Lap(false);
		EXPECT_FALSE(rack->Freeze().Frozen());
	}

	TEST_F(RackFreeze, GroupedInstrumentsMixLiveNotesWithOneCompensatedPrint)
	{
		Replay replay;
		ASSERT_NO_FATAL_FAILURE(replay.Prepare(true));
		const auto reference = replay.Lap();
		EXPECT_FLOAT_EQ(0.2f, reference[8]);
		EXPECT_FLOAT_EQ(0.4f, reference[Frames + 8]);
		EXPECT_FLOAT_EQ(0.2f, reference[Frames * 2 + 8]);
		auto rack = engine::FreezeOperation::StationChain(*replay.Bus);
		std::string reason;
		auto pass = engine::FreezeOperation::PrepareEffects(*replay.Bus, *rack, 1, 65536, reason);
		ASSERT_TRUE(pass) << reason;
		for (auto i = 0u; i < 3u; ++i) replay.Lap(false);
		ASSERT_TRUE(rack->Freeze().Validate(1));
		replay.Lap(false);
		replay.Lap(false);
		ASSERT_TRUE(rack->Freeze().Frozen());
		const auto calls = replay.Instruments[2]->ProcessCalls;
		const auto events = replay.Instruments[0]->Events.size();
		EXPECT_EQ(reference, replay.Lap());
		EXPECT_EQ(events + 2, replay.Instruments[0]->Events.size());
		EXPECT_EQ(calls + Period / Frames, replay.Instruments[2]->ProcessCalls);
		auto& plugin = *replay.Instruments[0];
		plugin.ObserveParameter(7777, 0.25f, false);
		plugin.ObserveParameter(7777 + 1024, 0.5f, false);
		plugin.ObserveParameter(7777, 0.25f, true);
		replay.Lap(false);
		EXPECT_TRUE(rack->Freeze().Frozen());
		plugin.ObserveParameter(7777, 0.5f, true);
		replay.Lap(false);
		EXPECT_FALSE(rack->Freeze().Frozen());
	}

	TEST_F(RackFreeze, BusPrintRetriesAfterTemporaryAuditionExclusion)
	{
		using Operation = engine::FreezeOperation;
		Replay replay;
		ASSERT_NO_FATAL_FAILURE(replay.Prepare(true));
		const std::array<std::shared_ptr<engine::Station>, 1> stations{replay.Bus};
		const Operation::Scope scope{replay.Bus.get()};
		auto& freeze = Operation::StationChain(*replay.Bus)->Freeze();
		const auto stream = replay.Takes.front()->GetMidiLoops().front();
		Operation op;
		ASSERT_TRUE(op.Start(stations, scope, Operation::Action::Freeze));
		stream->AuditionExcludedAudio = true;
		for (unsigned i = 0; i < 12; ++i)
		{
			replay.Lap(false);
			op.Tick(stations);
			EXPECT_FALSE(freeze.Frozen());
		}
		ASSERT_TRUE(op.Busy()) << op.Status();
		stream->AuditionExcludedAudio = false;
		for (unsigned i = 0; i < 900 && op.Busy(); ++i)
		{
			replay.Lap(false);
			op.Tick(stations);
		}
		ASSERT_TRUE(freeze.Frozen()) << op.Status();
		stream->AuditionExcludedAudio = true;
		replay.Lap(false);
		EXPECT_TRUE(freeze.Frozen());
	}

	TEST_F(RackFreeze, LiveInputAtAdoptionRetriesAndCanBeCancelled)
	{
		using Operation = engine::FreezeOperation;
		Replay replay;
		ASSERT_NO_FATAL_FAILURE(replay.Prepare(true));
		const std::array<std::shared_ptr<engine::Station>, 1> stations{replay.Bus};
		const Operation::Scope scope{replay.Bus.get()};
		auto& freeze = Operation::StationChain(*replay.Bus)->Freeze();
		Operation op;
		ASSERT_TRUE(op.Start(stations, scope, Operation::Action::Freeze));
		for (auto retry = 0; retry < 3; ++retry)
		{
			for (auto i = 0u; i < 900 && freeze.AudioState() != vst::RackFreeze::State::Switching; ++i)
			{
				replay.Lap(false);
				op.Tick(stations);
			}
			ASSERT_EQ(vst::RackFreeze::State::Switching, freeze.AudioState()) << op.Status();
			ASSERT_TRUE(replay.Bus->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(replay.Position, 0, 72, 90)));
			ASSERT_TRUE(replay.Bus->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOff(replay.Position + 16u, 0, 72)));
			EXPECT_FLOAT_EQ(0.2f, replay.Lap(false)[0]);
			op.Tick(stations);
			EXPECT_TRUE(op.Busy());
			EXPECT_EQ(0.0f, op.Fraction(scope));
			EXPECT_FALSE(freeze.Active());
		}
		for (auto i = 0; i < 900 && op.Busy(); ++i)
		{
			replay.Lap(false);
			op.Tick(stations);
		}
		EXPECT_FALSE(op.Busy());
		ASSERT_TRUE(freeze.Frozen()) << op.Status();
		ASSERT_TRUE(op.Start(stations, scope, Operation::Action::Unfreeze));
		op.Tick(stations);
		replay.Lap(false);
		op.Tick(stations);
		ASSERT_TRUE(op.Start(stations, scope, Operation::Action::Freeze));
		op.Cancel(scope);
		EXPECT_FALSE(op.Busy());
	}

	TEST_F(RackFreeze, LiveNoteDuringEntryReversesTheRampBeforeRetry)
	{
		Replay replay;
		ASSERT_NO_FATAL_FAILURE(replay.Prepare(true));
		auto rack = engine::FreezeOperation::StationChain(*replay.Bus);
		std::string reason;
		auto pass = engine::FreezeOperation::PrepareEffects(*replay.Bus, *rack, 1, 65536, reason);
		ASSERT_TRUE(pass) << reason;
		for (auto i = 0u; i < 3u; ++i) replay.Lap(false);
		ASSERT_TRUE(rack->Freeze().Validate(1));
		RenderStationBlock(replay.Bus, replay.Position, Frames);
		replay.Position += Frames;
		ASSERT_EQ(vst::RackFreeze::State::FadingIn, pass->Status.load());
		ASSERT_TRUE(replay.Bus->TryEnqueueImmediateLiveMidi(MidiEvent::MakeNoteOn(replay.Position + 12u, 0, 72, 90)));
		EXPECT_GT(RenderStationAudioBlock(replay.Bus, replay.Position, Frames)[12], 0.f);
		EXPECT_EQ(vst::RackFreeze::State::Interrupted, pass->Status.load());
		EXPECT_EQ(0u, pass->FadePosition);
	}

	TEST_F(RackFreeze, FullRackSurvivesLanePublicationAndUsesParallelLatencies)
	{
		Replay replay;
		ASSERT_NO_FATAL_FAILURE(replay.Prepare());
		auto rack = std::make_shared<vst::VstChain>();
		for (const auto latency : {3, 7, 11})
		{
			auto plugin = std::make_shared<StationMidiInstrumentFakePlugin>();
			ASSERT_TRUE(plugin->Load(L"", 44100.f, Frames, 2u));
			plugin->RenderRole = vst::RenderRole::Effect;
			plugin->LatencySamps = latency;
			rack->AddSlot(plugin, latency == 11 ? "" : std::to_string(latency));
		}
		ASSERT_TRUE(replay.Bus->PublishTestRack(rack, {}, 0));
		EXPECT_EQ(rack, engine::FreezeOperation::StationChain(*replay.Bus));
		std::string reason;
		auto pass = engine::FreezeOperation::PrepareEffects(*replay.Bus, *rack, 1, 65536, reason);
		ASSERT_TRUE(pass) << reason;
		EXPECT_EQ(11, pass->Audio.Layout.Latency);
		EXPECT_EQ((std::vector<int>{14, 18, 11}), pass->Audio.SuffixLatency);
		ASSERT_TRUE(replay.Bus->PublishTestRack(rack, {}, 0));
		EXPECT_EQ(pass, engine::FreezeOperation::StationChain(*replay.Bus)->Freeze().Current());
	}

	TEST_F(RackFreeze, RemovingAudioCannotSilenceAWiderSurvivingPrintOrStrandATakeEffect)
	{
		Replay replay;
		ASSERT_NO_FATAL_FAILURE(replay.Prepare());
		replay.Bus->SetNumBusChannels(8u);
		for (const auto& take : replay.Takes)
		{
			take->AddLoop(0, replay.Bus->Id());
			take->AddLoop(1, replay.Bus->Id());
		}
		replay.Bus->CommitChanges();
		const auto& streamTake = replay.Takes[0];
		const auto& takeRack = replay.Takes[1];
		ASSERT_TRUE(streamTake->RestoreAudioRoutes({{2}, {1}}));
		EXPECT_FALSE(takeRack->PrepareChildRemoval({takeRack->GetLoops().back()}, {}));
		EXPECT_FALSE(streamTake->PrepareChildRemoval({streamTake->GetLoops().front()}, {}));
		const auto reference = replay.Lap(false);
		ASSERT_GT(reference[8], 0.f);
		const auto& chain = streamTake->MidiStreamRacks().front().Chain;
		std::string reason;
		ASSERT_TRUE(engine::FreezeOperation::PreparePrivate(*replay.Bus, *chain, 1, 65536u, reason)) << reason;
		for (unsigned i = 0; i < 3; ++i) replay.Lap(false);
		ASSERT_TRUE(chain->Freeze().Validate(1));
		replay.Lap(false);
		replay.Lap(false);
		ASSERT_TRUE(chain->Freeze().Frozen());
		EXPECT_FALSE(streamTake->PrepareChildRemoval({streamTake->GetLoops().front()}, {}));
		EXPECT_FALSE(streamTake->PrepareChildRemoval(streamTake->GetLoops(), {}));
		EXPECT_EQ((audio::StereoRows{{2}, {1}}), streamTake->SnapshotAudioRoutesForExport());
		EXPECT_EQ(reference, replay.Lap(false));
	}

	TEST_F(RackFreeze, WakeIgnoresHeadroomAndPreservesPrintOnFailedProcessing)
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
			ASSERT_EQ(reference, replay.Lap());
			ASSERT_TRUE(freeze.Restore());
			freeze.Boundary(false, false);
			EXPECT_EQ(Freeze::State::FadingOut, pass->Status.load());
			replay.Instruments[0]->SkipNextProcess = true;
			EXPECT_EQ(reference, replay.Lap());
			EXPECT_EQ(Freeze::Failure::Processing, pass->RestoreFailure.load());
			ASSERT_TRUE(freeze.Restore());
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
			MidiEvent::MakeNoteOff(4, 0, 67), MidiEvent{6, 0xb0, 64, 0}};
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
		for (auto i = 0; i < 4; ++i) step();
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
}
