#include "gtest/gtest.h"
#include "../vst/InertVstPlugin.h"
#include "../engine/StationMidiInstrumentTestSupport.h"
#include "../midi/MidiTestSinks.h"
#include "engine/PerformanceGroupService.h"
#include "../../TestPaths.h"

#include <filesystem>
#include <fstream>
#include <mutex>
#include <limits>
#include <optional>
#include <sstream>

#include "base/AudioSink.h"
#include "engine/Loop.h"
#include "engine/LoopTake.h"
#include "engine/Quantiser.h"
#include "engine/Station.h"
#include "engine/Trigger.h"
#include "io/IoSessionExporter.h"
#include "io/FreezeFile.h"
#include "engine/FreezeOperation.h"
#include "io/IoSessionLoader.h"
#include "io/JamFile.h"
#include "io/NativeMidiSidecar.h"
#include "io/WavReadWriter.h"
#include "utils/PathUtils.h"
#include "vst/RackMove.h"

using base::AudioWriteRequest;
using base::Audible;
using engine::Loop;
using engine::LoopParams;
using engine::LoopTake;
using engine::LoopTakeParams;
using engine::Quantiser;
using engine::Station;
using engine::StationParams;
using engine::Trigger;
using engine::TriggerParams;
using midi::MidiEvent;

class IoSessionExporterTest
{
public:
	static std::shared_ptr<Station> MakeStation(const std::string& name)
	{
		StationParams params;
		params.Name = name;
		params.Size = { 200u, 200u };
		audio::MergeMixBehaviourParams merge;
		auto station = std::make_shared<Station>(params, Station::GetMixerParams(params.Size, merge));
		station->SetupBuffers(64u);
		station->SetNumDacChannels(2u);
		return station;
	}

	static std::shared_ptr<LoopTake> MakeTake(const std::string& id)
	{
		LoopTakeParams params;
		params.Id = id;
		params.Size = { 100u, 100u };
		audio::MergeMixBehaviourParams merge;
		return std::make_shared<LoopTake>(params, LoopTake::GetMixerParams(params.Size, merge));
	}

	static std::shared_ptr<Loop> MakeAudioLoop(unsigned long length,
		unsigned int channel,
		unsigned long bodyPlayIndex,
		float amplitudeScale = 1.0f)
	{
		LoopParams params;
		params.Id = "audio-" + std::to_string(channel) + "-" + std::to_string(length);
		params.Channel = channel;
		params.Size = { 80u, 80u };
		audio::WireMixBehaviourParams wire;
		wire.Channels = { channel };
		auto loop = std::make_shared<Loop>(params, Loop::GetMixerParams(params.Size, wire));
		RecordAudio(*loop, length, amplitudeScale);
		loop->SetBodyPlayIndex(bodyPlayIndex);
		return loop;
	}

	static void RecordAudio(Loop& loop, unsigned long length, float amplitudeScale, float tailDelta = 0.0f)
	{
		loop.Reset();
		loop.Record();
		std::vector<float> samples(constants::MaxLoopFadeSamps + length, 0.0f);
		for (unsigned long sample = 0ul; sample < length; ++sample)
			samples[constants::MaxLoopFadeSamps + sample] = static_cast<float>(sample + 1ul) * amplitudeScale;
		samples.back() += tailDelta;
		AudioWriteRequest request;
		request.samples = samples.data();
		request.numSamps = static_cast<unsigned int>(samples.size());
		request.stride = 1u;
		request.fadeCurrent = 0.0f;
		request.fadeNew = 1.0f;
		request.source = Audible::AUDIOSOURCE_ADC;
		loop.OnBlockWrite(request, 0);
		loop.EndWrite(static_cast<unsigned int>(samples.size()), true);
		loop.Play(constants::MaxLoopFadeSamps, length, false);
	}

	static std::optional<io::JamFile> ReadManifest(const std::filesystem::path& path)
	{
		std::ifstream file(path);
		std::stringstream bytes;
		bytes << file.rdbuf();
		return io::JamFile::FromStream(std::move(bytes));
	}

