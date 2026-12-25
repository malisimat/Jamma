#include "gtest/gtest.h"
#include "../vst/InertVstPlugin.h"
#include "../engine/StationMidiInstrumentTestSupport.h"
#include "../../TestPaths.h"

#include <algorithm>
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
#include "io/ReaperProjectExporter.h"
#include "io/ReaperTimeline.h"
#include "io/ProjectCapture.h"
#include "io/IoSessionLoader.h"
#include "io/JamFile.h"
#include "io/NativeMidiSidecar.h"
#include "vst/RackMove.h"
#include "vst/Vst3StateBlob.h"
#include "utils/StringUtils.h"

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
	static std::shared_ptr<Station> MakeStation(const std::string& name, unsigned int fade = constants::DefaultFadeSamps)
	{
		StationParams params;
		params.FadeSamps = fade;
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

		loop->Record();
		std::vector<float> samples(constants::MaxLoopFadeSamps + length, 0.0f);
		for (unsigned long sample = 0ul; sample < length; ++sample)
			samples[constants::MaxLoopFadeSamps + sample] = static_cast<float>(sample + 1ul) * amplitudeScale;
		AudioWriteRequest request;
		request.samples = samples.data();
		request.numSamps = static_cast<unsigned int>(samples.size());
		request.stride = 1u;
		request.fadeCurrent = 0.0f;
		request.fadeNew = 1.0f;
		request.source = Audible::AUDIOSOURCE_ADC;
		loop->OnBlockWrite(request, 0);
		loop->EndWrite(static_cast<unsigned int>(samples.size()), true);
		loop->Play(constants::MaxLoopFadeSamps, length, false);
		loop->SetBodyPlayIndex(bodyPlayIndex);
		return loop;
	}

	static std::filesystem::path MakeDirectory()
	{
		const auto dir = TestPaths::FixtureDirectory() / ("jamma-export-roundtrip-" + utils::GetGuid());
		if (!std::filesystem::create_directory(dir)) throw std::runtime_error("Cannot reserve an export test directory");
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

class ReaperExportTest : public testing::Test
{
protected:
	io::ProjectSnapshot Project;
	std::filesystem::path Directory;

	void SetUp() override
	{
		Directory = IoSessionExporterTest::MakeDirectory();
		Project.Name = L"CON";
		Project.SampleRate = 48000;
		Project.MasterLength = 96000;
		Project.Beats = 4;
		Project.Rate = Project.MasterRecordingRate = 0.5;
		Project.MasterPhase = 100.25;
		auto& station = Project.Stations.emplace_back();
		station.Name = "Keys\"\n<TRACK";
		station.Sends = {{0, 0}, {1, 1}};
		auto& take = station.Takes.emplace_back();
		take.Name = "First";
		take.RecordingRate = 0.5;
		take.Sends = {{0, 0, 0.5}, {1, 1}};
		auto& audio = take.Leaves.emplace_back();
		audio.Name = "Left";
		audio.Length = Project.MasterLength;
		audio.Phase = 24100.25;
		audio.Sends = {{0, 0, 0.5}};
		audio.Samples.resize(audio.Length);
		audio.Samples[36000] = 0.5f;
	}

	void TearDown() override { std::filesystem::remove_all(Directory); }

	void AddMidi()
	{
		auto& stream = Project.Stations[0].Takes[0].Leaves.emplace_back();
		stream.Midi = true;
		stream.Name = "Controller";
		stream.Length = 144000;
		stream.Phase = 12100.25;
		stream.Events = { MidiEvent::MakeNoteOn(0, 2, 60, 83), MidiEvent::MakeNoteOff(6000, 2, 60, 8),
			{12000, 0xb2, 11, 92}, MidiEvent::MakeNoteOn(72000, 2, 60, 83), MidiEvent::MakeNoteOff(144000, 2, 60) };
	}

	static std::string Read(const std::filesystem::path& path)
	{
		std::ifstream file(path);
		return {std::istreambuf_iterator<char>(file), {}};
	}

	static void CheckTransport(const std::string& rpp, double seconds)
	{
		const auto cursor = rpp.find("\nCURSOR ");
		ASSERT_NE(cursor, std::string::npos);
		EXPECT_DOUBLE_EQ(seconds, std::stod(rpp.substr(cursor + 8)));
		const auto marker = rpp.find("\nMARKER ");
		ASSERT_NE(marker, std::string::npos);
		EXPECT_DOUBLE_EQ(seconds, std::stod(rpp.substr(marker + 10)));
		EXPECT_EQ(rpp.find("\nMARKER ", marker + 1), std::string::npos);
	}
};

TEST_F(ReaperExportTest, DryHalfRateProjectUsesLogicalBodyAndRelativeMedia)
{
	const auto exported = io::ReaperProjectExporter{}.Export(Project, Directory);
	ASSERT_FALSE(exported.Path.empty()) << exported.Error;
	EXPECT_EQ(L"_CON.rpp", exported.Path.filename().wstring());
	const auto rpp = Read(exported.Path);
	EXPECT_NE(rpp.find("PLAYRATE 0.5 0"), std::string::npos);
	EXPECT_NE(rpp.find("PLAYRATE 2 0 0"), std::string::npos);
	EXPECT_NE(rpp.find("TEMPO 240 4 4"), std::string::npos);
	EXPECT_NE(rpp.find("SOFFS 0.5\n"), std::string::npos);
	EXPECT_NE(rpp.find("LENGTH 30\n"), std::string::npos);
	CheckTransport(rpp, 100.25 * 0.5 / 48000);
	EXPECT_NE(rpp.find("FILE \"Media/Loop-1.wav\""), std::string::npos);
	EXPECT_NE(rpp.find("Keys' <TRACK"), std::string::npos);
	EXPECT_EQ(std::filesystem::file_size(exported.Path.parent_path() / "Media/Loop-1.wav"), 94 + 96000 * sizeof(float));
}

TEST_F(ReaperExportTest, UnequalMutedSiblingsRetainFractionalPhaseAndMixedRateCycle)
{
	auto& take = Project.Stations.front().Takes.front();
	auto right = take.Leaves.front();
	right.Muted = true;
	right.Length = 64000;
	right.Samples.resize(right.Length);
	right.Phase = 99.75;
	take.Leaves.push_back(std::move(right));
	AddMidi();
	auto time = io::ReaperTimeline::Calculate(Project);
	EXPECT_DOUBLE_EQ(6, time.Cycle.value());
	EXPECT_DOUBLE_EQ(63999.5 / 48000, time.Items[1].Offset);
	EXPECT_DOUBLE_EQ(0.125, time.Items[2].Offset);
	Project.Stations.front().Takes.push_back(take);
	Project.Stations.front().Takes.back().RecordingRate = 0.75;
	time = io::ReaperTimeline::Calculate(Project);
	EXPECT_DOUBLE_EQ(18, time.Cycle.value());
	EXPECT_DOUBLE_EQ(1 / 0.75, time.Items[3].Rate);
	Project.Stations.front().Takes.back().RecordingRate = 0.7500000001;
	time = io::ReaperTimeline::Calculate(Project);
	EXPECT_TRUE(time.Approximate);
	EXPECT_DOUBLE_EQ(1 / 0.7500000001, time.Items[3].Rate);
}

TEST_F(ReaperExportTest, MixedRatesWithoutJointCycleAlignAudioAndMidiAtTransport)
{
	Project.SampleRate = 44100;
	Project.MasterLength = 83968;
	Project.MasterRecordingRate = 1;
	Project.MasterPhase = 35605.25;
	Project.Rate = 1.17690673721877;
	auto& takes = Project.Stations.front().Takes;
	takes.front().RecordingRate = 1;
	auto& master = takes.front().Leaves.front();
	master.Midi = true;
	master.Samples.clear();
	master.Length = Project.MasterLength;
	master.Phase = Project.MasterPhase;
	master.Events = {MidiEvent::MakeNoteOn(0, 2, 60, 83), MidiEvent::MakeNoteOff(6000, 2, 60)};
	for (const auto rate : {1.07922823650443, Project.Rate})
	{
		auto& take = takes.emplace_back();
		take.RecordingRate = rate;
		auto& audio = take.Leaves.emplace_back();
		audio.Length = rate == Project.Rate ? 285385 : 155607;
		audio.Phase = rate == Project.Rate ? 103444.5 : 92506.75;
		audio.Samples.resize(audio.Length);
	}
	const auto time = io::ReaperTimeline::Calculate(Project);
	EXPECT_FALSE(time.Cycle);
	EXPECT_DOUBLE_EQ(60 * Project.Rate, time.End);
	EXPECT_DOUBLE_EQ(35605.25 / 44100, time.Transport);
	ASSERT_EQ(3u, time.Items.size());
	EXPECT_DOUBLE_EQ(0, time.Items.front().Offset);
	for (size_t i = 0; i < takes.size(); ++i)
	{
		const auto& leaf = takes[i].Leaves.front();
		const auto& item = time.Items[i];
		EXPECT_DOUBLE_EQ(1 / takes[i].RecordingRate, item.Rate);
		const double phase = (item.Offset + time.Transport * item.Rate) * Project.SampleRate;
		EXPECT_NEAR(leaf.Phase, std::fmod(phase, leaf.Length), 1e-8);
	}
	const auto exported = io::ReaperProjectExporter{}.Export(Project, Directory);
	ASSERT_FALSE(exported.Path.empty()) << exported.Error;
	const auto rpp = Read(exported.Path);
	EXPECT_NE(rpp.find("<SOURCE MIDI"), std::string::npos);
	EXPECT_NE(rpp.find("Media/Loop-3.wav"), std::string::npos);
	EXPECT_DOUBLE_EQ(240.0 * 44100 / 83968, std::stod(rpp.substr(rpp.find("\nTEMPO ") + 7)));
	CheckTransport(rpp, time.Transport);
}

TEST_F(ReaperExportTest, RoundedMidiPeriodKeepsCapturedPhaseAfterManyWraps)
{
	Project.Beats = 100;
	Project.MasterPhase = 72000;
	auto& take = Project.Stations.front().Takes.emplace_back();
	take.RecordingRate = 1.0000004;
	auto& midi = take.Leaves.emplace_back();
	midi.Midi = true;
	midi.Length = 480;
	midi.Phase = 120;
	midi.Events = {{0, 0xb0, 11, 92}};
	// One beat plus 0.0000004 beats cannot stay within half a tick for 3,000 wraps.
	const auto time = io::ReaperTimeline::Calculate(Project);
	const auto& item = time.Items.back();
	ASSERT_GT(item.Ppq, 0u);
	EXPECT_TRUE(time.Approximate);
	EXPECT_NEAR(0.0025, item.Offset, 1e-12);
}

TEST_F(ReaperExportTest, OversizedEqualRateCycleStillCoversLongestSourceAndMaster)
{
	AddMidi();
	auto& midi = Project.Stations.front().Takes.front().Leaves.back();
	midi.Length = 3840001;
	auto time = io::ReaperTimeline::Calculate(Project);
	EXPECT_FALSE(time.Cycle);
	EXPECT_DOUBLE_EQ(midi.Length * 0.5 / Project.SampleRate, time.End);
	Project.MasterLength = 4800000;
	Project.MasterPhase = 4700000;
	time = io::ReaperTimeline::Calculate(Project);
	EXPECT_GT(time.End, time.Transport);
	EXPECT_DOUBLE_EQ(time.Interval, time.End);
}

TEST_F(ReaperExportTest, EditableSeamWithSingleFallbackAndCollision)
{
	AddMidi();
	auto& take = Project.Stations.front().Takes.front();
	auto extra = take.Leaves.front();
	extra.Muted = true;
	extra.Sends = {{0, 22, 0.25}, {0, 23, 0.25}};
	take.Leaves.push_back(std::move(extra));
	std::filesystem::create_directory(Directory / "_CON 1");
	std::ofstream(Directory / "_CON 1/keep") << "prior";
	const auto exported = io::ReaperProjectExporter{}.Export(Project, Directory);
	ASSERT_FALSE(exported.Path.empty()) << exported.Error;
	EXPECT_EQ("prior", Read(Directory / "_CON 1/keep"));
	EXPECT_EQ(Directory / "_CON 2/_CON.rpp", exported.Path);
	ASSERT_EQ(1u, exported.Warnings.size());
	const auto rpp = Read(exported.Path);
	EXPECT_NE(rpp.find("ISBUS 2 -2"), std::string::npos);
	EXPECT_NE(rpp.find("MUTESOLO 1"), std::string::npos);
	EXPECT_NE(rpp.find("E 0 92 3c 53\nE 240 82 3c 08\nE 240 b2 0b 5c"), std::string::npos);
	EXPECT_NE(rpp.find("E 2880 82 3c 00\nE 0 b0 7b 00"), std::string::npos);
	const auto receive = rpp.find("AUXRECV 5 0 0.25");
	ASSERT_NE(receive, std::string::npos);
	EXPECT_EQ(rpp.find("AUXRECV 5 ", receive + 1), std::string::npos);
}

TEST_F(ReaperExportTest, ShortNotesTrailingSilenceAndUnverifiedEffects)
{
	AddMidi();
	auto& station = Project.Stations.front();
	auto& events = station.Takes.front().Leaves.back().Events;
	events.resize(3);
	events[1].sampleOffset = 1;
	auto& fx = station.Effects.emplace_back();
	fx.Name = "Unverified";
	fx.Module = "mock.dll";
	fx.UniqueId = 123;
	fx.State = {1, 0, 1, 0, 0, 0, 1};
	Project.Warnings.emplace_back("Custom MIDI routing");
	EXPECT_TRUE(io::ReaperProjectExporter{}.Export(Project, Directory).Cancelled);
	EXPECT_TRUE(std::filesystem::is_empty(Directory));
	unsigned prompts = 0;
	io::ReaperProjectExporter writer([&](const auto& omissions) {
		++prompts;
		EXPECT_EQ(1u, omissions.size());
		EXPECT_TRUE(std::filesystem::is_empty(Directory));
		return true;
	});
	const auto result = writer.Export(Project, Directory);
	ASSERT_FALSE(result.Path.empty()) << result.Error;
	EXPECT_EQ(1u, prompts);
	EXPECT_EQ(2u, result.Warnings.size());
	const auto rpp = Read(result.Path);
	EXPECT_EQ(rpp.find("<VST "), std::string::npos);
	EXPECT_NE(rpp.find("HASDATA 1 24000 QN"), std::string::npos);
	EXPECT_NE(rpp.find("E 1 82 3c 08\nE 11999 b2 0b 5c\nE 132000 b0 7b 00"), std::string::npos);
}

TEST_F(ReaperExportTest, SupportedSerialEffectsKeepIdentityStateOrderAndBypass)
{
	auto& effects = Project.Stations.front().Effects;
	auto& first = effects.emplace_back();
	first.Name = "Chunk";
	first.Module = "fixture.dll";
	first.UniqueId = 123;
	first.State = {1, 1, 3, 0, 0, 0, 1, 2, 3};
	auto& next = effects.emplace_back();
	next.Name = "Component";
	next.Module = "fixture.vst3";
	next.UniqueId = 456;
	next.ClassId = "0123456789ABCDEF0123456789ABCDEF";
	next.Bypass = true;
	next.State = vst::Vst3StateBlob::Frame({4, 5, 6}, {});
	const auto result = io::ReaperProjectExporter{}.Export(Project, Directory);
	ASSERT_FALSE(result.Path.empty()) << result.Error;
	const auto text = Read(result.Path);
	const auto chunk = text.find("BYPASS 0 0 0\n<VST \"VST: Chunk\" \"fixture.dll\" 0 \"\" 123");
	const auto component = text.find("BYPASS 1 0 0\n<VST \"VST3: Component\" \"fixture.vst3\" 0 \"\" 456{" + next.ClassId + "}");
	ASSERT_NE(component, std::string::npos);
	EXPECT_LT(chunk, component);
	EXPECT_LT(text.find("\nAQID\n", chunk), component);
	EXPECT_NE(text.find("\nAwAAAAEAAAAEBQYAAAAAAAAAAA==\n", component), std::string::npos);
}

TEST_F(ReaperExportTest, EmptyMidiSourcesCreateNeitherItemsNorFolders)
{
	AddMidi();
	auto& take = Project.Stations.front().Takes.front();
	auto empty = take.Leaves.back();
	empty.Name = "Unused";
	empty.Events.clear();
	empty.Length = 10000000;
	take.Leaves.insert(take.Leaves.begin(), empty);
	auto& silentTake = Project.Stations.front().Takes.emplace_back();
	silentTake.Name = "Unused take";
	silentTake.Leaves.push_back(empty);
	auto& silentStation = Project.Stations.emplace_back();
	silentStation.Name = "Unused station";
	silentStation.Takes.emplace_back().Leaves.push_back(empty);
	const auto time = io::ReaperTimeline::Calculate(Project);
	EXPECT_EQ(2u, time.Items.size());
	EXPECT_DOUBLE_EQ(30, time.End);
	const auto result = io::ReaperProjectExporter{}.Export(Project, Directory);
	ASSERT_FALSE(result.Path.empty()) << result.Error;
	const auto text = Read(result.Path);
	EXPECT_EQ(text.find("Unused"), std::string::npos);
	EXPECT_NE(text.find("Media/Loop-1.wav"), std::string::npos);
	EXPECT_NE(text.find("E 0 92 3c 53"), std::string::npos);
	Project.Stations.erase(Project.Stations.begin());
	EXPECT_FALSE(io::ReaperProjectExporter{}.Export(Project, Directory).Error.empty());
}

TEST_F(ReaperExportTest, StationInstrumentsShareTheBusAndKeepChannelFiltersAndEffectOrder)
{
	AddMidi();
	auto& station = Project.Stations.front();
	io::ProjectSnapshot::Effect keys;
	keys.Name = "Keys";
	keys.Module = "keys.vst3";
	keys.ClassId = "0123456789ABCDEF0123456789ABCDEF";
	keys.UniqueId = 456;
	keys.Instrument = true;
	keys.MidiChannels = 4;
	keys.State = vst::Vst3StateBlob::Frame({4, 5, 6}, {});
	auto bass = keys;
	bass.Name = "Bass";
	bass.MidiChannels = 2;
	bass.Module = "bass.dll";
	bass.ClassId.clear();
	bass.State = {1, 0, 4, 0, 0, 0, 0, 0, 0, 63};
	auto gain = bass;
	gain.Name = "Gain";
	gain.Instrument = false;
	gain.State = {1, 1, 1, 0, 0, 0, 7};
	auto drums = keys;
	drums.Name = "Drums";
	drums.GroupId = "kit";
	drums.MidiChannels = 512;
	station.Effects = {keys, bass, gain, drums};
	const auto result = io::ReaperProjectExporter{}.Export(Project, Directory);
	ASSERT_FALSE(result.Path.empty()) << result.Error;
	const auto text = Read(result.Path);
	const auto kit = text.find("<VST \"VST3i: Drums\"");
	const auto keysFx = text.find("<VST \"VST3i: Keys\"");
	const auto bassFx = text.find("<VST \"VSTi: Bass\"");
	const auto gainFx = text.find("<VST \"VST: Gain\"");
	ASSERT_NE(gainFx, std::string::npos);
	ASSERT_LT(kit, keysFx);
	ASSERT_LT(keysFx, bassFx);
	EXPECT_LT(text.find("<JS JammaChannels.jsfx \"\"\n4\n"), keysFx);
	EXPECT_LT(text.find("PARALLEL 1\n", keysFx), bassFx);
	EXPECT_LT(text.find("<JS JammaChannels.jsfx \"\"\n2\n", keysFx), bassFx);
	EXPECT_LT(text.find("PARALLEL 1\n", bassFx), gainFx);
	EXPECT_LT(gainFx, text.find("NAME \"First\""));
	EXPECT_EQ(std::string::npos, text.find("<VST \"VST3i: Keys\"", keysFx + 1));
	EXPECT_NE(text.find("CONTAINER_CFG 2 0 2 0"), std::string::npos);
	EXPECT_NE(text.find("<SOURCE WAVE"), std::string::npos);
	EXPECT_NE(text.find("<SOURCE MIDI"), std::string::npos);
	EXPECT_TRUE(std::filesystem::is_regular_file(result.Path.parent_path() / "Effects/JammaChannels.jsfx"));
}

TEST_F(ReaperExportTest, WaveFailureRemovesOnlyItsOwnStagingDirectory)
{
	const auto prior = Directory / ".jamma-export-prior";
	std::filesystem::create_directory(prior);
	std::ofstream(prior / "keep") << "untouched";
	Project.SampleRate = UINT32_MAX; // Byte rate cannot fit the WAV header.
	Project.MasterLength = 24000000;
	const auto result = io::ReaperProjectExporter{}.Export(Project, Directory);
	EXPECT_NE(std::string::npos, result.Error.find("Loop-1.wav")) << result.Error;
	EXPECT_EQ("untouched", Read(prior / "keep"));
	EXPECT_EQ(1, std::distance(std::filesystem::directory_iterator(Directory), std::filesystem::directory_iterator{}));
}

TEST_F(ReaperExportTest, DeclinedOmissionsAndInvalidMaterialPublishNothing)
{
	Project.Omissions.emplace_back("Missing instrument");
	EXPECT_TRUE(io::ReaperProjectExporter{}.Export(Project, Directory).Cancelled);
	EXPECT_TRUE(std::filesystem::is_empty(Directory));
	Project.Omissions.clear();
	Project.Beats = 0;
	EXPECT_FALSE(io::ReaperProjectExporter{}.Export(Project, Directory).Error.empty());
	Project.Beats = 4;
	Project.Stations.front().Takes.front().Leaves.front().Samples.clear();
	EXPECT_FALSE(io::ReaperProjectExporter{}.Export(Project, Directory).Error.empty());
	EXPECT_TRUE(std::filesystem::is_empty(Directory));
	EXPECT_FALSE(io::ReaperProjectExporter{}.Export(Project, Directory / "absent").Error.empty());
}

TEST_F(ReaperExportTest, LinkedLoopsShareOneStereoItemOnlyWhileCompatible)
{
	auto station = IoSessionExporterTest::MakeStation("Stereo", 0);
	station->SetNumBusChannels(2);
	auto take = station->AddTake();
	take->Record({0u, 1u}, station->Name(), {}, {});
	take->CommitChanges();
	const auto& loops = take->GetLoops();
	ASSERT_EQ(2u, loops.size());
	constexpr unsigned length = 96000;
	for (unsigned i = 0; i < 2; ++i)
	{
		std::vector<float> samples(constants::MaxLoopFadeSamps + length);
		std::fill_n(samples.begin() + constants::MaxLoopFadeSamps + 36000 + i * 12000, 480, i ? 0.75f : 0.5f);
		AudioWriteRequest request{};
		request.samples = samples.data();
		request.numSamps = static_cast<unsigned>(samples.size());
		request.fadeNew = 1;
		loops[i]->OnBlockWrite(request, 0);
		loops[i]->EndWrite(request.numSamps, true);
	}
	take->Play(constants::MaxLoopFadeSamps, length, 0);
	take->BeginCaptureAudioBoundary(0, 0, 0);
	take->RestoreRecordingPlaybackRate(0.5);
	station->CommitChanges();
	take->CommitChanges();
	for (const auto& loop : loops) loop->SetBodyPlayIndex(24000);
	ASSERT_TRUE(station->RestoreAudioRoutes({{0}, {1}}));
	ASSERT_TRUE(take->RestoreAudioRoutes({{0}, {1}}));
	Quantiser quantiser;
	auto timer = std::make_shared<utils::Timer>();
	quantiser.SetClock(timer);
	timer->SetSeedSourceLength(length);
	timer->SetMasterRecordingPlaybackRate(0.5);
	timer->SetMasterBeatsPerInterval(4);
	audio::AudioHost host(io::UserConfig{});
	host.InitialisePlaybackRate(0.5);
	std::mutex mutex;
	const auto capture = [&] {
		return io::ProjectCapture::Capture({station}, mutex, quantiser, host, 48000, [] { return false; });
	};
	EXPECT_EQ(2u, capture().Stations.at(0).Takes.at(0).Leaves.size());
	ASSERT_TRUE(take->ToggleStereoLink(0));
	ASSERT_TRUE(take->SetChannelControl(0, 0.5));
	ASSERT_TRUE(take->SetChannelControl(1, 0.5));
	const auto project = capture();
	const auto& leaves = project.Stations.at(0).Takes.at(0).Leaves;
	ASSERT_EQ(1u, leaves.size());
	ASSERT_EQ(1u, leaves.front().Sends.size());
	const auto result = io::ReaperProjectExporter{}.Export(project, Directory);
	ASSERT_FALSE(result.Path.empty()) << result.Error;
	const auto text = Read(result.Path);
	EXPECT_NE(std::string::npos, text.find("VOLPAN 0.5 0.5 -1 -1 1\nPANMODE 0\n"));
	EXPECT_NE(std::string::npos, text.find("SOFFS 0.5\nPLAYRATE 2 "));
	EXPECT_NE(std::string::npos, text.find("AUXRECV 3 0 1 0 0 0 0 0 0 -1:U 31 -1 ''"));
	EXPECT_EQ(std::string::npos, text.find("AUXRECV 3 0 1 0 0 0 0 1024"));
	EXPECT_NE(std::string::npos, text.find("AUXRECV 2 0 1 0 0 0 0 1025 1025"));
	const auto media = result.Path.parent_path() / "Media";
	EXPECT_FALSE(std::filesystem::exists(media / "Loop-2.wav"));
	std::ifstream wave(media / "Loop-1.wav", std::ios::binary);
	wave.seekg(58); // Channel count in the float writer's reserved-RF64 header.
	EXPECT_EQ(2, wave.get());
	std::vector<float> body(2 * length);
	wave.seekg(-static_cast<std::streamoff>(body.size() * sizeof(float)), std::ios::end);
	ASSERT_TRUE(wave.read(reinterpret_cast<char*>(body.data()), body.size() * sizeof(float)));
	EXPECT_FLOAT_EQ(0.5f, body[2 * 36000]);
	EXPECT_FLOAT_EQ(0.f, body[2 * 36000 + 1]);
	EXPECT_FLOAT_EQ(0.f, body[2 * 48000]);
	EXPECT_FLOAT_EQ(0.75f, body[2 * 48000 + 1]);

	loops[1]->SetBodyPlayIndex(24001);
	const auto split = capture();
	const auto& mono = split.Stations.at(0).Takes.at(0).Leaves;
	ASSERT_EQ(2u, mono.size());
	EXPECT_DOUBLE_EQ(0.25, mono[0].Gain);
	EXPECT_DOUBLE_EQ(0.5, mono[1].Gain);
	EXPECT_TRUE(mono[0].RightSamples.empty());
	loops[1]->SetBodyPlayIndex(24000);
	loops[1]->Mute();
	EXPECT_EQ(2u, capture().Stations.at(0).Takes.at(0).Leaves.size());
	loops[1]->UnMute();
	ASSERT_TRUE(take->SetChannelControl(0, 0));
	EXPECT_FLOAT_EQ(0.5f, capture().Stations.at(0).Takes.at(0).Leaves.at(0).Balance);

	// A recorded stereo pair must not cause the Station instruments to disappear.
	auto keys = test::station_midi::AddPlugin(station, L"keys.vst3");
	auto synth = test::station_midi::AddPlugin(station, L"synth.dll");
	keys->RenderRole = synth->RenderRole = vst::RenderRole::Instrument;
	keys->HostedChannels = 8;
	station->SetAllowedMidiChannels({1, 3, 4});
	ASSERT_TRUE(station->SetMidiChannelRoute(0, {{keys->StateId()}}, station->RackRevision()));
	ASSERT_TRUE(station->SetMidiChannelRoute(2, {{synth->StateId()}}, station->RackRevision()));
	station->CommitChanges();
	const auto mixed = capture();
	const auto& effects = mixed.Stations.at(0).Effects;
	ASSERT_EQ(2u, effects.size());
	EXPECT_EQ(8u, effects[0].OutputChannels);
	EXPECT_EQ(0b1001u, effects[0].MidiChannels);
	EXPECT_EQ(0b1100u, effects[1].MidiChannels);
}

TEST_F(ReaperExportTest, RecordedWaveRepeatsMatchLiveCrossfade)
{
	for (const auto fade : { 0u, 12u, 80u })
	{
		SCOPED_TRACE(fade);
		auto station = IoSessionExporterTest::MakeStation("Recorded", fade);
		auto take = station->AddTake();
		take->Record({0u}, station->Name(), {}, {});
		take->CommitChanges();
		const auto loop = take->GetLoops().at(0);
		constexpr unsigned int length = 64;
		std::vector<float> samples(constants::MaxLoopFadeSamps + length, 0.25f);
		for (auto i = 1u; i <= fade; ++i)
			samples[constants::MaxLoopFadeSamps - i] = 0.25f - (i % length) / 128.0f;
		samples.back() = -0.75f;
		AudioWriteRequest request{};
		request.samples = samples.data();
		request.numSamps = static_cast<unsigned int>(samples.size());
		request.fadeNew = 1;
		loop->OnBlockWrite(request, 0);
		loop->EndWrite(request.numSamps, true);
		take->Play(constants::MaxLoopFadeSamps, length, 0);
		take->BeginCaptureAudioBoundary(0, 0, 0);
		take->RestoreRecordingPlaybackRate(1);
		station->CommitChanges();
		take->CommitChanges();
		loop->SetBodyPlayIndex(0);
		std::vector<float> live(2 * length);
		ASSERT_EQ(live.size(), loop->ReadBlock(live.data(), 0, static_cast<unsigned int>(live.size())));

		Quantiser quantiser;
		auto timer = std::make_shared<utils::Timer>();
		quantiser.SetClock(timer);
		timer->SetSeedSourceLength(96000);
		timer->SetMasterBeatsPerInterval(4);
		audio::AudioHost host(io::UserConfig{});
		host.InitialisePlaybackRate(1);
		std::mutex mutex;
		const auto project = io::ProjectCapture::Capture({station}, mutex, quantiser, host, 48000, [] { return false; });
		const auto result = io::ReaperProjectExporter{}.Export(project, Directory);
		ASSERT_FALSE(result.Path.empty()) << result.Error;
		std::ifstream wave(result.Path.parent_path() / "Media/Loop-1.wav", std::ios::binary);
		std::vector<float> body(length);
		wave.seekg(-static_cast<std::streamoff>(length * sizeof(float)), std::ios::end);
		ASSERT_TRUE(wave.read(reinterpret_cast<char*>(body.data()), length * sizeof(float)));
		for (auto i = 0u; i < live.size(); ++i)
			EXPECT_FLOAT_EQ(live[i], body[i % length]) << i;
		if (fade) EXPECT_NEAR(body.back(), body.front(), 0.03f);
		EXPECT_FLOAT_EQ(-0.75f, loop->ExportSamples().back());
	}
}

TEST(IoSessionExporter, MidiOnlyProjectKeepsInstrumentOutputChannelsSeparate)
{
	auto station = IoSessionExporterTest::MakeStation("Keys");
	station->SetNumBusChannels(2);
	auto take = station->AddTake();
	take->Record({}, station->Name(), {0u, 1u, 2u, 3u}, {"Keys"});
	ASSERT_TRUE(take->RecordMidiEvent(MidiEvent::MakeNoteOn(0, 2, 60, 83), "Keys", 0));
	ASSERT_TRUE(take->RecordMidiEvent({20, 0xb3, 11, 92}, "Keys", 20));
	take->CommitChanges();
	take->Play(0, 48000, 0);
	take->RestoreRecordingPlaybackRate(1);
	station->CommitChanges();
	ASSERT_TRUE(take->RestoreMixerLevels(1, {0.25, 0.75}));
	auto empty = station->AddTake();
	empty->Record({}, station->Name(), {0u}, {"Keys"});
	empty->CommitChanges();
	empty->Play(0, 48000, 0);
	empty->RestoreRecordingPlaybackRate(1);
	station->CommitChanges();

	Quantiser quantiser;
	auto timer = std::make_shared<utils::Timer>();
	quantiser.SetClock(timer);
	timer->SetSeedSourceLength(48000);
	timer->SetMasterBeatsPerInterval(4);
	audio::AudioHost host(io::UserConfig{});
	host.InitialisePlaybackRate(1);
	std::mutex mutex;
	const auto capture = [&] {
		return io::ProjectCapture::Capture({station}, mutex, quantiser, host, 48000, [] { return false; });
	};
	// Scene can receive the initial Stay local grid after the loaded takes
	// have already committed. No subsequent user edit should be needed.
	ASSERT_TRUE(take->PendingProjectChangeAfterReadersStopped().empty());
	station->SetRemoteMidiQuantisationGrid({}, 0, false, 0);
	try
	{
		capture();
		FAIL() << "Capture must wait for the pending grid";
	}
	catch (const std::runtime_error& error)
	{
		EXPECT_STREQ("Wait for MIDI quantisation on Keys take 1", error.what());
	}
	const auto jobs = station->CommitChanges();
	ASSERT_TRUE(std::ranges::any_of(jobs, [&](const auto& job) {
		return job.JobActionType == actions::JobAction::JOB_UPDATEMIDIQUANTISATION && job.SourceId == take->Id();
	}));
	for (const auto& job : jobs)
		if (auto receiver = job.Receiver.lock()) receiver->OnAction(job);
	const auto project = capture();
	ASSERT_EQ(1u, project.Stations.at(0).Takes.size());
	const auto& leaves = project.Stations.at(0).Takes.at(0).Leaves;
	ASSERT_EQ(2u, leaves.size());
	EXPECT_TRUE(leaves[0].Name.starts_with("MIDI 3 "));
	EXPECT_TRUE(leaves[1].Name.starts_with("MIDI 4 "));
	ASSERT_EQ(1u, leaves[1].Events.size());
	EXPECT_EQ(0xb3, leaves[1].Events.front().status);
	EXPECT_EQ(2u, io::ReaperTimeline::Calculate(project).Items.size());
	const auto& sends = project.Stations.at(0).Takes.at(0).Sends;
	ASSERT_EQ(2u, sends.size());
	for (unsigned i = 0; i < 2; ++i)
	{
		EXPECT_EQ(i, sends[i].Source);
		EXPECT_EQ(i, sends[i].Destination);
		EXPECT_DOUBLE_EQ(i ? 0.75 : 0.25, sends[i].Gain);
	}
}

TEST(IoSessionExporter, ProjectCaptureKeepsTheNextFractionalSampleAndRejectsUnsettledEdits)
{
	auto station = IoSessionExporterTest::MakeStation("Recorded");
	auto take = station->AddTake();
	take->Record({0u}, station->Name(), {}, {});
	take->CommitChanges();
	ASSERT_EQ(take->GetLoops().size(), 1u);
	const auto& loop = take->GetLoops().front();
	std::vector<float> samples(constants::MaxLoopFadeSamps + 128u, 0.25f);
	AudioWriteRequest request{};
	request.samples = samples.data();
	request.numSamps = static_cast<unsigned int>(samples.size());
	request.fadeNew = 1;
	loop->OnBlockWrite(request, 0);
	loop->EndWrite(request.numSamps, true);
	take->Play(constants::MaxLoopFadeSamps, 128, 0);
	take->BeginCaptureAudioBoundary(0, 0, 0);
	take->RestoreRecordingPlaybackRate(1);
	station->CommitChanges();
	take->CommitChanges();
	loop->SetBodyPlayIndex(23);
	loop->SetPlaybackOffsetSamps(4);
	loop->SetInheritedPlaybackOffsetSamps(3);
	loop->AdoptInheritedPlaybackOffsetAtAudioBoundary();
	loop->SetPlaybackRateBlockAtAudioBoundary({0.5, 0.5, 1.0, 3, 1});
	loop->EndMultiPlay(3);
	station->SetRetainedMuted(true);

	Quantiser quantiser;
	auto timer = std::make_shared<utils::Timer>();
	quantiser.SetClock(timer);
	timer->SetSeedSourceLength(96000);
	timer->SetMasterBeatsPerInterval(4);
	timer->SetBlockMusicalAdvance(5.25, 0.5);
	timer->Tick(3u, 0u);
	audio::AudioHost host(io::UserConfig{});
	host.InitialisePlaybackRate(0.5);
	std::mutex mutex;
	bool busy = false;
	const auto capture = [&] {
		return io::ProjectCapture::Capture({station}, mutex, quantiser, host, 48000, [&] { return busy; });
	};
	const auto project = capture();
	ASSERT_EQ(1u, project.Stations.size());
	EXPECT_TRUE(project.Stations[0].Muted);
	const auto& leaf = project.Stations.at(0).Takes.at(0).Leaves.at(0);
	EXPECT_EQ(128u, leaf.Samples.size());
	EXPECT_DOUBLE_EQ(17.5, leaf.Phase);
	EXPECT_DOUBLE_EQ(5.25, project.MasterPhase);
	EXPECT_DOUBLE_EQ(12.25 / 48000, io::ReaperTimeline::Calculate(project).Items.front().Offset);
	busy = true;
	EXPECT_THROW(capture(), std::runtime_error);
	busy = false;

	class EditorProbe final : public test::InertVstPlugin
	{
	public:
		mutable bool Pending = false;
		mutable unsigned Reads = 0;
		bool HasPendingEditorEdits() const noexcept override { return Pending; }
		std::vector<std::uint8_t> GetState() const override
		{
			++Reads;
			Pending = Reads == 1; // Simulate an editor message pumped by the SDK.
			return {1, 2, 3};
		}
	};
	auto plugin = std::make_shared<EditorProbe>();
	plugin->SetStateId("editor");
	auto chain = std::make_shared<vst::VstChain>();
	chain->AddSlot(plugin);
	ASSERT_TRUE(loop->InstallCapturedRack({{{"test.dll", false, {}, "editor"}}, "editor"},
		0u, "input", chain, [] { return true; }));
	EXPECT_THROW(capture(), std::runtime_error);
	EXPECT_EQ(1u, plugin->Reads);
	EXPECT_THROW(capture(), std::runtime_error);
	EXPECT_EQ(1u, plugin->Reads);
	plugin->Pending = false;
	EXPECT_NO_THROW(capture());
	loop->SetPlaybackOffsetSamps(1);
	EXPECT_THROW(capture(), std::runtime_error);
	host.PublishLocalTransportOffsetLoopFrac(0.5);
	EXPECT_FALSE(host.LocalTimingSettledAfterReadersStopped());
}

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

TEST(IoSessionExporter, NumberedVersionsOwnDistinctAssetsAndReloadOriginalMaterial)
{
    auto station = IoSessionExporterTest::MakeStation("versions");
    auto take = IoSessionExporterTest::MakeTake("stable-take-id");
    take->AddLoop(IoSessionExporterTest::MakeAudioLoop(43u, 0u, 13u, 0.01f));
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
    const auto dir = IoSessionExporterTest::MakeDirectory();
    auto save = [&]() { return io::IoSessionExporter::ExportSessionVersionToDirectory(
        { station }, {}, quantiser, io::JamFile::GlobalMidiQuantState::Off, 0.0,
        {}, stream, nullptr, mutex, nullptr, dir.wstring()); };
    const auto first = save();
    ASSERT_TRUE(first.Success) << first.Error;
    EXPECT_TRUE(first.AudioResumed);
    EXPECT_EQ(L"session-0001.jam", std::filesystem::path(first.Path).filename().wstring());
    const auto second = save();
    ASSERT_TRUE(second.Success) << second.Error;
    EXPECT_EQ(L"session-0002.jam", std::filesystem::path(second.Path).filename().wstring());
    std::ifstream firstFile(first.Path), secondFile(second.Path);
    std::stringstream firstBytes, secondBytes;
    firstBytes << firstFile.rdbuf(); secondBytes << secondFile.rdbuf();
    firstFile.close(); secondFile.close();
    const auto firstJam = io::JamFile::FromStream(std::move(firstBytes));
    const auto secondJam = io::JamFile::FromStream(std::move(secondBytes));
    ASSERT_TRUE(firstJam); ASSERT_TRUE(secondJam);
    const auto& firstLoop = firstJam->Stations[0].LoopTakes[0].Loops[0];
    const auto& secondLoop = secondJam->Stations[0].LoopTakes[0].Loops[0];
    EXPECT_NE(firstLoop.Name, secondLoop.Name);
    EXPECT_EQ("stable-take-id", firstJam->Stations[0].LoopTakes[0].Name);
    const auto restored = Loop::FromFile({}, firstLoop, dir.wstring());
    ASSERT_TRUE(restored);
    EXPECT_EQ(43u, (*restored)->LoopLength());
    EXPECT_EQ(13u, (*restored)->BodyPlayIndex());
    std::filesystem::remove_all(dir);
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
	take->AddLoop(IoSessionExporterTest::MakeAudioLoop(43u,0u,0u,0.01f)); take->CommitChanges(); station->AddTake(take); station->CommitChanges();
	Quantiser quantiser; quantiser.SetClock(std::make_shared<utils::Timer>());
	quantiser.ApplyTiming({16u,128ul,8u,120.0f,4u}, "collision fixture");
	std::mutex mutex; audio::AudioStreamParams stream{}; stream.SampleRate=48000u; stream.NumOutputChannels=2u;
	const auto dir = IoSessionExporterTest::MakeDirectory();
	{std::ofstream previous(dir/"session-0001.jam"); previous << "previous";}
	const auto collision = io::IoSessionExporter::ExportSessionVersionToDirectory({station},{},quantiser,
		io::JamFile::GlobalMidiQuantState::Off,0.0,{},stream,nullptr,mutex,nullptr,dir.wstring(),
		[&](std::string&) {std::ofstream claimed(dir/"session-0002.jam"); claimed << "other saver"; return true;});
	EXPECT_FALSE(collision.Success);
	EXPECT_NE(collision.Error.find("commit failed"), std::string::npos);
	EXPECT_EQ(2u, std::distance(std::filesystem::directory_iterator(dir), std::filesystem::directory_iterator{}));
	std::ifstream claim(dir/"session-0002.jam"); std::string bytes; std::getline(claim,bytes); claim.close();
	EXPECT_EQ(bytes,"other saver");
	std::filesystem::remove_all(dir);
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

	mutable unsigned int Reads = 0u;
};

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

TEST(IoSessionExporter, StereoCompactionKeepsExternalBusesAndSilentBalance)
{
	auto station = IoSessionExporterTest::MakeStation("stereo");
	station->SetNumBusChannels(5);
	auto take = station->AddTake();
	take->AddLoop(0, "empty");
	take->AddLoop(IoSessionExporterTest::MakeAudioLoop(101, 1, 0, .002f));
	take->AddLoop(IoSessionExporterTest::MakeAudioLoop(101, 2, 0, .003f));
	station->CommitChanges();
	ASSERT_TRUE(take->ToggleStereoLink(1));
	ASSERT_TRUE(take->SetChannelControl(2, -.375));
	ASSERT_TRUE(take->SetChannelControl(1, 0));
	ASSERT_TRUE(take->RestoreAudioRoutes({{}, {3}, {4}}));
	// Buses 4/5 wrap to DAC 2/1 by default. Give the link a legal L/R pair.
	EXPECT_FALSE(station->ToggleStereoLink(3));
	ASSERT_TRUE(station->RestoreAudioRoutes({{0}, {1}, {0}, {0}, {1}}));
	ASSERT_TRUE(station->ToggleStereoLink(3));
	ASSERT_TRUE(station->ToggleStereoLink(3));
	const auto dir = IoSessionExporterTest::MakeDirectory();
	Quantiser quantiser;
	quantiser.SetClock(std::make_shared<utils::Timer>());
	quantiser.ApplyTiming({25u, 100ul, 4u, 120.f, 4u}, "stereo export");
	std::mutex mutex;
	audio::AudioStreamParams stream{};
	stream.SampleRate = 48000;
	stream.NumOutputChannels = 2;
	ASSERT_TRUE(io::IoSessionExporter::ExportSessionToDirectory({station}, {}, quantiser,
		io::JamFile::GlobalMidiQuantState::Off, 0., {}, stream, nullptr, mutex, nullptr, dir.wstring()));
	std::ifstream manifest(dir / "session.jam");
	std::stringstream contents;
	contents << manifest.rdbuf();
	manifest.close();
	auto jam = io::JamFile::FromStream(std::move(contents));
	ASSERT_TRUE(jam);
	ASSERT_EQ(1u, jam->Stations.size());
	const auto& descriptor = jam->Stations.front();
	ASSERT_EQ(1u, descriptor.LoopTakes.size());
	const auto& saved = descriptor.LoopTakes.front();
	ASSERT_EQ(saved.Loops.size(), 2u);
	EXPECT_EQ(saved.StereoLinks, (audio::StereoLinks{{0, -.375f}}));
	EXPECT_EQ(saved.AudioRoutes, (audio::StereoRows{{3}, {4}}));
	for (unsigned slot = 0; slot < 2; ++slot)
	{
		EXPECT_EQ(saved.Loops[slot].Channel, slot);
		EXPECT_EQ(std::get<std::vector<unsigned long>>(saved.Loops[slot].Mix.Params),
			std::vector<unsigned long>{slot});
	}
	StationParams params;
	params.Size = {200, 200};
	auto restored = Station::FromFile(params, Station::GetMixerParams(params.Size, audio::MergeMixBehaviourParams{}),
		descriptor, dir.wstring());
	ASSERT_TRUE(restored);
	(*restored)->CommitChanges();
	EXPECT_EQ((*restored)->NumBusChannels(), 5u);
	EXPECT_EQ((*restored)->GetDisabledAutoLinks(), std::vector<unsigned>{3});
	ASSERT_EQ((*restored)->GetLoopTakes().size(), 1u);
	const auto& loaded = (*restored)->GetLoopTakes().front();
	EXPECT_EQ(loaded->GetStereoLinks(), saved.StereoLinks);
	EXPECT_EQ(loaded->SnapshotAudioRoutesForExport(), saved.AudioRoutes);
	std::filesystem::remove_all(dir);
}