	static std::filesystem::path MakeDirectory()
	{
		static unsigned int serial = 0u;
		const auto dir = TestPaths::FixtureDirectory() /
			("jamma-export-roundtrip-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(++serial));
		std::filesystem::create_directory(dir);
		return dir;
	}

	static std::optional<io::JamFile> ExportManifest(
		const std::vector<std::shared_ptr<Station>>& stations,
		const std::shared_ptr<const engine::RigSnapshot>& rigSnapshot = {},
		const engine::PerformanceGroups* groups = nullptr)
	{
		Quantiser quantiser;
		quantiser.SetClock(std::make_shared<utils::Timer>());
		audio::AudioStreamParams stream{};
		io::UserConfig user{};
		std::mutex sceneMutex;
		const auto dir = MakeDirectory();
		const bool exported = io::IoSessionExporter::ExportSessionToDirectory(stations, rigSnapshot, quantiser,
			io::JamFile::GlobalMidiQuantState::Off, 0.0, user, stream, nullptr,
			sceneMutex, nullptr, dir.wstring(), groups);
		std::optional<io::JamFile> jam;
		if (exported)
		{
			std::ifstream manifest(dir / "session.jam");
			if (manifest)
			{
				std::stringstream contents;
				contents << manifest.rdbuf();
				jam = io::JamFile::FromStream(std::move(contents));
			}
		}
		std::filesystem::remove_all(dir);
		return jam;
	}

	static std::shared_ptr<const engine::RigSnapshot> Snapshot(
		std::initializer_list<std::pair<std::string, std::shared_ptr<Trigger>>> triggers)
	{
		auto snapshot = std::make_shared<engine::RigSnapshot>();
		for (const auto& [id, trigger] : triggers)
		{
			engine::RigSnapshotTrigger runtime;
			runtime.Id = id;
			runtime.Instance = trigger;
			snapshot->Triggers.push_back(std::move(runtime));
		}
		return snapshot;
	}
};

TEST(IoSessionExporter, PersistsDistinctHistoryForEveryTrigger)
{
	auto station = IoSessionExporterTest::MakeStation("shared");
	auto first = std::make_shared<Trigger>(TriggerParams{});
	first->RestoreTakes({
		{ engine::TriggerTake::SOURCE_ADC, "source-a", "target-a" },
		{ engine::TriggerTake::SOURCE_ADC, "source-b", "target-b" }
	});
	auto second = std::make_shared<Trigger>(TriggerParams{});
	second->RestoreTakes({ { engine::TriggerTake::SOURCE_ADC, "other-source", "other-target" } });
	const auto jam = IoSessionExporterTest::ExportManifest({ station },
		IoSessionExporterTest::Snapshot({ { "first-id", first }, { "second-id", second } }));
	ASSERT_TRUE(jam.has_value());
	ASSERT_EQ(1u, jam->Stations.size());
	ASSERT_EQ(2u, jam->TriggerHistories.size());
	EXPECT_EQ("first-id", jam->TriggerHistories[0].TriggerId);
	ASSERT_EQ(2u, jam->TriggerHistories[0].Takes.size());
	EXPECT_EQ("source-a", jam->TriggerHistories[0].Takes[0].SourceTakeId);
	EXPECT_EQ("target-a", jam->TriggerHistories[0].Takes[0].TargetTakeId);
	EXPECT_EQ("source-b", jam->TriggerHistories[0].Takes[1].SourceTakeId);
	EXPECT_EQ("target-b", jam->TriggerHistories[0].Takes[1].TargetTakeId);
	EXPECT_EQ("second-id", jam->TriggerHistories[1].TriggerId);
	ASSERT_EQ(1u, jam->TriggerHistories[1].Takes.size());
	EXPECT_EQ("other-target", jam->TriggerHistories[1].Takes[0].TargetTakeId);
}

TEST(IoSessionExporter, PersistsHistoryForAnUnboundTrigger)
{
	auto firstStation = IoSessionExporterTest::MakeStation("first");
	auto secondStation = IoSessionExporterTest::MakeStation("second");
	auto trigger = std::make_shared<Trigger>(TriggerParams{});
	trigger->RestoreTakes({ { engine::TriggerTake::SOURCE_ADC, "source", "target" } });
	const auto jam = IoSessionExporterTest::ExportManifest({ firstStation, secondStation },
		IoSessionExporterTest::Snapshot({ { "trigger-id", trigger } }));
	ASSERT_TRUE(jam.has_value());
	ASSERT_EQ(1u, jam->TriggerHistories.size());
	EXPECT_EQ("trigger-id", jam->TriggerHistories[0].TriggerId);
	EXPECT_EQ("source", jam->TriggerHistories[0].Takes[0].SourceTakeId);
	EXPECT_EQ("target", jam->TriggerHistories[0].Takes[0].TargetTakeId);
}

TEST(IoSessionExporter, ExplicitDirectoryRoundTripsLocalManifestAndSidecars)
{
	auto firstStation = IoSessionExporterTest::MakeStation("first");
	auto firstTrigger = std::make_shared<Trigger>(TriggerParams{});
	firstTrigger->RestoreTakes({ { engine::TriggerTake::SOURCE_ADC, "prior-take", "saved-take" } });
	auto secondTrigger = std::make_shared<Trigger>(TriggerParams{});
	secondTrigger->RestoreTakes({ { engine::TriggerTake::SOURCE_ADC, "other-source", "other-take" } });
	firstStation->SetAllowedMidiChannels({ 1, 3, 16 });
	auto firstTake = IoSessionExporterTest::MakeTake("first-take");
	firstTake->SetMidiQuantisation({ true, midi::MidiQuantisationFraction::Eighth, 0u, 7 });
	LoopTake::MidiExportState midiState;
	midiState.PlayIndex = 23u;
	midiState.LoopLengthSamps = 97u;
	midiState.Quantisation = firstTake->MidiQuantisation();
	midiState.QuantisationTransportStartSamps = 777u;
	LoopTake::MidiStreamExport midiStream;
	midiStream.Channel = 0u;
	midiStream.Device = "keyboard";
	midiStream.Loop.LoopLengthSamps = 97u;
	midiStream.Loop.EventCount = 3u;
	midiStream.Loop.Events[0] = MidiEvent::MakeNoteOn(40u, 0u, 60u, 91u);
	midiStream.Loop.Events[1] = MidiEvent::MakeNoteOn(40u, 0u, 64u, 92u);
	midiStream.Loop.Events[2] = MidiEvent::MakeNoteOff(50u, 0u, 60u);
	midiState.Streams.push_back(std::move(midiStream));
	ASSERT_TRUE(firstTake->RestoreMidiFromExport(midiState));
	firstTake->AddLoop(IoSessionExporterTest::MakeAudioLoop(43u, 0u, 13u));
	firstTake->CommitChanges();
	firstStation->AddTake(firstTake);
	firstStation->CommitChanges();
	ASSERT_TRUE(firstTake->RestoreMixerLevels(0.62, { 0.72 }));
	ASSERT_TRUE(firstStation->RestoreMixerLevels(0.42, { 0.52, 0.82 }));

	auto secondStation = IoSessionExporterTest::MakeStation("second");
	auto secondTake = IoSessionExporterTest::MakeTake("second-take");
	secondTake->SetMidiQuantisation({ false, midi::MidiQuantisationFraction::Quarter, 0u, -9 });
	secondTake->AddLoop(IoSessionExporterTest::MakeAudioLoop(61u, 1u, 37u));
	secondTake->CommitChanges();
	secondStation->AddTake(secondTake);
	secondStation->CommitChanges();

	auto timer = std::make_shared<utils::Timer>();
	Quantiser quantiser;
	quantiser.SetClock(timer);
	constexpr unsigned int localGrainSamps = 16u;
	timer->SetQuantisation(localGrainSamps, utils::Timer::QUANTISE_MULTIPLE);
	timer->SetSeedSourceLength(128u);
	ASSERT_TRUE(timer->InitialiseAbsoluteSamplePos((9ull * 128ull) + 17ull));
	quantiser.SetMidiGrain(localGrainSamps, "test first-loop seed", { firstStation, secondStation });
	EXPECT_EQ(localGrainSamps, timer->QuantiseSamps());
	EXPECT_EQ(localGrainSamps, quantiser.EffectiveSamps());

	audio::AudioStreamParams stream{};
	stream.SampleRate = 48000u;
	io::UserConfig user{};
	std::mutex sceneMutex;
	const auto dir = IoSessionExporterTest::MakeDirectory();
	ASSERT_TRUE(io::IoSessionExporter::ExportSessionToDirectory({ firstStation, secondStation },
		IoSessionExporterTest::Snapshot({ { "first-id", firstTrigger }, { "second-id", secondTrigger } }),
		quantiser,
		io::JamFile::GlobalMidiQuantState::All,
		0.25,
		user,
		stream,
		nullptr,
		sceneMutex,
		nullptr,
		dir.wstring()));

	std::ifstream manifest(dir / "session.jam");
	ASSERT_TRUE(manifest);
	std::stringstream manifestContents;
	manifestContents << manifest.rdbuf();
	auto jam = io::JamFile::FromStream(std::move(manifestContents));
	ASSERT_TRUE(jam.has_value());
	EXPECT_EQ((9ull * 128ull) + 17ull, jam->AbsoluteSamplePos);
	EXPECT_EQ(128ul, jam->MasterLengthSamps);
	EXPECT_EQ(localGrainSamps, jam->QuantiseSamps);
	EXPECT_EQ(utils::Timer::QUANTISE_MULTIPLE, jam->Quantisation);
	EXPECT_EQ(2u, jam->Stations.size());
	EXPECT_DOUBLE_EQ(0.42, jam->Stations[0].MasterLevel);
	ASSERT_GE(jam->Stations[0].BusLevels.size(), 2u);
	EXPECT_DOUBLE_EQ(0.52, jam->Stations[0].BusLevels[0]);
	EXPECT_DOUBLE_EQ(0.82, jam->Stations[0].BusLevels[1]);
	ASSERT_EQ(1u, jam->Stations[0].LoopTakes.size());
	EXPECT_EQ(std::vector<int>({ 1, 3, 16 }), jam->Stations[0].AllowedMidiChannels);
	ASSERT_EQ(2u, jam->TriggerHistories.size());
	EXPECT_EQ("prior-take", jam->TriggerHistories[0].Takes[0].SourceTakeId);
	EXPECT_EQ("saved-take", jam->TriggerHistories[0].Takes[0].TargetTakeId);
	const auto& savedTake = jam->Stations[0].LoopTakes[0];
	EXPECT_DOUBLE_EQ(0.62, savedTake.MasterLevel);
	EXPECT_EQ((std::vector<double>{ 0.72 }), savedTake.BusLevels);
	EXPECT_TRUE(savedTake.MidiQuantEnabled);
	EXPECT_EQ(97ul, savedTake.MidiPlayLength);
	EXPECT_EQ(23ul, savedTake.MidiPlayIndex);
	EXPECT_EQ(777ull, savedTake.MidiQuantTransportStart);
	ASSERT_EQ(1u, savedTake.Loops.size());
	EXPECT_EQ(43ul, savedTake.Loops[0].Length);
	EXPECT_EQ(13ul, savedTake.Loops[0].BodyPlayIndex);
	ASSERT_EQ(1u, savedTake.MidiStreams.size());

	std::ifstream midiFile(dir / savedTake.MidiStreams[0].SidecarPath, std::ios::binary);
	ASSERT_TRUE(midiFile);
	std::string sidecarError;
	auto midi = io::NativeMidiSidecar::FromStream(midiFile, &sidecarError);
	ASSERT_TRUE(midi.has_value()) << sidecarError;
	ASSERT_EQ(97u, midi->LogicalLength);
	ASSERT_EQ(3u, midi->Events.size());
	EXPECT_EQ(40u, midi->Events[0].SampleOffset);
	EXPECT_EQ(60u, midi->Events[0].Data1);
	EXPECT_EQ(40u, midi->Events[1].SampleOffset);
	EXPECT_EQ(64u, midi->Events[1].Data1);
	EXPECT_EQ(50u, midi->Events[2].SampleOffset);
	EXPECT_EQ(60u, midi->Events[2].Data1);

	LoopTakeParams restoredParams;
	restoredParams.Id = savedTake.Name;
	restoredParams.Size = { 80u, 80u };
	auto restoredTake = LoopTake::FromFile(restoredParams, savedTake, dir.wstring());
	ASSERT_TRUE(restoredTake.has_value());
	restoredTake.value()->CommitChanges();
	EXPECT_DOUBLE_EQ(0.62, restoredTake.value()->MasterLevelForExport());
	EXPECT_EQ((std::vector<double>{ 0.72 }), restoredTake.value()->BusLevelsForExport());
	EXPECT_EQ(23ul, restoredTake.value()->MidiPlayIndex());
	EXPECT_EQ(97ul, restoredTake.value()->MidiLoopLengthSamps());
	ASSERT_EQ(1u, restoredTake.value()->GetLoops().size());
	EXPECT_EQ(13ul, restoredTake.value()->GetLoops()[0]->BodyPlayIndex());
	ASSERT_EQ(1u, restoredTake.value()->GetMidiLoops().size());
	MidiEvent restoredEvent{};
	ASSERT_TRUE(restoredTake.value()->GetMidiLoops()[0]->TryGetEvent(0u, restoredEvent));
	EXPECT_EQ(40u, restoredEvent.sampleOffset);
	EXPECT_EQ(60u, restoredEvent.data1);
	ASSERT_TRUE(restoredTake.value()->GetMidiLoops()[0]->TryGetEvent(1u, restoredEvent));
	EXPECT_EQ(40u, restoredEvent.sampleOffset);
	EXPECT_EQ(64u, restoredEvent.data1);

	// Cross both the audio and MIDI loop boundaries and verify that the restored
	// entity-local cursors advance exactly like the source session.
	firstTake->EndMultiPlay(100u);
	restoredTake.value()->EndMultiPlay(100u);
	EXPECT_EQ(firstTake->MidiPlayIndex(), restoredTake.value()->MidiPlayIndex());
	ASSERT_EQ(firstTake->GetLoops().size(), restoredTake.value()->GetLoops().size());
	EXPECT_EQ(firstTake->GetLoops()[0]->BodyPlayIndex(),
		restoredTake.value()->GetLoops()[0]->BodyPlayIndex());

	midiFile.close();
	manifest.close();
	std::filesystem::remove_all(dir);
}

TEST(IoSessionExporter, AudioOnlyTakeRestoresTapBaseGridAfterReload)
{
	auto station = IoSessionExporterTest::MakeStation("audio-only");
	auto take = IoSessionExporterTest::MakeTake("tap-base");
	take->AddLoop(IoSessionExporterTest::MakeAudioLoop(101u, 0u, 0u, 0.005f));
	take->SetMidiBaseGrid(101u, 4u);
	take->CommitChanges();
	station->AddTake(take);
	station->CommitChanges();
	const auto dir = IoSessionExporterTest::MakeDirectory();
	Quantiser quantiser;
	quantiser.SetClock(std::make_shared<utils::Timer>());
	quantiser.ApplyTiming({ 25u, 100ul, 4u, 120.0f, 4u }, "audio-only tap-base fixture");
	std::mutex sceneMutex;
    audio::AudioStreamParams stream{}; stream.SampleRate = 48000u;
	ASSERT_TRUE(io::IoSessionExporter::ExportSessionToDirectory({ station }, {}, quantiser,
		io::JamFile::GlobalMidiQuantState::Off, 0.0, {}, stream, nullptr, sceneMutex, nullptr, dir.wstring()));
	std::ifstream manifest(dir / "session.jam");
	ASSERT_TRUE(manifest);
	std::stringstream contents;
	contents << manifest.rdbuf();
	manifest.close();
	const auto saved = io::JamFile::FromStream(std::move(contents));
	ASSERT_TRUE(saved);
	ASSERT_EQ(1u, saved->Stations.size());
	ASSERT_EQ(1u, saved->Stations[0].LoopTakes.size());
	const auto& savedTake = saved->Stations[0].LoopTakes[0];
	ASSERT_EQ(1u, savedTake.Loops.size());
	ASSERT_TRUE(savedTake.MidiStreams.empty());
	EXPECT_EQ(101u, savedTake.BaseIntervalSamps);
	EXPECT_EQ(4u, savedTake.BaseDivisions);
	LoopTakeParams restoredParams;
	restoredParams.Id = savedTake.Name;
	restoredParams.Size = { 80u, 80u };
	const auto restored = LoopTake::FromFile(restoredParams, savedTake, dir.wstring());
	ASSERT_TRUE(restored);
	EXPECT_TRUE((*restored)->GetMidiLoops().empty());
	const auto settings = (*restored)->ResolvedMidiQuantisation();
	EXPECT_EQ(101u, settings.BaseIntervalSamps);
	EXPECT_EQ(4u, settings.BaseDivisions);
	std::filesystem::remove_all(dir);
}

TEST(IoSessionExporter, SavesLooplessStationConfigurationWithoutTransport)
{
	auto station = IoSessionExporterTest::MakeStation("configured station");
	station->SetAllowedMidiChannels({ 2, 9 });
	station->CommitChanges();
	Quantiser quantiser;
	quantiser.SetClock(std::make_shared<utils::Timer>());
	quantiser.Clock()->SetQuantisation(29242u, utils::Timer::QUANTISE_POWER);
	quantiser.Clock()->SetSeedSourceLength(116968ul);
	quantiser.Clock()->SetMasterLoopSampleOffset(41195ul);
	audio::AudioStreamParams stream{};
	io::UserConfig user{};
	std::mutex sceneMutex;
	const auto dir = IoSessionExporterTest::MakeDirectory();

	ASSERT_TRUE(io::IoSessionExporter::ExportSessionToDirectory({ station }, nullptr, quantiser,
		io::JamFile::GlobalMidiQuantState::Off, 0.0, user, stream, nullptr,
		sceneMutex, nullptr, dir.wstring()));

	std::ifstream manifest(dir / "session.jam");
	ASSERT_TRUE(manifest);
	std::stringstream contents;
	contents << manifest.rdbuf();
	auto jam = io::JamFile::FromStream(std::move(contents));
	ASSERT_TRUE(jam.has_value());
	EXPECT_FALSE(jam->TransportInitialised);
	ASSERT_EQ(1u, jam->Stations.size());
	EXPECT_EQ("configured station", jam->Stations[0].Name);

	manifest.close();
	std::filesystem::remove_all(dir);
}

TEST(IoSessionExporter, RoundedLogicalAudioBoundaryRetainsPhysicalTailAfterReload)
{
	auto station = IoSessionExporterTest::MakeStation("retained-tail");
	auto take = IoSessionExporterTest::MakeTake("rounded-take");
	auto loop = IoSessionExporterTest::MakeAudioLoop(101u, 0u, 37u, 0.005f);
	const auto recorded = loop->ExportSamples();
	loop->SetPlaybackOffsetSamps(-2000000017);
	loop->Play(loop->PlayIndex(), 100u, false);
	take->AddLoop(loop);
	take->CommitChanges();
	station->AddTake(take);
	station->CommitChanges();
	const auto dir = IoSessionExporterTest::MakeDirectory();
	Quantiser quantiser;
	quantiser.SetClock(std::make_shared<utils::Timer>());
	quantiser.ApplyTiming({ 25u, 100ul, 4u, 120.0f, 4u }, "retained-tail fixture");
	std::mutex sceneMutex;
    audio::AudioStreamParams stream{}; stream.SampleRate = 48000u;
	ASSERT_TRUE(io::IoSessionExporter::ExportSessionToDirectory({ station }, {}, quantiser,
		io::JamFile::GlobalMidiQuantState::Off, 0.0, {}, stream, nullptr, sceneMutex, nullptr, dir.wstring()));
	std::ifstream manifest(dir / "session.jam");
	std::stringstream text;
	text << manifest.rdbuf();
	manifest.close();
	const auto saved = io::JamFile::FromStream(std::move(text));
	ASSERT_TRUE(saved);
	ASSERT_EQ(1u, saved->Stations[0].LoopTakes[0].Loops.size());
	const auto restored = Loop::FromFile({}, saved->Stations[0].LoopTakes[0].Loops[0], dir.wstring());
	ASSERT_TRUE(restored);
	EXPECT_EQ(100u, (*restored)->LoopLength());
	EXPECT_EQ(-2000000017, (*restored)->PlaybackOffsetSamps());
	EXPECT_EQ(loop->PlaybackBodyIndex(), (*restored)->PlaybackBodyIndex());
	EXPECT_EQ(101u, (*restored)->PhysicalLoopLength());
	const auto restoredSamples = (*restored)->ExportSamples(true);
	ASSERT_EQ(recorded.size(), restoredSamples.size());
	for (std::size_t index = 0u; index < recorded.size(); ++index)
		EXPECT_NEAR(recorded[index], restoredSamples[index], 2.0f / 32768.0f); // Existing PCM16 scaling and truncation.
	std::filesystem::remove_all(dir);
}

TEST(IoSessionExporter, NumberedVersionsReuseOnlyEqualEncodedMaterial)
{
    auto station = IoSessionExporterTest::MakeStation("versions");
    auto take = IoSessionExporterTest::MakeTake("stable-take-id");
    auto loop = IoSessionExporterTest::MakeAudioLoop(43u, 0u, 13u, 0.01f);
    loop->SetLogicalLengthAtAudioBoundary(42u);
    take->AddLoop(loop);
    LoopTake::MidiExportState midiState;
    midiState.LoopLengthSamps = 128u;
    auto& midiStream = midiState.Streams.emplace_back();
    midiStream.Id = "stable-stream";
    midiStream.Loop.LoopLengthSamps = 128u;
    midiStream.Loop.EventCount = 2u;
    midiStream.Loop.Events[0] = MidiEvent::MakeNoteOn(32u, 0u, 60u, 91u);
    midiStream.Loop.Events[1] = MidiEvent::MakeNoteOff(64u, 0u, 60u);
    auto& lane = midiStream.Loop.AutomationLanes[0];
    lane.MatchKey = midi::AutomationMapping::MakeEditorMatchKey();
    lane.SavedTarget.Scope = "station";
    lane.SavedTarget.PluginId = "missing-plugin";
    lane.Points[0] = {0.0f, 0.25f};
    lane.PointCount = 1u;
    ASSERT_TRUE(take->RestoreMidiFromExport(midiState));
    take->CommitChanges();
    station->AddTake(take);
    station->CommitChanges();
    Quantiser quantiser;
    quantiser.SetClock(std::make_shared<utils::Timer>());
    quantiser.ApplyTiming({ 16u, 128ul, 8u, 120.0f, 4u }, "version fixture");
    audio::AudioStreamParams stream{};
    stream.SampleRate = 48000u;
    stream.NumOutputChannels = 2u;
    std::mutex mutex;
    struct DirectoryCleanup
    {
        std::filesystem::path Path = IoSessionExporterTest::MakeDirectory();
        ~DirectoryCleanup() { std::error_code error; std::filesystem::remove_all(Path, error); }
    } directory, freshDirectory;
    const auto& dir = directory.Path;
    const auto save = [&](const auto& destination) { return io::IoSessionExporter::ExportSessionVersionToDirectory(
        { station }, {}, quantiser, io::JamFile::GlobalMidiQuantState::Off, 0.0,
        {}, stream, nullptr, mutex, nullptr, destination.wstring()); };
    const auto savedTake = [](const io::JamFile& jam) -> const io::JamFile::LoopTake& {
        return jam.Stations.at(0).LoopTakes.at(0);
    };
    const auto wav = [&](const io::JamFile& jam) { return savedTake(jam).Loops.at(0).Name; };
    const auto midi = [&](const io::JamFile& jam) { return savedTake(jam).MidiStreams.at(0).SidecarPath; };
    const auto verify = [&](const std::filesystem::path& manifest, const io::JamFile& jam,
        unsigned long phase, float tail, double automation) {
        const auto path = manifest.parent_path();
        const auto restored = Loop::FromFile({}, savedTake(jam).Loops.at(0), path.wstring());
        ASSERT_TRUE(restored);
        EXPECT_EQ(42u, (*restored)->LoopLength());
        EXPECT_EQ(phase, (*restored)->BodyPlayIndex());
        const auto samples = (*restored)->ExportSamples(true);
        ASSERT_EQ(43u, samples.size());
        for (std::size_t index = 0; index < 42u; ++index)
            EXPECT_NEAR(static_cast<float>(index + 1u) * 0.01f, samples[index], 2.0f / 32768.0f);
        EXPECT_NEAR(tail, samples.back(), 2.0f / 32768.0f);
        std::ifstream file(path / midi(jam), std::ios::binary);
        const auto data = io::NativeMidiSidecar::FromStream(file);
        ASSERT_TRUE(data);
        ASSERT_EQ(2u, data->Events.size());
        EXPECT_EQ(91u, data->Events[0].Data2);
        ASSERT_EQ(1u, data->Lanes.size());
        ASSERT_EQ(1u, data->Lanes[0].Points.size());
        EXPECT_EQ(automation, data->Lanes[0].Points[0].Value);
    };
    const auto first = save(dir);
    ASSERT_TRUE(first.Success) << first.Error;
    EXPECT_TRUE(first.AudioResumed);
    EXPECT_EQ(L"session-0001.jam", std::filesystem::path(first.Path).filename().wstring());
    const auto second = save(dir);
    ASSERT_TRUE(second.Success) << second.Error;
    EXPECT_EQ(L"session-0002.jam", std::filesystem::path(second.Path).filename().wstring());
    const auto firstJam = IoSessionExporterTest::ReadManifest(first.Path);
    const auto secondJam = IoSessionExporterTest::ReadManifest(second.Path);
    ASSERT_TRUE(firstJam); ASSERT_TRUE(secondJam);
    EXPECT_EQ(wav(*firstJam), wav(*secondJam));
    EXPECT_EQ(midi(*firstJam), midi(*secondJam));
    EXPECT_EQ(4u, std::distance(std::filesystem::directory_iterator(dir), std::filesystem::directory_iterator{}));

    loop->SetBodyPlayIndex(17u);
    const auto manifestOnly = save(dir);
    ASSERT_TRUE(manifestOnly.Success) << manifestOnly.Error;
    const auto manifestOnlyJam = IoSessionExporterTest::ReadManifest(manifestOnly.Path);
    ASSERT_TRUE(manifestOnlyJam);
    EXPECT_EQ(wav(*secondJam), wav(*manifestOnlyJam));
    EXPECT_EQ(midi(*secondJam), midi(*manifestOnlyJam));

    IoSessionExporterTest::RecordAudio(*loop, 43u, 0.01f, 0.1f);
    loop->SetLogicalLengthAtAudioBoundary(42u);
    loop->SetBodyPlayIndex(17u);
    const auto editedTail = save(dir);
    ASSERT_TRUE(editedTail.Success) << editedTail.Error;
    const auto editedTailJam = IoSessionExporterTest::ReadManifest(editedTail.Path);
    ASSERT_TRUE(editedTailJam);
    EXPECT_NE(wav(*manifestOnlyJam), wav(*editedTailJam));
    EXPECT_EQ(midi(*manifestOnlyJam), midi(*editedTailJam));

    lane.Points[0].second = 0.75f;
    ASSERT_TRUE(take->RestoreMidiFromExport(midiState));
    const auto editedMidi = save(dir);
    ASSERT_TRUE(editedMidi.Success) << editedMidi.Error;
    const auto editedMidiJam = IoSessionExporterTest::ReadManifest(editedMidi.Path);
    ASSERT_TRUE(editedMidiJam);
    EXPECT_EQ(wav(*editedTailJam), wav(*editedMidiJam));
    EXPECT_NE(midi(*editedTailJam), midi(*editedMidiJam));
    verify(first.Path, *firstJam, 13u, 0.43f, 0.25);
    verify(second.Path, *secondJam, 13u, 0.43f, 0.25);
    verify(manifestOnly.Path, *manifestOnlyJam, 17u, 0.43f, 0.25);
    verify(editedTail.Path, *editedTailJam, 17u, 0.53f, 0.25);
    verify(editedMidi.Path, *editedMidiJam, 17u, 0.53f, 0.75);

    const auto saveAs = save(freshDirectory.Path);
    ASSERT_TRUE(saveAs.Success) << saveAs.Error;
    EXPECT_EQ(L"session-0001.jam", std::filesystem::path(saveAs.Path).filename().wstring());
    const auto saveAsJam = IoSessionExporterTest::ReadManifest(saveAs.Path);
    ASSERT_TRUE(saveAsJam);
    verify(saveAs.Path, *saveAsJam, 17u, 0.53f, 0.75);

    ASSERT_TRUE(std::filesystem::remove(dir / wav(*editedMidiJam)));
    {
        // Corrupt without changing the file length so the byte comparison must reject it.
        std::fstream changed(dir / midi(*editedMidiJam), std::ios::binary | std::ios::in | std::ios::out);
        ASSERT_TRUE(changed.put('!'));
    }
    const auto repaired = save(dir);
    ASSERT_TRUE(repaired.Success) << repaired.Error;
    const auto repairedJam = IoSessionExporterTest::ReadManifest(repaired.Path);
    ASSERT_TRUE(repairedJam);
    EXPECT_NE(wav(*editedMidiJam), wav(*repairedJam));
    EXPECT_NE(midi(*editedMidiJam), midi(*repairedJam));
    verify(repaired.Path, *repairedJam, 17u, 0.53f, 0.75);
}

TEST(IoSessionExporter, NumberedSaveReopensWhenOnlyTheSidecarsCrossMaxPath)
{
	struct DirectoryCleanup
	{
		std::filesystem::path Path = IoSessionExporterTest::MakeDirectory();
		~DirectoryCleanup()
		{
			std::error_code error;
			std::filesystem::remove_all(utils::ToVerbatimPath(Path.wstring()), error);
		}
	} root;
	constexpr std::size_t directoryLength = MAX_PATH - 19u;
	if (root.Path.native().size() + 1u >= directoryLength)
		GTEST_SKIP() << "Fixture root is too long for a manifest below MAX_PATH";
	const auto dir = root.Path / std::wstring(directoryLength - root.Path.native().size() - 1u, L'a');
	ASSERT_TRUE(std::filesystem::create_directory(dir));

	auto station = IoSessionExporterTest::MakeStation("long path");
	auto take = IoSessionExporterTest::MakeTake("long-path-take");
	take->AddLoop(IoSessionExporterTest::MakeAudioLoop(43u, 0u, 13u, 0.01f));
	take->CommitChanges();
	station->AddTake(take);
	station->CommitChanges();
	Quantiser quantiser;
	quantiser.SetClock(std::make_shared<utils::Timer>());
	quantiser.ApplyTiming({ 16u, 128ul, 8u, 120.0f, 4u }, "long path fixture");
	audio::AudioStreamParams stream{};
	stream.SampleRate = 48000u;
	stream.NumOutputChannels = 2u;
	std::mutex sceneMutex;
	const auto save = [&] {
		return io::IoSessionExporter::ExportSessionVersionToDirectory({ station }, {}, quantiser,
			io::JamFile::GlobalMidiQuantState::Off, 0.0, {}, stream, nullptr, sceneMutex, nullptr, dir.wstring());
	};
	const auto result = save();
	ASSERT_TRUE(result.Success) << result.Error;
	const auto ordinaryManifest = dir / "session-0001.jam";
	ASSERT_LT(ordinaryManifest.native().size(), MAX_PATH);
	ASSERT_TRUE(result.Path.starts_with(L"\\\\?\\"));
	ASSERT_EQ(result.Path, utils::ToVerbatimPath(ordinaryManifest.wstring()));
	auto jam = IoSessionExporterTest::ReadManifest(result.Path);
	ASSERT_TRUE(jam);
	{
		const auto& loop = jam->Stations.at(0).LoopTakes.at(0).Loops.at(0);
		EXPECT_GE((dir / loop.Name).native().size(), MAX_PATH);
		const auto parent = utils::GetParentDirectory(result.Path);
		const auto restored = Loop::FromFile({}, loop, parent);
		ASSERT_TRUE(restored);
		EXPECT_EQ(13u, (*restored)->BodyPlayIndex());
		const auto media = io::IoSessionLoader::PrepareMedia(*jam, parent);
		EXPECT_TRUE(media.Stations.at(0).at(0).Audio.at(0));
	}

	// A manifest authored under the verbatim namespace may name an ordinary
	// file whose leaf is a DOS device in a portable copy of the session.
	auto& loop = jam->Stations.at(0).LoopTakes.at(0).Loops.at(0);
	const auto verbatimDir = std::filesystem::path(utils::GetParentDirectory(result.Path));
	ASSERT_TRUE(MoveFileExW((verbatimDir / loop.Name).c_str(), (verbatimDir / L"NUL.wav").c_str(), 0));
	loop.Name = "NUL.wav";
	std::stringstream changedManifest;
	ASSERT_TRUE(io::JamFile::ToStream(*jam, changedManifest));
	{
		std::ofstream manifest(std::filesystem::path(result.Path), std::ios::trunc);
		ASSERT_TRUE(manifest << changedManifest.str());
	}
	const auto next = save();
	ASSERT_TRUE(next.Success) << next.Error;
	const auto nextJam = IoSessionExporterTest::ReadManifest(next.Path);
	ASSERT_TRUE(nextJam);
	EXPECT_NE("NUL.wav", nextJam->Stations.at(0).LoopTakes.at(0).Loops.at(0).Name);
}

TEST(IoSessionExporter, NumberingSkipsGapsAndFailedExportPreservesExistingVersion)
{
    const auto dir = IoSessionExporterTest::MakeDirectory();
    { std::ofstream old(dir / "session-0017.jam"); old << "previous version"; }
    Quantiser quantiser;
    quantiser.SetClock(std::make_shared<utils::Timer>());
    std::mutex mutex;
    const auto failure = io::IoSessionExporter::ExportSessionVersionToDirectory(
        {}, {}, quantiser, io::JamFile::GlobalMidiQuantState::Off, 0.0,
        {}, {}, nullptr, mutex, nullptr, dir.wstring());
    EXPECT_FALSE(failure.Success);
    EXPECT_FALSE(failure.Error.empty());
    EXPECT_EQ(1u, std::distance(std::filesystem::directory_iterator(dir), std::filesystem::directory_iterator{}));
    auto station = IoSessionExporterTest::MakeStation("empty");
    auto emptyTake = IoSessionExporterTest::MakeTake("empty-take");
    station->AddTake(emptyTake);
    station->CommitChanges();
    auto routedTake = IoSessionExporterTest::MakeTake("internal-bus-take");
    routedTake->AddLoop(IoSessionExporterTest::MakeAudioLoop(43u, 0u, 0u, 0.01f));
    routedTake->CommitChanges();
    station->AddTake(routedTake);
    station->CommitChanges();
    ASSERT_TRUE(routedTake->RestoreAudioRoutes({ { 3u } }));
    quantiser.ApplyTiming({ 16u, 128ul, 8u, 120.0f, 4u }, "internal bus fixture");
    ASSERT_TRUE(station->RestoreAudioRoutes({ { 0u, 1u }, {} }));
    audio::AudioStreamParams stream{}; stream.NumOutputChannels = 1u; stream.SampleRate = 48000u;
    const auto saved = io::IoSessionExporter::ExportSessionVersionToDirectory(
        { station }, {}, quantiser, io::JamFile::GlobalMidiQuantState::Off, 0.0,
        {}, stream, nullptr, mutex, nullptr, dir.wstring());
    ASSERT_TRUE(saved.Success) << saved.Error;
    EXPECT_EQ(L"session-0018.jam", std::filesystem::path(saved.Path).filename().wstring());
    std::ifstream manifest(saved.Path); std::stringstream bytes; bytes << manifest.rdbuf(); manifest.close();
    const auto jam = io::JamFile::FromStream(std::move(bytes));
    ASSERT_TRUE(jam);
    ASSERT_EQ(2u, jam->Stations[0].LoopTakes.size());
    EXPECT_EQ("empty-take", jam->Stations[0].LoopTakes[0].Name);
    LoopTakeParams emptyParams; emptyParams.Id = "empty-take"; emptyParams.Size = {80u, 80u};
    const auto restoredEmpty = LoopTake::FromFile(emptyParams, jam->Stations[0].LoopTakes[0], dir.wstring());
    ASSERT_TRUE(restoredEmpty.has_value());
    EXPECT_TRUE(restoredEmpty.value()->GetLoops().empty());
    EXPECT_EQ(emptyTake->MidiQuantisation().Enabled, restoredEmpty.value()->MidiQuantisation().Enabled);
    EXPECT_EQ((std::vector<std::vector<unsigned long>>{{3u}}), jam->Stations[0].LoopTakes[1].AudioRoutes);
    EXPECT_TRUE(jam->Stations[0].HasAudioRoutes);
    auto retainedRoutes = station->SnapshotAudioRoutesForExport();
    auto savedRoutes = retainedRoutes; savedRoutes[0] = {0u};
    EXPECT_EQ(savedRoutes, jam->Stations[0].AudioRoutes);
    EXPECT_EQ((std::vector<unsigned long>{0u, 1u}), retainedRoutes[0]);
    std::ifstream previous(dir / "session-0017.jam"); std::string original; std::getline(previous, original); previous.close();
    EXPECT_EQ("previous version", original);
    std::filesystem::remove_all(dir);
}

TEST(IoSessionExporter, CancelAndNumberOverflowDoNotCreateAssets)
{
    Quantiser quantiser;
    std::mutex mutex;
    auto station = IoSessionExporterTest::MakeStation("empty");
    const auto cancel = io::IoSessionExporter::ExportSessionVersionToDirectory(
        {station}, {}, quantiser, io::JamFile::GlobalMidiQuantState::Off, 0.0,
        {}, {}, nullptr, mutex, nullptr, L"");
    EXPECT_TRUE(cancel.Cancelled);
    EXPECT_FALSE(cancel.Success);
    const auto dir = IoSessionExporterTest::MakeDirectory();
    { std::ofstream existing(dir / "session-18446744073709551615.jam"); existing << "retained"; }
    const auto overflow = io::IoSessionExporter::ExportSessionVersionToDirectory(
        {station}, {}, quantiser, io::JamFile::GlobalMidiQuantState::Off, 0.0,
        {}, {}, nullptr, mutex, nullptr, dir.wstring());
    EXPECT_FALSE(overflow.Success);
    EXPECT_FALSE(overflow.Error.empty());
    EXPECT_EQ(1u, std::distance(std::filesystem::directory_iterator(dir), std::filesystem::directory_iterator{}));
    std::filesystem::remove_all(dir);
}

TEST(IoSessionExporter, StoppedHostRemainsStoppedAndResumeFailureIsSeparateFromFileSuccess)
{
    auto station = IoSessionExporterTest::MakeStation("stopped");
    Quantiser quantiser;
    quantiser.SetClock(std::make_shared<utils::Timer>());
    audio::AudioHost host(io::UserConfig{});
    host.CloseCallbackAdmission(); // Model a previously stopped, closed host.
    std::mutex mutex;
    const auto dir = IoSessionExporterTest::MakeDirectory();
    bool restoredBeforeDisk = false;
    const auto saved = io::IoSessionExporter::ExportSessionVersionToDirectory(
        {station}, {}, quantiser, io::JamFile::GlobalMidiQuantState::Off, 0.0,
        {}, {}, &host, mutex, nullptr, dir.wstring(), [&](std::string& error)
        {
            EXPECT_TRUE(host.CallbackAdmissionIsQuiescent());
            EXPECT_EQ(std::filesystem::directory_iterator{}, std::filesystem::directory_iterator(dir));
            // The capture Scene mutex must have been released before restoration.
            const bool unlocked = mutex.try_lock(); EXPECT_TRUE(unlocked);
            if (unlocked) mutex.unlock();
            restoredBeforeDisk = true;
            error = "injected restoration failure";
            return false;
        });
    EXPECT_TRUE(restoredBeforeDisk);
    EXPECT_TRUE(saved.Success) << saved.Error;
    EXPECT_FALSE(saved.AudioResumed);
    EXPECT_NE(std::string::npos, saved.Error.find("injected restoration failure"));
    EXPECT_TRUE(host.CallbackAdmissionIsQuiescent());
    EXPECT_TRUE(std::filesystem::exists(saved.Path));
    std::filesystem::remove_all(dir);
}

TEST(IoSessionExporter, ConcurrentManifestClaimFailsWithoutOverwritingOrLeavingAttemptAssets)
{
	auto station = IoSessionExporterTest::MakeStation("collision");
	auto take = IoSessionExporterTest::MakeTake("stable");
	take->AddLoop(IoSessionExporterTest::MakeAudioLoop(43u, 0u, 0u, 0.01f));
	auto edited = IoSessionExporterTest::MakeAudioLoop(43u, 1u, 0u, 0.01f);
	take->AddLoop(edited);
	take->CommitChanges();
	station->AddTake(take);
	station->CommitChanges();
	Quantiser quantiser; quantiser.SetClock(std::make_shared<utils::Timer>());
	quantiser.ApplyTiming({16u,128ul,8u,120.0f,4u}, "collision fixture");
	std::mutex mutex; audio::AudioStreamParams stream{}; stream.SampleRate=48000u; stream.NumOutputChannels=2u;
	struct DirectoryCleanup
	{
		std::filesystem::path Path = IoSessionExporterTest::MakeDirectory();
		~DirectoryCleanup() { std::error_code error; std::filesystem::remove_all(Path, error); }
	} directory;
	const auto& dir = directory.Path;
	const auto save = [&]() {
		return io::IoSessionExporter::ExportSessionVersionToDirectory({station}, {}, quantiser,
			io::JamFile::GlobalMidiQuantState::Off, 0.0, {}, stream, nullptr, mutex, nullptr, dir.wstring());
	};
	const auto previous = save();
	ASSERT_TRUE(previous.Success) << previous.Error;
	IoSessionExporterTest::RecordAudio(*edited, 43u, 0.015f);
	const auto paths = [&]() {
		std::vector<std::filesystem::path> result;
		for (const auto& entry : std::filesystem::directory_iterator(dir)) result.push_back(entry.path());
		std::ranges::sort(result);
		return result;
	};
	io::IoSessionExporter::ExportResult winner;
	std::vector<std::filesystem::path> winningPaths;
	const auto collision = io::IoSessionExporter::ExportSessionVersionToDirectory({station},{},quantiser,
		io::JamFile::GlobalMidiQuantState::Off,0.0,{},stream,nullptr,mutex,nullptr,dir.wstring(),
		[&](std::string&) {
			auto moved = dir;
			moved += L".moved";
			const bool renamed = MoveFileExW(dir.c_str(), moved.c_str(), 0) != FALSE;
			EXPECT_FALSE(renamed);
			if (renamed) EXPECT_TRUE(MoveFileExW(moved.c_str(), dir.c_str(), 0));
			winner = save();
			winningPaths = paths();
			return true;
		});
	ASSERT_TRUE(winner.Success) << winner.Error;
	EXPECT_FALSE(collision.Success);
	EXPECT_NE(collision.Error.find("commit failed"), std::string::npos);
	EXPECT_EQ(winningPaths, paths());
	EXPECT_EQ(5u, winningPaths.size());
	const auto previousJam = IoSessionExporterTest::ReadManifest(previous.Path);
	const auto winningJam = IoSessionExporterTest::ReadManifest(winner.Path);
	ASSERT_TRUE(previousJam);
	ASSERT_TRUE(winningJam);
	const auto& previousLoops = previousJam->Stations.at(0).LoopTakes.at(0).Loops;
	const auto& winningLoops = winningJam->Stations.at(0).LoopTakes.at(0).Loops;
	ASSERT_EQ(2u, previousLoops.size());
	ASSERT_EQ(2u, winningLoops.size());
	EXPECT_EQ(previousLoops[0].Name, winningLoops[0].Name);
	EXPECT_NE(previousLoops[1].Name, winningLoops[1].Name);
	for (const auto* loops : {&previousLoops, &winningLoops})
		for (const auto& loop : *loops)
			EXPECT_TRUE(Loop::FromFile({}, loop, dir.wstring()));
}
TEST(IoSessionExporter, QuiescentEligibilityFailureRestoresAndWritesNothing)
{
	Quantiser quantiser; std::mutex mutex; const auto dir = IoSessionExporterTest::MakeDirectory();
	auto station = IoSessionExporterTest::MakeStation("blocked");
	audio::AudioHost host(io::UserConfig{}); bool released = false;
	const auto blocked = io::IoSessionExporter::ExportSessionVersionToDirectory({station},{},quantiser,
		io::JamFile::GlobalMidiQuantState::Off,0.0,{},{},&host,mutex,nullptr,dir.wstring(),
		[&](std::string&) {released=true; return true;},
		[&](std::string& error) {EXPECT_TRUE(host.CallbackAdmissionIsQuiescent()); error="capture won admission"; return false;});
	EXPECT_FALSE(blocked.Success); EXPECT_TRUE(released); EXPECT_TRUE(blocked.AudioResumed);
	EXPECT_NE(blocked.Error.find("capture won admission"),std::string::npos);
	EXPECT_EQ(std::filesystem::directory_iterator(dir),std::filesystem::directory_iterator{});
	std::filesystem::remove_all(dir);
}

TEST(IoSessionExporter, PreservesSparseGroupRowsAndRuntimeIdentity)
{
    auto station = IoSessionExporterTest::MakeStation("groups");
    engine::PerformanceGroups groups;
    engine::SelectionGroupSnapshot selection;
    selection.Depth = engine::GroupTargetKind::Station;
    selection.Targets.push_back({ { engine::GroupTargetKind::Station, station->Id(), {}, {} }, true });
    groups.Selection.Store(4u, selection);
    groups.Mute.Store(8u, {});
    const auto jam = IoSessionExporterTest::ExportManifest({ station }, {}, &groups);
    ASSERT_TRUE(jam);
    ASSERT_EQ(jam->Stations.size(), 1u);
    EXPECT_EQ(jam->Stations[0].Id, station->Id());
    ASSERT_TRUE(jam->SelectionGroups[3]);
    EXPECT_FALSE(jam->SelectionGroups[0]);
    EXPECT_EQ(jam->SelectionGroups[3]->Targets[0].Target.StationId, station->Id());
    EXPECT_EQ(jam->SelectionGroups[3]->Depth, engine::GroupTargetKind::Station);
    EXPECT_EQ(jam->SelectionActiveGroup, 3u);
    ASSERT_TRUE(jam->MuteGroups[7]);
    EXPECT_TRUE(jam->MuteGroups[7]->Targets.empty());
    EXPECT_EQ(jam->MuteActiveGroup, 7u);
}

class ExportStateProbe final : public test::InertVstPlugin
{
public:
	std::vector<std::uint8_t> GetState() const override { ++Reads; return {1u, 2u, 3u}; }

	vst::RenderRole Role() const noexcept override { return vst::RenderRole::Effect; }
	mutable unsigned int Reads = 0u;
};

TEST(IoSessionExporter, NumberedFrozenPublicationsPinAudioAndRollBackLosingPrints)
{
	const auto station = IoSessionExporterTest::MakeStation("frozen");
	const auto take = IoSessionExporterTest::MakeTake("take");
	const auto leaf = IoSessionExporterTest::MakeAudioLoop(128u, 0u, 37u, 0.005f);
	auto plugin = std::make_shared<ExportStateProbe>();
	plugin->SetStateId("fx");
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(plugin);
	leaf->RestoreFrozen({{"absent.dll", false, {}, "fx"}}, chain);
	take->AddLoop(leaf);
	take->CommitChanges();
	station->AddTake(take);
	station->CommitChanges();
	auto pass = chain->Freeze().Prepare({128u, 1u, leaf->AudioSourceGeneration()}, 1u, 8192u);
	ASSERT_TRUE(pass);
	pass->Audio.Samples[42] = 0.625f;
	pass->Status.store(vst::RackFreeze::State::Frozen);
	struct Directory
	{
		std::filesystem::path Path = IoSessionExporterTest::MakeDirectory();
		~Directory() { std::filesystem::remove_all(Path); }
	} dir;
	Quantiser quantiser;
	quantiser.SetClock(std::make_shared<utils::Timer>());
	quantiser.ApplyTiming({32u,128ul,4u,120.f,4u}, "frozen versions");
	std::mutex mutex;
	audio::AudioStreamParams format{};
	format.SampleRate = 44100u;
	format.NumOutputChannels = 2u;
	using Exporter = io::IoSessionExporter;
	Exporter::ExportResult result;
	const auto capture = [&] {
		auto destination = Exporter::PrepareDestination(dir.Path.wstring(), true, result);
		return Exporter::CaptureForPublication({station}, {}, quantiser, io::JamFile::GlobalMidiQuantState::Off,
			0., {}, format, nullptr, mutex, std::move(destination), nullptr, result);
	};
	auto first = capture();
	ASSERT_TRUE(first) << result.Error;
	const auto one = first();
	ASSERT_TRUE(one.Success) << one.Error;
	auto second = capture();
	auto collision = capture();
	ASSERT_TRUE(second && collision) << result.Error;
	chain->Freeze().Discard();
	pass.reset();
	const auto two = second();
	ASSERT_TRUE(two.Success) << two.Error;
	EXPECT_NE(one.Path, two.Path);
	const auto losing = collision();
	EXPECT_FALSE(losing.Success);
	EXPECT_NE(std::string::npos, losing.Error.find("commit failed")) << losing.Error;
	// Two manifests, two distinct prints, one reused WAV, and no staging debris.
	EXPECT_EQ(5, std::distance(std::filesystem::directory_iterator(dir.Path), std::filesystem::directory_iterator{}));
	for (const auto& path : {one.Path, two.Path})
	{
		const auto jam = IoSessionExporterTest::ReadManifest(path);
		ASSERT_TRUE(jam);
		const auto& saved = jam->Stations.at(0).LoopTakes.at(0).Loops.at(0);
		const auto rack = io::FreezeFile::Read(saved.VstChain, saved.Id, dir.Path.wstring(),
			io::FreezeFile::Routes(saved.MidiChannelRoutes, saved.AllowedMidiChannels));
		ASSERT_TRUE(rack && rack->Freeze().Frozen());
		ASSERT_FALSE(rack->Freeze().Current()->Missing);
		EXPECT_FLOAT_EQ(0.625f, rack->Freeze().Current()->Audio.Samples.at(42));
	}
}

TEST(IoSessionExporter, FrozenRackReopensWithoutDllAndRejectsWrongOwnerAndDamagedAudio)
{
	const auto station = IoSessionExporterTest::MakeStation("frozen");
	const auto take = IoSessionExporterTest::MakeTake("frozen-take");
	const auto leaf = IoSessionExporterTest::MakeAudioLoop(128u, 0u, 37u, 0.005f);
	auto plugin = std::make_shared<ExportStateProbe>();
	plugin->SetStateId("missing-fx");
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(plugin);
	leaf->RestoreFrozen({{"not-installed.dll", false, {}, "missing-fx"}}, chain);
	auto parent = std::make_shared<vst::VstChain>();
	auto delay = std::make_shared<ExportStateProbe>();
	delay->SetStateId("delay");
	auto keys = std::make_shared<ExportStateProbe>();
	auto bass = std::make_shared<ExportStateProbe>();
	keys->SetStateId("keys");
	bass->SetStateId("bass");
	parent->AddSlot(keys, "g1");
	parent->AddSlot(bass, "g2");
	parent->AddSlot(delay);
	station->RestoreFrozen({{"not-installed.dll", false, {}, "keys", true, true, "g1"},
		{"not-installed.dll", false, {}, "bass", true, true, "g2"},
		{"not-installed.dll", false, {}, "delay"}}, parent);
	vst::RackFreeze::Format layout{128u, 2u, 0u, 0, 0, false, true, 0u, 0u, true};
	layout.Step = 1.177;
	auto busPass = parent->Freeze().Prepare(layout, 2u, 8192u);
	ASSERT_TRUE(busPass);
	busPass->Audio.Origin = 1.05;
	busPass->Audio.Samples[130] = -0.63548f;
	busPass->Status.store(vst::RackFreeze::State::Frozen);
	take->AddLoop(leaf);
	take->CommitChanges();
	station->AddTake(take);
	station->CommitChanges();

	auto pass = chain->Freeze().Prepare({128u, 1u, leaf->AudioSourceGeneration()}, 1u, 8192u);
	ASSERT_TRUE(pass);
	pass->Audio.Origin = 0.375;
	for (auto i = 0u; i < 128u; ++i) pass->Audio.Samples[i] = static_cast<float>(i) / 107.0f;
	pass->Status.store(vst::RackFreeze::State::Frozen);

	struct Directory
	{
		std::filesystem::path Path = IoSessionExporterTest::MakeDirectory();
		~Directory() { std::filesystem::remove_all(Path); }
	} dir;
	Quantiser quantiser;
	quantiser.SetClock(std::make_shared<utils::Timer>());
	std::mutex mutex;
	audio::AudioStreamParams stream{};
	stream.SampleRate = 44100u;
	quantiser.ApplyTiming({32u,128ul,4u,120.0f,4u}, "freeze fixture");
	const auto save = [&](const auto& bus, const auto& folder) {
		return io::IoSessionExporter::ExportSessionToDirectory({bus}, {}, quantiser,
			io::JamFile::GlobalMidiQuantState::Off, 0.0, {}, stream, nullptr, mutex, nullptr, folder.wstring());
	};
	pass->Status.store(vst::RackFreeze::State::Switching);
	Directory pending;
	EXPECT_TRUE(save(station, pending.Path));
	pass->Status.store(vst::RackFreeze::State::Frozen);
	ASSERT_TRUE(save(station, dir.Path));
	std::ifstream manifest(dir.Path / "session.jam");
	std::stringstream contents;
	contents << manifest.rdbuf();
	const auto jam = io::JamFile::FromStream(std::move(contents));
	ASSERT_TRUE(jam);
	EXPECT_EQ(1u, jam->FormatMajor);
	const auto& saved = jam->Stations.at(0).LoopTakes.at(0).Loops.at(0);
	ASSERT_TRUE(io::FreezeFile::Present(saved.VstChain));
	EXPECT_FALSE(io::FreezeFile::Read(saved.VstChain, "wrong", dir.Path.wstring()));
	auto unsafe = saved.VstChain;
	unsafe.front().Frozen.insert(unsafe.front().Frozen.find("session"), "../");
	EXPECT_FALSE(io::FreezeFile::Read(unsafe, saved.Id, dir.Path.wstring()));
	auto legacy = saved.VstChain;
	legacy.front().Frozen = "JAMF32LE 1 old.jamfreeze \"" + saved.Id
		+ "\" 44100 1 128 1 0 0 0 0 0 4294967295 0 0 2166136261 1 \"missing-fx\" 1 0 0 0 0 1 0 0";
	const io::FreezeFile::Asset old{"old.jamfreeze", legacy.front().Frozen, pass};
	std::ofstream(dir.Path / old.File, std::ios::binary) << old.Bytes();
	const auto original = io::FreezeFile::Read(legacy, saved.Id, dir.Path.wstring());
	ASSERT_TRUE(original && original->Freeze().Frozen());
	EXPECT_EQ(pass->Audio.Samples, original->Freeze().Current()->Audio.Samples);
	const auto stale = io::FreezeFile::Read(legacy, saved.Id, dir.Path.wstring(), {}, 44100.f, "changed");
	ASSERT_TRUE(stale && stale->Freeze().Current()->Incomplete);
	EXPECT_FALSE(stale->Freeze().Frozen());
	StationParams params;
	params.Size = {200u, 300u};
	auto restored = Station::FromFile(params, Station::GetMixerParams(params.Size, audio::MergeMixBehaviourParams{}),
		jam->Stations.front(), dir.Path.wstring());
	ASSERT_TRUE(restored);
	(*restored)->CommitChanges();
	const auto restoredBus = engine::FreezeOperation::StationChain(**restored);
	ASSERT_TRUE(restoredBus && restoredBus->Freeze().Frozen());
	EXPECT_FALSE(restoredBus->Freeze().Current()->Incomplete);
	EXPECT_TRUE(restoredBus->Freeze().Layout().Grouped);
	EXPECT_EQ(layout.Step, restoredBus->Freeze().Layout().Step);
	EXPECT_EQ(busPass->Audio.Origin, restoredBus->Freeze().Current()->Audio.Origin);
	EXPECT_EQ("g2", restoredBus->SlotGroupId(1));
	EXPECT_TRUE(restoredBus->Freeze().Current()->MissingPlugin);
	auto changed = jam->Stations.front().VstChain;
	changed[1].GroupId = "g1";
	EXPECT_FALSE(io::FreezeFile::Read(changed, jam->Stations.front().Id, dir.Path.wstring()));
	EXPECT_EQ(busPass->Audio.Samples, restoredBus->Freeze().Current()->Audio.Samples);
	const auto loaded = (*restored)->GetLoopTakeSnapshot().at(0)->GetLoops().at(0);
	const auto rack = loaded->PreparedVstChain();
	ASSERT_TRUE(rack && rack->Freeze().Frozen());
	EXPECT_EQ(pass->Audio.Samples, rack->Freeze().Current()->Audio.Samples);
	EXPECT_EQ(pass->Audio.Origin, rack->Freeze().Current()->Audio.Origin);
	EXPECT_EQ(37u, loaded->BodyPlayIndex());
	Directory second;
	ASSERT_TRUE(save(*restored, second.Path));
	std::ifstream resavedFile(second.Path / "session.jam");
	std::stringstream copy;
	copy << resavedFile.rdbuf();
	const auto resaved = io::JamFile::FromStream(std::move(copy));
	ASSERT_TRUE(resaved);
	EXPECT_EQ(saved.VstChain.front().State, resaved->Stations[0].LoopTakes[0].Loops[0].VstChain.front().State);
	// No intervening render. The export boundary must still catch the edit.
	rack->GetPlugin(0)->MarkEdited();
	Directory edited;
	ASSERT_TRUE(save(*restored, edited.Path));
	EXPECT_TRUE(rack->Freeze().Current()->Invalidated.load());
	EXPECT_TRUE(restoredBus->Freeze().Current()->Invalidated.load());
	EXPECT_TRUE(std::ranges::none_of(std::filesystem::directory_iterator(edited.Path),
		[](const auto& file) { return file.path().extension() == ".jamfreeze"; }));
	for (const auto& file : std::filesystem::directory_iterator(dir.Path))
		if (file.path().extension() == ".jamfreeze") std::ofstream(file.path(), std::ios::binary) << "broken";
	const auto damaged = io::FreezeFile::Read(saved.VstChain, saved.Id, dir.Path.wstring(),
		io::FreezeFile::Routes(saved.MidiChannelRoutes, saved.AllowedMidiChannels));
	ASSERT_TRUE(damaged && damaged->Freeze().Frozen());
	ASSERT_TRUE(damaged->Freeze().Current()->Missing);
	float sample = 0.8f;
	float* channels[]{&sample};
	ASSERT_TRUE(damaged->Freeze().Read(channels, 1, 0., {}));
	EXPECT_EQ(0.0f, sample);
}

TEST(IoSessionExporter, AutomationUsesCompactedLoopsAndStagedSlotsWithOneStateRead)
{
	auto station = IoSessionExporterTest::MakeStation("automation");
	auto take = IoSessionExporterTest::MakeTake("take");
	ASSERT_TRUE(take->AddLoop(0u, "empty"));
	auto audioLoop = IoSessionExporterTest::MakeAudioLoop(128u, 1u, 0u);
	take->AddLoop(audioLoop);
	LoopTake::MidiExportState midiState;
	midiState.LoopLengthSamps = 128u;
	midiState.Streams.emplace_back().Loop.LoopLengthSamps = 128u;
	for (auto parameter = 0u; parameter < 2u; ++parameter)
	{
		auto& lane = midiState.Streams.front().Loop.AutomationLanes[parameter];
		lane.MatchKey = midi::AutomationMapping::MakeEditorMatchKey();
		lane.TargetParameterIndex = parameter;
		lane.Points[0] = {0.0f, 0.25f};
		lane.PointCount = 1u;
	}
	ASSERT_TRUE(take->RestoreMidiFromExport(midiState));
	take->CommitChanges();
	station->AddTake(take);
	station->CommitChanges();

	auto first = std::make_shared<ExportStateProbe>();
	auto second = std::make_shared<ExportStateProbe>();
	first->SetStateId("first");
	second->SetStateId("second");
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(first);
	chain->AddSlot(second);
	ASSERT_TRUE(audioLoop->InstallCapturedRack({{{"first-test.dll", false, {}, "first"},
		{"second-test.dll", false, {}, "second"}}, "first"}, 0u, "captured", chain, [] { return true; }));
	const auto& stream = take->GetMidiLoops().front();
	ASSERT_TRUE(stream->BindAutomationLaneTarget(0u, first.get(), {}));
	ASSERT_TRUE(stream->BindAutomationLaneTarget(1u, first.get(), {}));
	const vst::RackMove move{vst::RackMove::Scope::Loop, audioLoop->Id(), "first", 0u, 1u, audioLoop->RackRevision()};
	ASSERT_TRUE(audioLoop->MoveVstSlot(move));
	ASSERT_EQ(first, audioLoop->GetVstPlugin(0u)); // The move is still staged.
	ASSERT_EQ(2u, take->GetLoops().size());

	struct DirectoryCleanup
	{
		std::filesystem::path Path;
		~DirectoryCleanup() { std::error_code error; std::filesystem::remove_all(Path, error); }
	} directory{IoSessionExporterTest::MakeDirectory()};
	Quantiser quantiser;
	quantiser.SetClock(std::make_shared<utils::Timer>());
	quantiser.ApplyTiming({32u, 128ul, 4u, 120.0f, 4u}, "automation persistence fixture");
	std::mutex mutex;
	ASSERT_TRUE(io::IoSessionExporter::ExportSessionToDirectory({station}, {}, quantiser,
		io::JamFile::GlobalMidiQuantState::Off, 0.0, {}, {}, nullptr, mutex, nullptr, directory.Path.wstring()));
	EXPECT_EQ(1u, first->Reads);
	EXPECT_EQ(1u, second->Reads);

	std::ifstream manifest(directory.Path / "session.jam");
	std::stringstream contents;
	contents << manifest.rdbuf();
	const auto jam = io::JamFile::FromStream(std::move(contents));
	ASSERT_TRUE(jam);
	ASSERT_EQ(1u, jam->Stations.size());
	ASSERT_EQ(1u, jam->Stations.front().LoopTakes.size());
	const auto& saved = jam->Stations.front().LoopTakes.front();
	ASSERT_EQ(1u, saved.Loops.size());
	EXPECT_EQ(audioLoop->Id(), saved.Loops.front().Id);
	EXPECT_EQ(1u, saved.AudioRoutes.size());
	EXPECT_EQ(1u, saved.BusLevels.size());
	ASSERT_EQ(2u, saved.Loops.front().VstChain.size());
	EXPECT_EQ("first", saved.Loops.front().VstChain[1].Id);
	EXPECT_EQ((std::vector<std::uint8_t>{1u, 2u, 3u}), saved.Loops.front().VstChain[1].DecodeState());
	ASSERT_EQ(1u, saved.MidiStreams.size());
	std::ifstream midiFile(directory.Path / saved.MidiStreams.front().SidecarPath, std::ios::binary);
	const auto sidecar = io::NativeMidiSidecar::FromStream(midiFile);
	ASSERT_TRUE(sidecar);
	ASSERT_EQ(2u, sidecar->Lanes.size());
	for (const auto& lane : sidecar->Lanes)
	{
		EXPECT_EQ("loop", lane.TargetScope);
		EXPECT_EQ("first", lane.TargetPluginId);
		EXPECT_EQ(0u, lane.TargetLoopIndex);
		EXPECT_EQ(1u, lane.TargetPluginIndex);
	}
}

TEST(IoSessionExporter, UnavailableRackAutomationRemainsSaveableAndIdentityBound)
{
	struct DirectoryCleanup
	{
		std::filesystem::path Path;
		~DirectoryCleanup() { std::error_code error; std::filesystem::remove_all(Path, error); }
	} directory{IoSessionExporterTest::MakeDirectory()};
	io::NativeMidiSidecar::Stream sidecar;
	sidecar.LogicalLength = 128u;
	io::JamFile::AutomationLane lane;
	lane.Mapping = io::JamFile::AutomationLane::MappingType::Editor;
	lane.TargetPluginId = "saved-plugin-0";
	lane.TargetParameterIndex = 7u;
	lane.Points = {{0.0, 0.25}, {0.5, 0.75}};
	sidecar.Lanes.push_back(lane);
	io::JamFile::AutomationLane emptyLane;
	emptyLane.Channel = 3u;
	emptyLane.Controller = 17u;
	emptyLane.TargetScope = "loop";
	emptyLane.TargetLoopIndex = 5u;
	emptyLane.TargetPluginIndex = 9u;
	sidecar.Lanes.push_back(emptyLane);
	const std::array<std::string, 4> rawIds{"saved-plugin-0", std::string("bad\0id", 6), std::string(1025u, 'x'), std::string("\xc0\x80", 2)};
	for (auto caseIndex = 0u; caseIndex < rawIds.size(); ++caseIndex)
	{
		// Empty sidecar IDs model the legacy index-only contract. Migration
		// must keep malformed raw rack metadata while emitting valid sidecars.
		sidecar.Lanes[0].TargetPluginId = caseIndex == 0u ? "saved-plugin-0" : "";
		{
			std::ofstream output(directory.Path / "automation.jammidi", std::ios::binary);
			ASSERT_TRUE(io::NativeMidiSidecar::ToStream(sidecar, output));
		}
		for (const auto slots : {1u, 33u})
		{
			SCOPED_TRACE(slots);
			io::JamFile::Station descriptor{};
			descriptor.Name = "unavailable-rack";
			descriptor.Id = "saved-station";
			descriptor.MidiChannelRoutes[0].PluginIds = {caseIndex == 0u ? "normal-missing" : "", rawIds[caseIndex], "other-missing"};
			for (auto index = 0u; index < slots; ++index)
			{
				io::JamFile::VstEntry entry;
				entry.Id = index == 0u ? rawIds[caseIndex] : "saved-plugin-" + std::to_string(index);
				entry.Path = "missing-test-plugin.dll";
				descriptor.VstChain.push_back(std::move(entry));
			}
			io::JamFile::LoopTake take{};
			take.Name = "automation-take";
			take.Id = "automation-take";
			take.MidiPlayLength = 128u;
			take.MidiStreams.push_back({"missing-first.jammidi", 0u, "test", 128u, 0u});
			take.MidiStreams.push_back({"automation.jammidi", 2u, "test", 128u, 0u});
			descriptor.LoopTakes.push_back(std::move(take));
			StationParams params;
			params.Size = {200u, 300u};
			auto restored = Station::FromFile(params, Station::GetMixerParams(params.Size,
				audio::MergeMixBehaviourParams{}), descriptor, directory.Path.wstring());
			ASSERT_TRUE(restored);
			(*restored)->CommitChanges();
			EXPECT_EQ(slots > Station::MaxRackPlugins || caseIndex != 0u, (*restored)->RackInactive());
			const auto restoredTakes = (*restored)->GetLoopTakeSnapshot();
			ASSERT_EQ(1u, restoredTakes.size());
			const auto restoredStreams = restoredTakes.front()->GetMidiLoopSnapshot();
			ASSERT_EQ(1u, restoredStreams.size());
			const auto restoredEmptyId = restoredStreams.front()->GetLane(1u).Mapping.SavedTarget.PluginId;
			EXPECT_TRUE(restoredEmptyId.starts_with("unavailable:"));
			const auto destination = directory.Path / (std::to_string(caseIndex) + "-" + std::to_string(slots));
			ASSERT_TRUE(std::filesystem::create_directory(destination));
			Quantiser quantiser;
			quantiser.SetClock(std::make_shared<utils::Timer>());
			quantiser.ApplyTiming({32u, 128ul, 4u, 120.0f, 4u}, "automation persistence fixture");
			std::mutex sceneMutex;
			audio::AudioStreamParams stream{};
			ASSERT_TRUE(io::IoSessionExporter::ExportSessionToDirectory({*restored}, {}, quantiser,
				io::JamFile::GlobalMidiQuantState::Off, 0.0, {}, stream, nullptr, sceneMutex,
				nullptr, destination.wstring()));
			std::ifstream manifest(destination / "session.jam");
			std::stringstream contents;
			contents << manifest.rdbuf();
			EXPECT_TRUE(io::Json::FromStrictStream(std::stringstream(contents.str())).has_value());
			const auto saved = io::JamFile::FromStream(std::move(contents));
			ASSERT_TRUE(saved);
			ASSERT_EQ(1u, saved->Stations.size());
			EXPECT_EQ(slots, saved->Stations[0].VstChain.size());
			EXPECT_EQ(rawIds[caseIndex], saved->Stations[0].VstChain[0].Id);
			EXPECT_EQ(descriptor.MidiChannelRoutes[0].PluginIds, saved->Stations[0].MidiChannelRoutes[0].PluginIds);
			const auto& savedStreams = saved->Stations[0].LoopTakes[0].MidiStreams;
			ASSERT_EQ(1u, savedStreams.size());
			const auto& savedStream = savedStreams.front();
			EXPECT_EQ(2u, savedStream.Channel);
			std::ifstream midiFile(destination / savedStream.SidecarPath, std::ios::binary);
			const auto exported = io::NativeMidiSidecar::FromStream(midiFile);
			ASSERT_TRUE(exported);
			ASSERT_EQ(2u, exported->Lanes.size());
			const auto expectedIdentity = exported->Lanes[0].TargetPluginId;
			EXPECT_TRUE(io::NativeMidiSidecar::ValidatePluginIdentity(expectedIdentity));
			EXPECT_FALSE(expectedIdentity.empty());
			if (caseIndex == 0u) EXPECT_EQ("saved-plugin-0", expectedIdentity);
			else EXPECT_EQ(0u, expectedIdentity.find("unavailable:"));
			EXPECT_EQ(lane.TargetScope, exported->Lanes[0].TargetScope);
			EXPECT_EQ(lane.TargetPluginIndex, exported->Lanes[0].TargetPluginIndex);
			EXPECT_EQ(lane.TargetLoopIndex, exported->Lanes[0].TargetLoopIndex);
			EXPECT_EQ(7u, exported->Lanes[0].TargetParameterIndex);
			ASSERT_EQ(2u, exported->Lanes[0].Points.size());
			EXPECT_DOUBLE_EQ(0.75, exported->Lanes[0].Points[1].Value);
			const auto& empty = exported->Lanes[1];
			EXPECT_EQ(io::JamFile::AutomationLane::MappingType::Cc, empty.Mapping);
			EXPECT_EQ(emptyLane.Channel, empty.Channel);
			EXPECT_EQ(emptyLane.Controller, empty.Controller);
			EXPECT_EQ(emptyLane.TargetScope, empty.TargetScope);
			EXPECT_EQ(emptyLane.TargetLoopIndex, empty.TargetLoopIndex);
			EXPECT_EQ(emptyLane.TargetPluginIndex, empty.TargetPluginIndex);
			EXPECT_EQ(restoredEmptyId, empty.TargetPluginId);
			EXPECT_TRUE(empty.Points.empty());
			// The old index now names a different plugin. Stable ID still prevents
			// resolution to that survivor after another load and save.
			auto replaced = saved->Stations[0];
			replaced.VstChain[0].Id = "replacement-plugin";
			auto reloaded = Station::FromFile(params, Station::GetMixerParams(params.Size,
				audio::MergeMixBehaviourParams{}), replaced, destination.wstring());
			ASSERT_TRUE(reloaded);
			LoopTake::MidiExportState captured;
			ASSERT_TRUE((*reloaded)->GetLoopTakeSnapshot().front()->SnapshotMidiForExport(captured));
			const auto& retained = captured.Streams.front().Loop.AutomationLanes[0];
			EXPECT_EQ(expectedIdentity, retained.SavedTarget.PluginId);
			EXPECT_EQ(nullptr, retained.TargetPlugin);
		}
	}
}

TEST(IoSessionExporter, RestoresLegacyMidiSessionMaterial)
{
    struct DirectoryCleanup
    {
        std::filesystem::path Path;
        ~DirectoryCleanup() { std::error_code error; std::filesystem::remove_all(Path, error); }
    } directory{IoSessionExporterTest::MakeDirectory()};
    io::NativeMidiSidecar::Stream sidecar;
    sidecar.LogicalLength = 100u;
    sidecar.AutomationGlobalSampleOrigin = 4294862704u;
    sidecar.Events = {{0u, 0x90u, 60u, 100u}, {50u, 0x80u, 60u, 0u}};
    {
        std::ofstream output(directory.Path / "notes.jammidi", std::ios::binary);
        ASSERT_TRUE(io::NativeMidiSidecar::ToStream(sidecar, output));
    }
    for (const std::string level : {"1", "1.00", "0", "-1", "-0.5"})
    {
        SCOPED_TRACE(level);
        // Legacy/user-normalized JSON can spell an integral level without a dot.
        const auto manifest = std::string(R"({"formatVersion":"0.3.0","name":"numeric-levels","transport":{"initialized":true,"masterLengthSamps":100,"quantiseSamps":25,"absoluteSamplePos":"0"},"stations":[{"name":"keys","masterLevel":)")
            + level + R"(,"takes":[{"name":"saved-take","masterLevel":)" + level
            + R"(,"busLevels":[],"loops":[],"midiPlayIndex":0,"midiPlayLength":100,"midiQuantTransportStart":"1127936","midiStreams":[{"sidecar":"notes.jammidi","channel":0,"device":"legacy-input","logicalLength":100,"automationGlobalSampleOrigin":"4294862704"}]}]}]})";
        auto jam = io::JamFile::FromStream(std::stringstream(manifest));
        ASSERT_TRUE(jam);
        ASSERT_EQ(1u, jam->Stations.size());
        const auto& descriptor = jam->Stations.front();
        ASSERT_EQ(1u, descriptor.LoopTakes.size());
        EXPECT_DOUBLE_EQ(std::stod(level), descriptor.MasterLevel);
        EXPECT_DOUBLE_EQ(std::stod(level), descriptor.LoopTakes.front().MasterLevel);
        StationParams params; params.Size = {136u, 300u};
        auto station = Station::FromFile(params, Station::GetMixerParams(params.Size, audio::MergeMixBehaviourParams{}), descriptor, directory.Path.wstring());
        ASSERT_TRUE(station);
        (*station)->CommitChanges();
        const auto takes = (*station)->GetLoopTakeSnapshot();
        ASSERT_EQ(1u, takes.size());
        ASSERT_EQ(1u, takes.front()->GetMidiLoops().size());
        EXPECT_EQ(2u, takes.front()->GetMidiLoops().front()->EventCount());
    }
    for (const auto& invalid : {io::Json::JsonValue(true), io::Json::JsonValue(std::string("1")),
        io::Json::JsonValue(std::numeric_limits<double>::infinity()), io::Json::JsonValue(std::numeric_limits<double>::quiet_NaN())})
    {
        io::Json::JsonPart object;
        object.KeyValues["name"] = std::string("invalid-level");
        object.KeyValues["masterLevel"] = invalid;
        EXPECT_FALSE(io::JamFile::Station::FromJson(object));
        EXPECT_FALSE(io::JamFile::LoopTake::FromJson(object));
    }
}

TEST(IoSessionExporter, SavesLegacyStationsWithUnidentifiedVstSlots)
{
	// Reserve an explicit identity that the first legacy station would otherwise
	// generate, then ensure both missing station and VST IDs remain unique.
	const auto legacy = R"({"name":"legacy","stations":[{"name":"keys-a","stationtype":0,"takes":[{"name":"shared","loops":[],"vst":[{"path":"missing-child.dll"},{"path":"missing-child-2.dll"}]}],"vst":[{"path":"missing-a.dll","bypass":false,"state":""}]},{"name":"keys-b","stationtype":0,"takes":[{"name":"shared","loops":[]}],"vst":[{"path":"missing-b.dll","bypass":false,"state":""}]},{"id":"legacy:station:0","name":"explicit","stationtype":0,"takes":[],"vst":[{"id":"station:1:vst:0","path":"missing-c.dll","bypass":false,"state":""}]}],"quantisesamps":1,"quantisation":"off"})";
	const auto jam = io::JamFile::FromStream(std::stringstream(legacy));
	ASSERT_TRUE(jam);
	const auto loaded = io::IoSessionLoader::Reconstruct(*jam, io::RigFile{}, L"");
	ASSERT_EQ(3u, loaded.Stations.size());
	const auto exported = IoSessionExporterTest::ExportManifest(loaded.Stations);
	ASSERT_TRUE(exported);
	ASSERT_EQ(3u, exported->Stations.size());
	ASSERT_EQ(1u, exported->Stations[0].VstChain.size());
	ASSERT_EQ(1u, exported->Stations[1].VstChain.size());
	EXPECT_EQ("legacy:station:0", exported->Stations[2].Id);
	EXPECT_NE("legacy:station:0", exported->Stations[0].Id);
	EXPECT_NE("legacy:station:0", exported->Stations[1].Id);
	EXPECT_NE(exported->Stations[0].VstChain[0].Id, exported->Stations[1].VstChain[0].Id);
	ASSERT_EQ(1u, exported->Stations[0].LoopTakes.size());
	ASSERT_EQ(1u, exported->Stations[1].LoopTakes.size());
	EXPECT_NE(exported->Stations[0].LoopTakes[0].Id, exported->Stations[1].LoopTakes[0].Id);
	const auto& childRack = exported->Stations[0].LoopTakes[0].VstChain;
	ASSERT_EQ(2u, childRack.size());
	EXPECT_EQ("missing-child.dll", childRack[0].Path);
	EXPECT_EQ("missing-child-2.dll", childRack[1].Path);
	EXPECT_FALSE(childRack[0].Id.empty());
	EXPECT_FALSE(childRack[1].Id.empty());
	EXPECT_NE(childRack[0].Id, childRack[1].Id);
	EXPECT_NE(childRack[0].Id, exported->Stations[0].VstChain[0].Id);
	EXPECT_EQ("station:1:vst:0", exported->Stations[2].VstChain[0].Id);
	EXPECT_NE("station:1:vst:0", exported->Stations[0].VstChain[0].Id);
}

TEST(IoSessionExporter, PreservesUnavailableActiveTemplateAcrossReloadsWithoutArmingStoredSettings)
{
	io::JamFile::VstEntry active;
	active.Id = "saved-active-slot";
	active.GroupId = "saved-active-group";
	active.Path = "missing-active-template.dll";
	active.State = io::JamFile::VstEntry::EncodeState({0x8Au});
	auto stored = active;
	stored.Id = "stored-template-slot";
	stored.State = io::JamFile::VstEntry::EncodeState({0x12u});

	io::JamFile jam{};
	jam.Version = io::JamFile::VERSION_V;
	jam.Name = "unavailable template";
	io::JamFile::Station station{};
	station.Name = "Keys";
	station.RackMode = io::JamFile::VstRackMode::NewRackPerLoop;
	station.ActiveRack = io::JamFile::VstRackGroup{5u, {active}};
	station.RackTemplate = std::vector{stored};
	jam.Stations = {station};

	for (unsigned int pass = 0u; pass < 2u; ++pass)
	{
		SCOPED_TRACE(pass);
		const auto loaded = io::IoSessionLoader::Reconstruct(jam, io::RigFile{}, L"");
		ASSERT_EQ(1u, loaded.Stations.size());
		auto jobs = loaded.Stations.front()->LiveRacks().TakeRackGroupJobs();
		ASSERT_EQ(1u, jobs.size());
		ASSERT_TRUE(jobs.front().VstRackLoad);
		jobs.front().VstRackLoad->Processors = {nullptr};
		EXPECT_FALSE(jobs.front().VstRackLoad->PrepareOnUiThread());
		loaded.Stations.front()->OnAction(jobs.front());
		EXPECT_TRUE(loaded.Stations.front()->LiveRacks().TakeRackGroupJobs().empty());

		const auto exported = IoSessionExporterTest::ExportManifest(loaded.Stations);
		ASSERT_TRUE(exported);
		ASSERT_EQ(1u, exported->Stations.size());
		const auto& saved = exported->Stations.front();
		ASSERT_TRUE(saved.ActiveRack);
		EXPECT_EQ(5u, saved.ActiveRack->Channel);
		ASSERT_EQ(1u, saved.ActiveRack->Entries.size());
		EXPECT_EQ(active.Id, saved.ActiveRack->Entries.front().Id);
		EXPECT_EQ(active.State, saved.ActiveRack->Entries.front().State);
		ASSERT_TRUE(saved.RackTemplate);
		ASSERT_EQ(1u, saved.RackTemplate->size());
		EXPECT_EQ(stored.State, saved.RackTemplate->front().State);
		jam = *exported;
	}
}

TEST(IoSessionExporter, RetainedParentMuteRoundTripsBeforeRestoredTakePublicationWithoutFlatteningChildFlags)
{
	for (const bool populated : {false,true})
	{
		auto station=IoSessionExporterTest::MakeStation("retained-session"); station->SetRetainedMuted(true);
		if (populated)
		{
			auto take=IoSessionExporterTest::MakeTake("parent-child-raw"); take->AddLoop(IoSessionExporterTest::MakeAudioLoop(64u,0u,0u)); take->CommitChanges(); station->AddTake(take); station->CommitChanges();
			ASSERT_TRUE(take->IsMuted()); ASSERT_EQ(1u,take->GetLoops().size()); EXPECT_FALSE(take->GetLoops().front()->GetTweakState() & base::Tweakable::TWEAKSTATE_MUTED);
		}
		Quantiser quantiser; quantiser.SetClock(std::make_shared<utils::Timer>());
		if (populated) quantiser.ApplyTiming({16u,64ul,4u,120.0f,4u},"retained parent export fixture"); audio::AudioStreamParams stream{}; stream.SampleRate=44100u; stream.NumOutputChannels=2u;
		io::UserConfig user{}; std::mutex mutex; const auto dir=IoSessionExporterTest::MakeDirectory();
		ASSERT_TRUE(io::IoSessionExporter::ExportSessionToDirectory({station},{},quantiser,io::JamFile::GlobalMidiQuantState::Off,0.0,user,stream,nullptr,mutex,nullptr,dir.wstring()));
		std::ifstream input(dir / "session.jam"); ASSERT_TRUE(input); std::stringstream contents; contents<<input.rdbuf(); auto saved=io::JamFile::FromStream(std::move(contents)); ASSERT_TRUE(saved); ASSERT_EQ(1u,saved->Stations.size());
		EXPECT_TRUE(saved->Stations[0].Muted);
		if (populated) { ASSERT_EQ(1u,saved->Stations[0].LoopTakes.size()); ASSERT_EQ(1u,saved->Stations[0].LoopTakes[0].Loops.size()); EXPECT_FALSE(saved->Stations[0].LoopTakes[0].Loops[0].Muted); }
		StationParams params; params.Size={200u,200u}; const auto restored=io::IoSessionLoader::ReconstructStation(params,Station::GetMixerParams(params.Size,audio::MergeMixBehaviourParams{}),saved->Stations[0],dir.wstring()); ASSERT_TRUE(restored);
		EXPECT_TRUE((*restored)->RetainedMuted()); EXPECT_TRUE((*restored)->AllTakesMuted());
		if (populated)
		{
			const auto takes=(*restored)->GetLoopTakeSnapshot(); ASSERT_EQ(1u,takes.size()); ASSERT_NE(nullptr,takes[0]);
			// The loader stages leaves until ordinary owner commit. Parent mute
			// must already be effective on both the take and the staged source.
			EXPECT_TRUE(takes[0]->IsMuted()); EXPECT_FALSE(takes[0]->GetTweakState() & base::Tweakable::TWEAKSTATE_MUTED);
			ASSERT_TRUE(takes[0]->HasRestorableLoopMaterial());
			const auto staged=takes[0]->FindStagedAudioLoopById(saved->Stations[0].LoopTakes[0].Loops[0].Id); ASSERT_NE(nullptr,staged);
			EXPECT_EQ(64u,staged->LoopLength()); EXPECT_TRUE(staged->IsMuted()); EXPECT_FALSE(staged->GetTweakState() & base::Tweakable::TWEAKSTATE_MUTED);
			takes[0]->CommitChanges(); (*restored)->CommitChanges();
			const auto committed=(*restored)->GetLoopTakeSnapshot(); ASSERT_EQ(1u,committed.size()); ASSERT_EQ(1u,committed[0]->GetLoops().size());
			EXPECT_EQ(staged,committed[0]->GetLoops().front()); EXPECT_TRUE(committed[0]->GetLoops().front()->IsMuted());
			EXPECT_FALSE(committed[0]->GetLoops().front()->GetTweakState() & base::Tweakable::TWEAKSTATE_MUTED);
		}
		input.close(); std::filesystem::remove_all(dir);
	}
}

class ChosenMasterDirectory
{
public:
    const std::filesystem::path Path=IoSessionExporterTest::MakeDirectory();
    ~ChosenMasterDirectory() { std::error_code ignored; std::filesystem::remove_all(Path,ignored); }
};

class ReloadMuteTest : public ::testing::Test
{
protected:
	ChosenMasterDirectory Directory;
	std::shared_ptr<Station> Bus = IoSessionExporterTest::MakeStation("saved mix");

	std::shared_ptr<LoopTake> AddTake(const std::string& id, bool audio = false)
	{
		auto take = IoSessionExporterTest::MakeTake(id);
		LoopTake::MidiExportState state;
		state.LoopLengthSamps = 256u;
		auto& stream = state.Streams.emplace_back();
		stream.Loop.LoopLengthSamps = 256u;
		stream.Loop.EventCount = 2u;
		stream.Loop.Events[0] = MidiEvent::MakeNoteOn(8u, 0u, 60u, 100u);
		stream.Loop.Events[1] = MidiEvent::MakeNoteOff(24u, 0u, 60u);
		EXPECT_TRUE(take->RestoreMidiFromExport(state));
		if (audio)
			for (auto channel : {0u, 1u})
				take->AddLoop(IoSessionExporterTest::MakeAudioLoop(256u, channel, 0u, 0.002f));
		Bus->AddTake(take);
		Bus->CommitChanges();
		return take;
	}

	std::optional<io::JamFile> Save(const engine::PerformanceGroups* groups = nullptr)
	{
		Quantiser grid;
		grid.SetClock(std::make_shared<utils::Timer>());
		grid.ApplyTiming({64u, 256ul, 4u, 120.0f, 4u}, "mute reload");
		audio::AudioStreamParams stream{};
		stream.SampleRate = 44100u;
		stream.NumOutputChannels = 2u;
		std::mutex mutex;
		if (!io::IoSessionExporter::ExportSessionToDirectory({Bus}, {}, grid,
			io::JamFile::GlobalMidiQuantState::Off, 0.0, {}, stream, nullptr, mutex, nullptr,
			Directory.Path.wstring(), groups)) return {};
		std::ifstream input(Directory.Path / "session.jam");
		std::stringstream json;
		json << input.rdbuf();
		return io::JamFile::FromStream(std::move(json));
	}

	void Reopen(const io::JamFile& jam)
	{
		auto session = io::IoSessionLoader::Reconstruct(jam, {}, Directory.Path.wstring());
		ASSERT_EQ(1u, session.Stations.size());
		Bus = session.Stations.front();
		Bus->SetupBuffers(64u);
		Bus->SetNumDacChannels(2u);
		Bus->CommitChanges();
	}

	static bool HasNotes(const std::shared_ptr<LoopTake>& take)
	{
		test::MidiLoopCapturingOutputSink sink;
		take->ReadMidiBlock(0u, 64u, sink);
		return std::ranges::any_of(sink.events, [](const auto& note) { return note.event.IsNoteOn(); });
	}
};

TEST_F(ReloadMuteTest, GroupAndDirectFlagsSurviveParentUnmute)
{
	const auto mixed = AddTake("mixed", true);
	const auto midi = AddTake("keys");
	midi->Mute();
	engine::GroupMuteApplication application;
	application.Takes.push_back({mixed, true});
	application.Loops.push_back({mixed->GetLoops()[1], true, mixed});
	application.ApplyAudio();
	engine::PerformanceGroups groups;
	groups.Mute.Store(3u, engine::PerformanceGroupService::CaptureMuteConfiguration({Bus}));
	Bus->SetRetainedMuted(true);
	const auto saved = Save(&groups);
	ASSERT_TRUE(saved);
	EXPECT_EQ(2u, saved->MuteActiveGroup);
	ASSERT_TRUE(saved->MuteGroups[2]);
	EXPECT_FALSE(saved->MuteGroups[2]->Targets.front().Muted);
	ASSERT_NO_FATAL_FAILURE(Reopen(*saved));
	const auto takes = Bus->GetLoopTakeSnapshot();
	ASSERT_EQ(2u, takes.size());
	EXPECT_TRUE(Bus->RetainedMuted());
	EXPECT_FALSE(HasNotes(takes[1]));
	Bus->SetRetainedMuted(false);
	EXPECT_FALSE(HasNotes(takes[0]));
	EXPECT_FALSE(HasNotes(takes[1]));
	ASSERT_EQ(2u, takes[0]->GetLoops().size());
	EXPECT_FALSE(takes[0]->GetLoops()[0]->IsMuted());
	EXPECT_TRUE(takes[0]->GetLoops()[1]->IsMuted());
	const auto first = test::station_midi::RenderStationAudioBlock(Bus, 0u, 64u);
	EXPECT_TRUE(std::ranges::all_of(first, [](float value) { return value == 0.f; }));
}

class ReplacementReloadTest : public ReloadMuteTest, public testing::WithParamInterface<bool> {};

TEST_P(ReplacementReloadTest, CompletedClaimsAndAuditionSurviveWithoutRigUntilLastDitch)
{
	const auto source = AddTake("source", true);
	AddTake("replacement")->AcquireReplacementSourceMute(source);
	AddTake("second")->AcquireReplacementSourceMute(source);
	source->GetLoops()[1]->Mute();
	const bool audition = GetParam();
	if (audition) ASSERT_TRUE(source->AllowReplacementPlayback());
	const auto saved = Save();
	ASSERT_TRUE(saved);
	ASSERT_NO_FATAL_FAILURE(Reopen(*saved));
	const auto takes = Bus->GetLoopTakeSnapshot();
	ASSERT_EQ(3u, takes.size());
	ASSERT_EQ(2u, takes[0]->GetLoops().size());
	EXPECT_EQ(audition, HasNotes(takes[0]));
	EXPECT_EQ(!audition, takes[0]->IsReplacementMuted());
	EXPECT_EQ("source", takes[1]->SourceId());
	const auto first = test::station_midi::RenderStationBlock(Bus, 0u, 64u);
	const auto audible = [](float value) { return value != 0.f; };
	EXPECT_EQ(audition, std::ranges::any_of(first->ChannelSamples(0u), audible));
	EXPECT_FALSE(std::ranges::any_of(first->ChannelSamples(1u), audible));
	ASSERT_TRUE(Bus->DitchTake(takes[1]));
	EXPECT_EQ(!audition, takes[0]->IsReplacementMuted());
	takes[0]->SetGroupMutedAudio(true);
	ASSERT_TRUE(Bus->DitchTake(takes[2]));
	EXPECT_FALSE(takes[0]->IsSourceMuted());
	EXPECT_TRUE(takes[0]->IsMuted());
	EXPECT_FALSE(takes[0]->GetLoops()[0]->IsMuted());
	EXPECT_TRUE(takes[0]->GetLoops()[1]->IsMuted());
}

INSTANTIATE_TEST_SUITE_P(SourcePlayback, ReplacementReloadTest, testing::Bool());

TEST_F(ReloadMuteTest, LeafAuditionSurvivesAndMissingSourceDoesNotCreateAClaim)
{
	const auto source = AddTake("source", true);
	AddTake("replacement")->AcquireReplacementSourceMute(source);
	ASSERT_TRUE(source->GetLoops()[0]->AllowReplacementPlayback());
	auto saved = Save();
	ASSERT_TRUE(saved);
	ASSERT_NO_FATAL_FAILURE(Reopen(*saved));
	const auto takes = Bus->GetLoopTakeSnapshot();
	ASSERT_EQ(2u, takes.size());
	EXPECT_TRUE(takes[0]->IsReplacementMuted());
	EXPECT_FALSE(takes[0]->GetLoops().at(0)->IsMuted());
	EXPECT_TRUE(takes[0]->GetLoops().at(1)->IsMuted());
	saved->Stations[0].LoopTakes[1].ReplacementSourceTakeId = "missing";
	ASSERT_NO_FATAL_FAILURE(Reopen(*saved));
	EXPECT_FALSE(Bus->GetLoopTakes().at(0)->IsMuted());
	EXPECT_TRUE(Bus->GetLoopTakes().at(1)->SourceId().empty());
}

TEST_F(ReloadMuteTest, LegacyHistoryAloneDoesNotSuppressSource)
{
	const auto jam = io::JamFile::FromStream(std::stringstream(R"({
		"formatVersion":"0.3.0","name":"legacy","transport":{"initialized":false},
		"stations":[{"name":"old","takes":[{"name":"source"},{"name":"replacement"}]}],
		"triggerHistories":[{"triggerId":"old-key","takes":[
			{"sourceType":1,"sourceTakeId":"source","targetTakeId":"replacement"}]}]})"));
	ASSERT_TRUE(jam);
	ASSERT_EQ(1u, jam->TriggerHistories.size());
	ASSERT_NO_FATAL_FAILURE(Reopen(*jam));
	EXPECT_FALSE(Bus->GetLoopTakes().at(0)->IsMuted());
	EXPECT_TRUE(Bus->GetLoopTakes().at(1)->SourceId().empty());
}

TEST(IoSessionExporter, ChosenMidiTakeAudioTakeAndLeafRoundTripBeforePublicationWithoutChangingSavedClock)
{
    for(unsigned int kind=0u;kind<3u;++kind)
    {
        SCOPED_TRACE(kind);
        auto station=IoSessionExporterTest::MakeStation("Chosen source");
        auto take=IoSessionExporterTest::MakeTake("chosen-take");
        take->Record({},station->Name(),{0u},{""});
        if(kind) take->AddLoop(IoSessionExporterTest::MakeAudioLoop(48000u,0u,123u));
        take->CommitChanges(); take->Play(0u,48000u,0u); station->AddTake(take); station->CommitChanges();
        auto clock=std::make_shared<utils::Timer>(); Quantiser quantiser; quantiser.SetClock(clock);
        quantiser.ApplyTiming({12000u,48000ul,4u,240.0f,4u},"chosen export fixture");
        const std::shared_ptr<base::GuiElement> target=kind==2u ? std::static_pointer_cast<base::GuiElement>(take->GetLoops().front()) : take;
        ASSERT_EQ(Quantiser::MasterOutcome::Accepted,quantiser.SetMasterFromTarget(target,kind==2u ? base::DEPTH_LOOP : base::DEPTH_LOOPTAKE,{station},48000u,io::UserConfig{},true).Outcome);
        const auto chosen=quantiser.ExportChosenMasterReference({station}); ASSERT_TRUE(chosen);
        EXPECT_EQ(kind==2u,chosen->AudioLoopId.has_value());
        ChosenMasterDirectory directory; audio::AudioStreamParams stream{}; stream.SampleRate=48000u; stream.NumOutputChannels=2u; std::mutex mutex;
        ASSERT_TRUE(io::IoSessionExporter::ExportSessionToDirectory({station},{},quantiser,io::JamFile::GlobalMidiQuantState::Off,0.0,io::UserConfig{},stream,nullptr,mutex,nullptr,directory.Path.wstring()));
        std::ifstream file(directory.Path/"session.jam"); ASSERT_TRUE(file); std::stringstream bytes; bytes<<file.rdbuf();
        const auto saved=io::JamFile::FromStream(std::move(bytes)); ASSERT_TRUE(saved); ASSERT_TRUE(saved->ChosenMaster);
        auto loaded=io::IoSessionLoader::Reconstruct(*saved,io::RigFile{},directory.Path.wstring()); ASSERT_EQ(1u,loaded.Stations.size());
        const auto takes=loaded.Stations[0]->GetLoopTakeSnapshot(); ASSERT_EQ(1u,takes.size());
        auto restoredClock=std::make_shared<utils::Timer>(); restoredClock->SetQuantisation(12000u,utils::Timer::QUANTISE_POWER); restoredClock->SetSeedSourceLength(96000u); ASSERT_TRUE(restoredClock->InitialiseAbsoluteSamplePos(777u));
        ASSERT_EQ(96000ul,restoredClock->SeedSourceLength()); ASSERT_EQ(777u,restoredClock->AbsoluteSamplePos());
        Quantiser restored; restored.SetClock(restoredClock);
        restored.RestoreChosenMasterReference(saved->ChosenMaster,saved->MasterAudioLoopId,loaded.Stations,48000u);
        auto reference=restored.ExportChosenMasterReference(loaded.Stations); ASSERT_TRUE(reference); EXPECT_EQ(kind==2u,reference->AudioLoopId.has_value());
        EXPECT_EQ(96000ul,restoredClock->SeedSourceLength()); EXPECT_EQ(777u,restoredClock->AbsoluteSamplePos());
        takes[0]->CommitChanges(); loaded.Stations[0]->CommitChanges();
        ASSERT_TRUE(restored.ExportChosenMasterReference(loaded.Stations));
        auto invalid=*saved->ChosenMaster; invalid.TakeId="missing";
        restored.RestoreChosenMasterReference(invalid,saved->MasterAudioLoopId,loaded.Stations,48000u);
        restored.AdoptRecordedMaster(loaded.Stations); EXPECT_FALSE(restored.ExportChosenMasterReference(loaded.Stations));
        EXPECT_EQ(96000ul,restoredClock->SeedSourceLength()); EXPECT_EQ(777u,restoredClock->AbsoluteSamplePos());
        restored.RestoreChosenMasterReference(std::nullopt,saved->MasterAudioLoopId,loaded.Stations,48000u);
        EXPECT_EQ(kind!=0u,restored.ExportChosenMasterReference(loaded.Stations).has_value());
        restored.RestoreChosenMasterReference(std::nullopt,"",loaded.Stations,48000u);
        restored.AdoptRecordedMaster(loaded.Stations); EXPECT_FALSE(restored.ExportChosenMasterReference(loaded.Stations));
        EXPECT_EQ(96000ul,restoredClock->SeedSourceLength());
    }
}

TEST(IoSessionExporter, PendingMasterRejectsCaptureBeforeWritingManifestOrAssets)
{
    auto station=IoSessionExporterTest::MakeStation("Pending source"); auto take=IoSessionExporterTest::MakeTake("pending-save");
    take->Record({},station->Name(),{0u},{""}); take->Play(0u,48000u,0u); station->AddTake(take); station->CommitChanges();
    Quantiser quantiser; quantiser.SetClock(std::make_shared<utils::Timer>());
    quantiser.SetLocalMasterTimingPublisher([](const auto&,auto,const auto*,const auto*) { return 7u; });
    ASSERT_EQ(Quantiser::MasterOutcome::Applying,quantiser.SetMasterFromTarget(take,base::DEPTH_LOOPTAKE,{station},48000u,io::UserConfig{},true).Outcome);
    ChosenMasterDirectory directory; audio::AudioStreamParams stream{}; stream.SampleRate=48000u; std::mutex mutex;
    EXPECT_FALSE(io::IoSessionExporter::ExportSessionToDirectory({station},{},quantiser,io::JamFile::GlobalMidiQuantState::Off,0.0,io::UserConfig{},stream,nullptr,mutex,nullptr,directory.Path.wstring()));
    EXPECT_TRUE(std::filesystem::is_empty(directory.Path)); EXPECT_TRUE(quantiser.LocalMasterTimingPending());
}


TEST(IoSessionExporter, ChildMidiRoutingExportsAndRestoresIndependentLocalState)
{
	ChosenMasterDirectory directory;
	auto station = IoSessionExporterTest::MakeStation("routing");
	auto take = IoSessionExporterTest::MakeTake("child-routing");
	auto loop = IoSessionExporterTest::MakeAudioLoop(64u, 0u, 0u, 0.01f);
	const std::vector<int> all{1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
	EXPECT_EQ(all, take->AllowedMidiChannels());
	EXPECT_EQ(all, loop->AllowedMidiChannels());
	station->SetAllowedMidiChannels({4,5});
	std::array<midi::MidiChannelRoute,16> takeRoutes{};
	takeRoutes[1].PluginIds = {"unavailable-take"};
	take->RestoreMidiRouting({2,3}, takeRoutes);
	std::array<midi::MidiChannelRoute,16> loopRoutes{};
	loopRoutes[5].PluginIds = {"unavailable-loop"};
	loop->RestoreMidiRouting({1,6}, loopRoutes);
	take->AddLoop(loop);
	take->CommitChanges();
	station->AddTake(take);
	station->CommitChanges();
	Quantiser quantiser;
	quantiser.SetClock(std::make_shared<utils::Timer>());
	quantiser.ApplyTiming({16u,64ul,4u,120.0f,4u}, "child routing persistence fixture");
	audio::AudioStreamParams stream{};
	stream.SampleRate = 48000u;
	std::mutex mutex;
	ASSERT_TRUE(io::IoSessionExporter::ExportSessionToDirectory({station}, {}, quantiser,
		io::JamFile::GlobalMidiQuantState::Off, 0.0, {}, stream, nullptr, mutex, nullptr, directory.Path.wstring()));
	std::ifstream manifest(directory.Path / "session.jam");
	std::stringstream contents;
	contents << manifest.rdbuf();
	auto saved = io::JamFile::FromStream(std::move(contents));
	ASSERT_TRUE(saved);
	auto& savedTake = saved->Stations.at(0).LoopTakes.at(0);
	ASSERT_EQ(1u, savedTake.Loops.size());
	EXPECT_EQ(std::vector<int>({2,3}), savedTake.AllowedMidiChannels);
	EXPECT_EQ(std::vector<int>({1,6}), savedTake.Loops[0].AllowedMidiChannels);
	EXPECT_EQ(takeRoutes, savedTake.MidiChannelRoutes);
	EXPECT_EQ(loopRoutes, savedTake.Loops[0].MidiChannelRoutes);
	for (const bool disabled : {false, true})
	{
		if (disabled)
		{
			savedTake.AllowedMidiChannels.clear();
			savedTake.Loops[0].AllowedMidiChannels.clear();
		}
		const auto restored = io::IoSessionLoader::Reconstruct(*saved, io::RigFile{}, directory.Path.wstring());
		ASSERT_EQ(1u, restored.Stations.size());
		const auto takes = restored.Stations[0]->GetLoopTakeSnapshot();
		ASSERT_EQ(1u, takes.size());
		// Reconstruction stages audio leaves until their ordinary owner commit.
		// Local routing must already be restored before that publication.
		const auto staged = takes[0]->FindStagedAudioLoopById(savedTake.Loops[0].Id);
		ASSERT_NE(nullptr, staged);
		EXPECT_EQ(disabled ? std::vector<int>{} : std::vector<int>({2,3}), takes[0]->AllowedMidiChannels());
		EXPECT_EQ(disabled ? std::vector<int>{} : std::vector<int>({1,6}), staged->AllowedMidiChannels());
		EXPECT_EQ(takeRoutes, takes[0]->MidiChannelRoutes());
		EXPECT_EQ(loopRoutes, staged->MidiChannelRoutes());
		takes[0]->CommitChanges();
		restored.Stations[0]->CommitChanges();
		ASSERT_EQ(1u, takes[0]->GetLoops().size());
		EXPECT_EQ(staged, takes[0]->GetLoops()[0]);
		EXPECT_EQ(loopRoutes, takes[0]->GetLoops()[0]->MidiChannelRoutes());
	}
}

TEST(IoSessionExporter, PreparedLoadKeepsDecodedMediaAndCompactsMissingLoopRoutes)
{
	ChosenMasterDirectory directory;
	io::JamFile jam;
	auto& station = jam.Stations.emplace_back();
	station.Name = "Prepared load";
	auto& savedTake = station.LoopTakes.emplace_back();
	savedTake.Name = "Mixed material";
	savedTake.HasAudioRoutes = true;
	savedTake.AudioRoutes = {{0u}, {3u}};
	savedTake.BusLevels = {0.25, 0.75};
	io::JamFile::Loop savedLoop{};
	savedLoop.Length = 64u;
	savedLoop.Mix.Mix = io::JamFile::LoopMix::MIX_WIRE;
	savedLoop.Level = 1.0;
	savedLoop.Speed = 1.0;
	savedLoop.Name = "missing.wav";
	savedLoop.VstChain.push_back({"unavailable.dll"});
	savedTake.Loops.push_back(savedLoop);
	savedLoop.VstChain.clear();
	savedLoop.Id = "surviving-loop";
	savedLoop.Name = "kept.wav";
	savedTake.Loops.push_back(savedLoop);

	const auto wavPath = directory.Path / "kept.wav";
	ASSERT_TRUE(io::WavReadWriter().Write(wavPath.wstring(), std::vector<float>(64u, 0.25f), 64u, 48000u));
	const auto midiPath = directory.Path / "kept.jammidi";
	io::NativeMidiSidecar::Stream notes;
	notes.LogicalLength = 64u;
	notes.Events = {{0u, 0x90u, 60u, 100u}, {32u, 0x80u, 60u, 0u}};
	{
		std::ofstream file(midiPath, std::ios::binary);
		ASSERT_TRUE(io::NativeMidiSidecar::ToStream(notes, file));
	}
	savedTake.MidiPlayLength = 64u;
	savedTake.MidiStreams.push_back({"missing.jammidi", 0u, "test", 64u, 0u});
	savedTake.MidiStreams.push_back({"kept.jammidi", 0u, "test", 64u, 0u});

	auto prepared = io::IoSessionLoader::PrepareMedia(jam, directory.Path.wstring());
	ASSERT_TRUE(std::filesystem::remove(wavPath));
	ASSERT_TRUE(std::filesystem::remove(midiPath));
	const auto restored = io::IoSessionLoader::Reconstruct(jam, {}, directory.Path.wstring(), &prepared);
	EXPECT_EQ(1u, restored.Skipped.AudioLoops);
	EXPECT_EQ(1u, restored.Skipped.MidiStreams);
	EXPECT_EQ(1u, restored.Skipped.VstPlugins);
	ASSERT_EQ(1u, restored.Stations.size());
	const auto takes = restored.Stations.front()->GetLoopTakeSnapshot();
	ASSERT_EQ(1u, takes.size());
	takes.front()->CommitChanges();
	ASSERT_EQ(1u, takes.front()->GetLoops().size());
	EXPECT_EQ("surviving-loop", takes.front()->GetLoops().front()->Id());
	EXPECT_EQ(std::vector<std::vector<unsigned long>>({{3u}}), takes.front()->SnapshotAudioRoutesForExport());
	EXPECT_EQ(std::vector<double>({0.75}), takes.front()->BusLevelsForExport());
	const auto streams = takes.front()->GetMidiLoopSnapshot();
	ASSERT_EQ(1u, streams.size());
	EXPECT_EQ(2u, streams.front()->EventCount());

	auto missing = io::IoSessionLoader::PrepareMedia(jam, directory.Path.wstring());
	const auto empty = io::IoSessionLoader::Reconstruct(jam, {}, directory.Path.wstring(), &missing);
	EXPECT_EQ(2u, empty.Skipped.AudioLoops);
	EXPECT_EQ(2u, empty.Skipped.MidiStreams);
	EXPECT_EQ(1u, empty.Skipped.VstPlugins);
	ASSERT_EQ(1u, empty.Stations.size());
	EXPECT_TRUE(empty.Stations.front()->GetLoopTakeSnapshot().empty());
}

TEST(IoSessionExporter, PreparedLoadSharesOneBudgetAcrossWavAndMidi)
{
	ChosenMasterDirectory directory;
	io::JamFile jam;
	auto& station = jam.Stations.emplace_back();
	auto& take = station.LoopTakes.emplace_back();
	const std::vector<float> samples(64u, 0.25f);
	for (const auto* name : {"first.wav", "second.wav"})
	{
		auto& loop = take.Loops.emplace_back();
		loop.Name = name;
		loop.Length = static_cast<unsigned long>(samples.size());
		ASSERT_TRUE(io::WavReadWriter().Write((directory.Path / name).wstring(), samples, loop.Length, 48000u));
	}
	io::NativeMidiSidecar::Stream notes;
	notes.LogicalLength = 64u;
	notes.Events = {{0u, 0x90u, 60u, 100u}};
	take.MidiStreams.push_back({"notes.jammidi", 0u, "test", 64u, 0u});
	{
		std::ofstream file(directory.Path / "notes.jammidi", std::ios::binary);
		ASSERT_TRUE(io::NativeMidiSidecar::ToStream(notes, file));
	}

	using Loader = io::IoSessionLoader;
	const auto wavBytes = samples.size() * sizeof(float);
	EXPECT_THROW(Loader::PrepareMedia(jam, directory.Path.wstring(), {}, {}, {}, wavBytes),
		Loader::PreparedMediaBudgetExceeded);
	EXPECT_THROW(Loader::PrepareMedia(jam, directory.Path.wstring(), {}, {}, {}, 2u * wavBytes),
		Loader::PreparedMediaBudgetExceeded);

	const auto prepared = Loader::PrepareMedia(jam, directory.Path.wstring(), {}, {}, {},
		2u * wavBytes + sizeof(io::NativeMidiSidecar::Event));
	const auto& media = prepared.Stations.at(0).at(0);
	ASSERT_TRUE(media.Audio.at(0));
	ASSERT_TRUE(media.Audio.at(1));
	ASSERT_TRUE(media.Midi.at(0));
}

TEST(IoSessionExporter, VstRecoveryOnlyPromptsForManualAndFailedMatches)
{
	using Loader = io::IoSessionLoader;
	Loader::VstRecovery recovery;
	int prompts = 0;
	const auto resolve = [&](const Loader::AssetIssue&) -> std::optional<std::wstring> {
		if (++prompts == 1) return L"moved/renamed.dll";
		return std::nullopt;
	};
	const auto restore = [&](const char* name) {
		return recovery.TryRestore({Loader::AssetKind::Vst, "rack", name, "missing"}, resolve,
			[](const std::filesystem::path& path) {
				return path == L"moved/renamed.dll" || path == L"moved/synth.vst3";
			});
	};
	ASSERT_TRUE(restore("old/first.dll"));
	EXPECT_TRUE(restore("old/synth.vst3"));
	EXPECT_EQ(1, prompts);
	EXPECT_FALSE(restore("old/synth.dll"));
	EXPECT_EQ(2, prompts);
}

TEST(IoSessionExporter, PreparedLoadRetriesInvalidLocateAndFindsExactMediaSiblings)
{
	ChosenMasterDirectory directory;
	const auto located = directory.Path / "moved";
	ASSERT_TRUE(std::filesystem::create_directory(located));
	const auto wrongRate = directory.Path / "wrong-rate.wav";
	const auto locatedWav = located / "renamed.wav";
	const auto sibling = located / "sibling.jammidi";
	const std::vector<float> samples(64u, 0.25f);
	ASSERT_TRUE(io::WavReadWriter().Write(wrongRate.wstring(), samples, 64u, 44100u));
	ASSERT_TRUE(io::WavReadWriter().Write(locatedWav.wstring(), samples, 64u, 48000u));
	io::NativeMidiSidecar::Stream notes;
	notes.LogicalLength = 64u;
	{
		std::ofstream file(sibling, std::ios::binary);
		ASSERT_TRUE(io::NativeMidiSidecar::ToStream(notes, file));
	}
	io::JamFile jam;
	auto& station = jam.Stations.emplace_back();
	station.Name = "station";
	auto& take = station.LoopTakes.emplace_back();
	take.Name = "take";
	auto& loop = take.Loops.emplace_back();
	loop.Name = "original.wav";
	loop.Length = 64u;
	loop.Speed = 1.0;
	loop.Level = 1.0;
	take.MidiStreams.push_back({"sibling.jammidi", 0u, "test", 64u, 0u});
	take.MidiStreams.push_back({"missing.jammidi", 1u, "test", 64u, 0u});
	io::JamFile::VstEntry captured;
	captured.Id = "captured-instrument";
	captured.Path = "missing-captured.dll";
	take.MidiStreams.back().Rack = io::JamFile::MidiStreamRack{{captured}, captured.Id};
	std::vector<io::IoSessionLoader::AssetKind> prompts;
	auto prepared = io::IoSessionLoader::PrepareMedia(jam, directory.Path.wstring(), {},
		[&](const io::IoSessionLoader::AssetIssue& issue) -> std::optional<std::wstring> {
			prompts.push_back(issue.Kind);
			if (prompts.size() == 1u) return wrongRate.wstring();
			if (prompts.size() == 2u) return locatedWav.wstring();
			return std::nullopt;
		}, 48000u);
	using Kind = io::IoSessionLoader::AssetKind;
	EXPECT_EQ((std::vector<Kind>{Kind::Wav, Kind::Wav, Kind::Midi}), prompts);
	const auto restored = io::IoSessionLoader::Reconstruct(jam, {}, directory.Path.wstring(), &prepared,
		[](const auto&) -> std::optional<std::wstring> {
			ADD_FAILURE() << "A rack belonging to unavailable recorded media must not prompt.";
			return std::nullopt;
		});
	EXPECT_EQ(1u, restored.Recovered.AudioLoops);
	EXPECT_EQ(1u, restored.Recovered.MidiStreams);
	EXPECT_EQ(1u, restored.Skipped.MidiStreams);
	EXPECT_EQ(1u, restored.Skipped.VstPlugins);
	EXPECT_EQ("original.wav", jam.Stations[0].LoopTakes[0].Loops[0].Name);
}
