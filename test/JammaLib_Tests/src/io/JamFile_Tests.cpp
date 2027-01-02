
#include "gtest/gtest.h"
#include <limits>
#include <regex>
#include <string_view>
#include <tuple>
#include "resources/ResourceLib.h"
#include "io/Json.h"
#include "io/JamFile.h"

using io::Json;
using io::JamFile;

const std::string LoopString = "{\"name\":\"%NAME%\",\"length\":220,\"index\":%INDEX%,\"masterloopcount\":7,\"level\":0.56,\"speed\":1.2,\"mutegroups\":11,\"selectgroups\":15,\"muted\":false,\"mix\":{\"type\":\"pan\",\"chans\":[0.2,0.8]}}";

TEST(JamFile, ParsesLoop) {
	auto str = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop"), std::regex("%INDEX%"), "2");
	auto testStream = std::stringstream(str);
	auto json = std::get<Json::JsonPart>(Json::FromStream(std::move(testStream)).value());
	auto loop = JamFile::Loop::FromJson(json);

	ASSERT_TRUE(loop.has_value());
	ASSERT_EQ(0, loop.value().Name.compare("loop"));
	ASSERT_EQ(2, loop.value().Index);
	ASSERT_EQ(7, loop.value().MasterLoopCount);
	ASSERT_EQ(0.56, loop.value().Level);
	ASSERT_EQ(1.2, loop.value().Speed);
	ASSERT_EQ(11, loop.value().MuteGroups);
	ASSERT_EQ(15, loop.value().SelectGroups);
	ASSERT_EQ(false, loop.value().Muted);

	auto loopMix = loop.value().Mix;
	auto loopMixParams = std::get<std::vector<double>>(loopMix.Params);

	ASSERT_EQ(2, loopMixParams.size());
	ASSERT_EQ(0.2, loopMixParams[0]);
	ASSERT_EQ(0.8, loopMixParams[1]);
}

TEST(JamFile, ParsesLoopTake) {
	auto loop1 = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop1"), std::regex("%INDEX%"), "1");
	auto loop2 = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop2"), std::regex("%INDEX%"), "2");
	auto loop3 = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop3"), std::regex("%INDEX%"), "3");

	auto str = "{\"name\":\"take\",\"loops\":[" + loop1 + "," + loop2 + "," + loop3 + "]}";
	auto testStream = std::stringstream(str);
	auto json = std::get<Json::JsonPart>(Json::FromStream(std::move(testStream)).value());
	auto take = JamFile::LoopTake::FromJson(json);

	ASSERT_TRUE(take.has_value());
	ASSERT_EQ(0, take.value().Name.compare("take"));
	ASSERT_EQ(3, take.value().Loops.size());

	ASSERT_EQ(0, take.value().Loops[0].Name.compare("loop1"));
	ASSERT_EQ(1, take.value().Loops[0].Index);
	ASSERT_EQ(1.2, take.value().Loops[0].Speed);

	ASSERT_EQ(0, take.value().Loops[1].Name.compare("loop2"));
	ASSERT_EQ(2, take.value().Loops[1].Index);
	ASSERT_EQ(1.2, take.value().Loops[1].Speed);

	ASSERT_EQ(0, take.value().Loops[2].Name.compare("loop3"));
	ASSERT_EQ(3, take.value().Loops[2].Index);
	ASSERT_EQ(1.2, take.value().Loops[2].Speed);
}

TEST(JamFile, ParsesStation) {
	auto loop1 = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop1"), std::regex("%INDEX%"), "1");
	auto loop2 = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop2"), std::regex("%INDEX%"), "2");
	auto take1 = "{\"name\":\"take1\",\"loops\":[" + loop1 + "," + loop2 + "]}";

	auto loop3 = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop3"), std::regex("%INDEX%"), "3");
	auto take2 = "{\"name\":\"take2\",\"loops\":[" + loop3 + "]}";

	auto str = "{\"name\":\"station\",\"takes\":[" + take1 + "," + take2 + "]}";
	auto testStream = std::stringstream(str);
	auto json = std::get<Json::JsonPart>(Json::FromStream(std::move(testStream)).value());
	auto station = JamFile::Station::FromJson(json);

	ASSERT_TRUE(station.has_value());
	ASSERT_EQ(0, station.value().Name.compare("station"));
	ASSERT_EQ(2, station.value().LoopTakes.size());

	ASSERT_EQ(0, station.value().LoopTakes[0].Name.compare("take1"));
	ASSERT_EQ(2, station.value().LoopTakes[0].Loops.size());

	ASSERT_EQ(0, station.value().LoopTakes[0].Loops[0].Name.compare("loop1"));
	ASSERT_EQ(1, station.value().LoopTakes[0].Loops[0].Index);
	ASSERT_EQ(1.2, station.value().LoopTakes[0].Loops[0].Speed);

	ASSERT_EQ(0, station.value().LoopTakes[0].Loops[1].Name.compare("loop2"));
	ASSERT_EQ(2, station.value().LoopTakes[0].Loops[1].Index);
	ASSERT_EQ(1.2, station.value().LoopTakes[0].Loops[1].Speed);

	ASSERT_EQ(0, station.value().LoopTakes[1].Name.compare("take2"));
	ASSERT_EQ(1, station.value().LoopTakes[1].Loops.size());

	ASSERT_EQ(0, station.value().LoopTakes[1].Loops[0].Name.compare("loop3"));
	ASSERT_EQ(3, station.value().LoopTakes[1].Loops[0].Index);
	ASSERT_EQ(1.2, station.value().LoopTakes[1].Loops[0].Speed);
}

TEST(JamFile, ParsesFile) {

	auto loop1 = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop1"), std::regex("%INDEX%"), "1");
	auto loop2 = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop2"), std::regex("%INDEX%"), "2");
	auto take1 = "{\"name\":\"take1\",\"loops\":[" + loop1 + "," + loop2 + "]}";

	auto loop3 = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop3"), std::regex("%INDEX%"), "3");
	auto take2 = "{\"name\":\"take2\",\"loops\":[" + loop3 + "]}";

	auto station1 = "{\"name\":\"station1\",\"takes\":[" + take1 + "," + take2 + "]}";

	auto loop4 = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop4"), std::regex("%INDEX%"), "4");
	auto loop5 = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop5"), std::regex("%INDEX%"), "5");
	auto take3 = "{\"name\":\"take3\",\"loops\":[" + loop4 + "," + loop5 + "]}";
	
	auto loop6 = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop6"), std::regex("%INDEX%"), "6");
	auto take4 = "{\"name\":\"take4\",\"loops\":[" + loop6 + "]}";

	auto loop7 = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop7"), std::regex("%INDEX%"), "7");
	auto take5 = "{\"name\":\"take5\",\"loops\":[" + loop7 + "]}";

	auto station2 = "{\"name\":\"station2\",\"takes\":[" + take3 + "," + take4 + "," + take5 + "]}";

	auto quant = "\"quantisesamps\":4321,\"quantisation\":\"power\"";
	auto str = "{\"name\":\"jam\",\"stations\":[" + station1 + "," + station2 + "]," + quant + "}";
	auto testStream = std::stringstream(str);
	auto jam = JamFile::FromStream(std::move(testStream));

	ASSERT_TRUE(jam.has_value());
	ASSERT_EQ(JamFile::VERSION_LEGACY, jam.value().Version);
	ASSERT_EQ(0, jam.value().Name.compare("jam"));
	ASSERT_EQ(2, jam.value().Stations.size());


	ASSERT_EQ(0, jam.value().Stations[0].Name.compare("station1"));
	ASSERT_EQ(2, jam.value().Stations[0].LoopTakes.size());

	ASSERT_EQ(0, jam.value().Stations[0].LoopTakes[0].Name.compare("take1"));
	ASSERT_EQ(2, jam.value().Stations[0].LoopTakes[0].Loops.size());

	ASSERT_EQ(0, jam.value().Stations[0].LoopTakes[0].Loops[0].Name.compare("loop1"));
	ASSERT_EQ(1, jam.value().Stations[0].LoopTakes[0].Loops[0].Index);
	ASSERT_EQ(1.2, jam.value().Stations[0].LoopTakes[0].Loops[0].Speed);

	ASSERT_EQ(0, jam.value().Stations[0].LoopTakes[0].Loops[1].Name.compare("loop2"));
	ASSERT_EQ(2, jam.value().Stations[0].LoopTakes[0].Loops[1].Index);
	ASSERT_EQ(1.2, jam.value().Stations[0].LoopTakes[0].Loops[1].Speed);

	ASSERT_EQ(0, jam.value().Stations[0].LoopTakes[1].Name.compare("take2"));
	ASSERT_EQ(1, jam.value().Stations[0].LoopTakes[1].Loops.size());

	ASSERT_EQ(0, jam.value().Stations[0].LoopTakes[1].Loops[0].Name.compare("loop3"));
	ASSERT_EQ(3, jam.value().Stations[0].LoopTakes[1].Loops[0].Index);
	ASSERT_EQ(1.2, jam.value().Stations[0].LoopTakes[1].Loops[0].Speed);


	ASSERT_EQ(0, jam.value().Stations[1].Name.compare("station2"));
	ASSERT_EQ(3, jam.value().Stations[1].LoopTakes.size());

	ASSERT_EQ(0, jam.value().Stations[1].LoopTakes[0].Name.compare("take3"));
	ASSERT_EQ(2, jam.value().Stations[1].LoopTakes[0].Loops.size());

	ASSERT_EQ(0, jam.value().Stations[1].LoopTakes[0].Loops[0].Name.compare("loop4"));
	ASSERT_EQ(4, jam.value().Stations[1].LoopTakes[0].Loops[0].Index);
	ASSERT_EQ(1.2, jam.value().Stations[1].LoopTakes[0].Loops[0].Speed);

	ASSERT_EQ(0, jam.value().Stations[1].LoopTakes[0].Loops[1].Name.compare("loop5"));
	ASSERT_EQ(5, jam.value().Stations[1].LoopTakes[0].Loops[1].Index);
	ASSERT_EQ(1.2, jam.value().Stations[1].LoopTakes[0].Loops[1].Speed);

	ASSERT_EQ(0, jam.value().Stations[1].LoopTakes[1].Name.compare("take4"));
	ASSERT_EQ(1, jam.value().Stations[1].LoopTakes[1].Loops.size());

	ASSERT_EQ(0, jam.value().Stations[1].LoopTakes[1].Loops[0].Name.compare("loop6"));
	ASSERT_EQ(6, jam.value().Stations[1].LoopTakes[1].Loops[0].Index);
	ASSERT_EQ(1.2, jam.value().Stations[1].LoopTakes[1].Loops[0].Speed);

	ASSERT_EQ(0, jam.value().Stations[1].LoopTakes[2].Name.compare("take5"));
	ASSERT_EQ(1, jam.value().Stations[1].LoopTakes[2].Loops.size());

	ASSERT_EQ(0, jam.value().Stations[1].LoopTakes[2].Loops[0].Name.compare("loop7"));
	ASSERT_EQ(7, jam.value().Stations[1].LoopTakes[2].Loops[0].Index);
	ASSERT_EQ(1.2, jam.value().Stations[1].LoopTakes[2].Loops[0].Speed);

	ASSERT_EQ(4321, jam.value().QuantiseSamps);
	ASSERT_EQ(utils::Timer::QUANTISE_POWER, jam.value().Quantisation);
}

TEST(JamFile, RoundTripsFileWithIntegerValuedDoubles) {
	JamFile jam;
	jam.Version = JamFile::VERSION_V;
	jam.Name = "jam\"name\\path";
	jam.TimerTicks = 12;
	jam.QuantiseSamps = 960;
	jam.GlobalPhaseOffsetSamps = -120;
	jam.Quantisation = utils::Timer::QUANTISE_MULTIPLE;

	JamFile::Loop loop;
	loop.Name = "loop\"1.wav";
	loop.Length = 220;
	loop.Index = 3;
	loop.MasterLoopCount = 1;
	loop.Level = 1.0;
	loop.Speed = 2.0;
	loop.MuteGroups = 0;
	loop.SelectGroups = 0;
	loop.Muted = false;
	loop.Mix.Mix = JamFile::LoopMix::MIX_PAN;
	loop.Mix.Params = std::vector<double>{ 1.0, 0.0 };

	JamFile::LoopTake take;
	take.Name = "take";
	take.TakePhaseOffsetSamps = 45;
	jam.Fx.FollowDepth = true;
	jam.Fx.MonitorSend = 0.25f;
	jam.Fx.Controls["aux"] = {JamFile::KnobJob::Kind::Send};
	jam.Fx.Controls["aux"].MonitorFallback = true;
	loop.FxSend = 0.375f;
	take.Loops.push_back(loop);

	JamFile::Station station;
	station.Name = "station";
	station.StationType = 0;
	station.StationPhaseOffsetSamps = 30;
	station.AllowedMidiChannels = { 1, 3, 16 };
	jam.TriggerHistories.push_back({ "trigger-a", {
		{ 0u, "prior-take", "recorded-take" },
		{ 1u, "recorded-take", "overdub-take" } } });
	jam.TriggerHistories.push_back({ "trigger-b", { { 0u, "other-source", "other-target" } } });
	station.LoopTakes.push_back(take);

	jam.Stations.push_back(station);

	std::stringstream out;
	ASSERT_TRUE(JamFile::ToStream(jam, out));

	auto parsed = JamFile::FromStream(std::move(out));
	ASSERT_TRUE(parsed.has_value());
	ASSERT_EQ("jam\"name\\path", parsed->Name);
	// TimerTicks is legacy metadata; current saves preserve the lossless local
	// absolute sample coordinate instead.
	ASSERT_EQ(0, parsed->TimerTicks);
	ASSERT_EQ(960, parsed->QuantiseSamps);
	ASSERT_EQ(-120, parsed->GlobalPhaseOffsetSamps);
	ASSERT_EQ(utils::Timer::QUANTISE_MULTIPLE, parsed->Quantisation);
	ASSERT_EQ(1, parsed->Stations.size());
	ASSERT_EQ(30, parsed->Stations[0].StationPhaseOffsetSamps);
	ASSERT_EQ(3, parsed->Stations[0].AllowedMidiChannels.size());
	EXPECT_EQ(1, parsed->Stations[0].AllowedMidiChannels[0]);
	EXPECT_EQ(3, parsed->Stations[0].AllowedMidiChannels[1]);
	EXPECT_EQ(16, parsed->Stations[0].AllowedMidiChannels[2]);
	ASSERT_EQ(2u, parsed->TriggerHistories.size());
	EXPECT_EQ("trigger-a", parsed->TriggerHistories[0].TriggerId);
	ASSERT_EQ(2u, parsed->TriggerHistories[0].Takes.size());
	EXPECT_EQ(0u, parsed->TriggerHistories[0].Takes[0].SourceType);
	EXPECT_EQ("prior-take", parsed->TriggerHistories[0].Takes[0].SourceTakeId);
	EXPECT_EQ("recorded-take", parsed->TriggerHistories[0].Takes[0].TargetTakeId);
	EXPECT_EQ(1u, parsed->TriggerHistories[0].Takes[1].SourceType);
	EXPECT_EQ("overdub-take", parsed->TriggerHistories[0].Takes[1].TargetTakeId);
	EXPECT_EQ("trigger-b", parsed->TriggerHistories[1].TriggerId);
	ASSERT_EQ(1u, parsed->TriggerHistories[1].Takes.size());
	EXPECT_EQ("other-target", parsed->TriggerHistories[1].Takes[0].TargetTakeId);
	ASSERT_EQ(1, parsed->Stations[0].LoopTakes.size());
	ASSERT_EQ(45, parsed->Stations[0].LoopTakes[0].TakePhaseOffsetSamps);
	EXPECT_TRUE(parsed->Fx.FollowDepth);
	EXPECT_EQ(parsed->Fx.MonitorSend, 0.25f);
	EXPECT_EQ(parsed->Fx.Controls, jam.Fx.Controls);
	auto& recording = jam.Stations.front().LoopTakes.front();
	recording.FxSend = 0.5f;
	std::stringstream jamBytes;
	EXPECT_FALSE(JamFile::ToStream(jam, jamBytes));
	recording.Loops.front().FxSend = 0;
	ASSERT_TRUE(JamFile::ToStream(jam, jamBytes));
	auto takeMix = JamFile::FromStream(std::move(jamBytes));
	ASSERT_TRUE(takeMix);
	ASSERT_FALSE(takeMix->Stations.empty());
	ASSERT_FALSE(takeMix->Stations.front().LoopTakes.empty());
	EXPECT_FLOAT_EQ(takeMix->Stations.front().LoopTakes.front().FxSend, 0.5f);
	ASSERT_EQ(1, parsed->Stations[0].LoopTakes[0].Loops.size());

	const auto& parsedLoop = parsed->Stations[0].LoopTakes[0].Loops[0];
	EXPECT_FLOAT_EQ(parsedLoop.FxSend, 0.375f);
	ASSERT_EQ("loop\"1.wav", parsedLoop.Name);
	ASSERT_EQ(1.0, parsedLoop.Level);
	ASSERT_EQ(2.0, parsedLoop.Speed);
	ASSERT_EQ(JamFile::LoopMix::MIX_PAN, parsedLoop.Mix.Mix);
	ASSERT_EQ(1, parsedLoop.Mix.Params.index());

	auto panParamsPtr = std::get_if<std::vector<double>>(&parsedLoop.Mix.Params);
	ASSERT_NE(nullptr, panParamsPtr);
	auto panParams = *panParamsPtr;
	ASSERT_EQ(2, panParams.size());
	ASSERT_EQ(1.0, panParams[0]);
	ASSERT_EQ(0.0, panParams[1]);
}

TEST(JamFile, MissingPhaseOffsetsDefaultToZero) {
	auto loop = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop"), std::regex("%INDEX%"), "1");
	auto take = "{\"name\":\"take\",\"loops\":[" + loop + "]}";
	auto station = "{\"name\":\"station\",\"takes\":[" + take + "]}";
	auto str = "{\"name\":\"jam\",\"stations\":[" + station + "]}";

	auto parsed = JamFile::FromStream(std::stringstream(str));

	ASSERT_TRUE(parsed.has_value());
	EXPECT_EQ(0, parsed->GlobalPhaseOffsetSamps);
	ASSERT_EQ(1, parsed->Stations.size());
	EXPECT_EQ(0, parsed->Stations[0].StationPhaseOffsetSamps);
	ASSERT_EQ(1, parsed->Stations[0].LoopTakes.size());
	EXPECT_EQ(0, parsed->Stations[0].LoopTakes[0].TakePhaseOffsetSamps);
}

TEST(JamFile, PreservesLegacySignedTransportOffset) {
	auto str = std::string("{\"name\":\"jam\",\"transportoffsetloopfrac\":-0.25,\"stations\":[]}");
	auto parsed = JamFile::FromStream(std::stringstream(str));

	ASSERT_TRUE(parsed.has_value());
	EXPECT_DOUBLE_EQ(-0.25, parsed->TransportOffsetLoopFrac);
}

TEST(JamFile, CurrentTransportOwnsLocalStateAndIgnoresLegacyNinjamFields)
{
	const auto loop = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop.wav"), std::regex("%INDEX%"), "1");
	const auto take = "{\"name\":\"take\",\"loops\":[" + loop + "]}";
	const auto station = "{\"name\":\"station\",\"takes\":[" + take + "]}";
	const auto text = "{\"formatVersion\":\"0.1.0\",\"name\":\"jam\","
		"\"ninjam\":{\"host\":\"secret.example\",\"pass\":\"secret\"},"
		"\"quantisesamps\":999,\"quantisation\":\"power\",\"globalphaseoffsetsamps\":999,"
		"\"transportoffsetloopfrac\":-0.9,"
		"\"transport\":{\"masterLengthSamps\":100,\"quantiseSamps\":10,\"quantisation\":\"multiple\","
		"\"globalMidiQuantState\":\"all\",\"globalPhaseOffsetSamps\":-20,"
		"\"absoluteSamplePos\":\"1234\",\"transportOffsetLoopFrac\":0.25},"
		"\"stations\":[" + station + "]}";

	auto parsed = JamFile::FromStream(std::stringstream(text));
	ASSERT_TRUE(parsed.has_value());
	EXPECT_FALSE(parsed->Ninjam.has_value());
	EXPECT_EQ(100ul, parsed->MasterLengthSamps);
	EXPECT_EQ(1234ull, parsed->AbsoluteSamplePos);
	EXPECT_EQ(10u, parsed->QuantiseSamps);
	EXPECT_EQ(utils::Timer::QUANTISE_MULTIPLE, parsed->Quantisation);
	EXPECT_EQ(JamFile::GlobalMidiQuantState::All, parsed->GlobalMidiQuantStateValue);
	EXPECT_EQ(-20, parsed->GlobalPhaseOffsetSamps);
	EXPECT_DOUBLE_EQ(0.25, parsed->TransportOffsetLoopFrac);

	const auto missingGrain = std::string("{\"formatVersion\":\"0.1.0\",\"name\":\"jam\","
		"\"transport\":{\"masterLengthSamps\":100,\"absoluteSamplePos\":\"1234\"},"
		"\"stations\":[") + station + "]}";
	EXPECT_FALSE(JamFile::FromStream(std::stringstream(missingGrain)).has_value());

	const auto zeroGrain = std::string("{\"formatVersion\":\"0.1.0\",\"name\":\"jam\","
		"\"transport\":{\"masterLengthSamps\":100,\"quantiseSamps\":0,\"absoluteSamplePos\":\"1234\"},"
		"\"stations\":[") + station + "]}";
	EXPECT_FALSE(JamFile::FromStream(std::stringstream(zeroGrain)).has_value());
}

TEST(JamFile, RoundTripsUninitialisedCurrentTransport)
{
	JamFile jam;
	jam.Name = "station configuration";
	jam.TransportInitialised = false;
	JamFile::Station station;
	station.Name = "station";
	station.StationType = 0u;
	jam.Stations.push_back(std::move(station));

	std::stringstream output;
	ASSERT_TRUE(JamFile::ToStream(jam, output));
	const auto text = output.str();
	EXPECT_NE(std::string::npos, text.find("\"formatVersion\":\"0.3.0\""));
	EXPECT_NE(std::string::npos, text.find("\"initialized\":false"));
	EXPECT_EQ(std::string::npos, text.find("\"masterLengthSamps\""));

	auto parsed = JamFile::FromStream(std::move(output));
	ASSERT_TRUE(parsed.has_value());
	EXPECT_FALSE(parsed->TransportInitialised);
	EXPECT_EQ(1u, parsed->Stations.size());

	const auto loop = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop.wav"), std::regex("%INDEX%"), "0");
	const auto malformed = std::string("{\"formatVersion\":\"0.2.0\",\"name\":\"jam\","
		"\"transport\":{\"initialized\":false},\"stations\":[{\"name\":\"station\","
		"\"takes\":[{\"name\":\"take\",\"loops\":[") + loop + "]}]}]}";
	EXPECT_FALSE(JamFile::FromStream(std::stringstream(malformed)).has_value());
}

TEST(JamFile, RoundTripsTakeAndStationAudioRoutes)
{
	const auto loop = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop.wav"), std::regex("%INDEX%"), "1");
	const auto text = "{\"formatVersion\":\"0.1.0\",\"name\":\"jam\","
		"\"transport\":{\"masterLengthSamps\":100,\"quantiseSamps\":1,\"absoluteSamplePos\":\"0\"},"
		"\"stations\":[{\"name\":\"station\",\"takes\":[{\"name\":\"take\",\"loops\":[" + loop +
		"],\"audioRoutes\":[{\"input\":0,\"outputs\":[1,0]}]}],"
		"\"audioRoutes\":[{\"input\":0,\"outputs\":[1]}]}]}";
	auto parsed = JamFile::FromStream(std::stringstream(text));
	ASSERT_TRUE(parsed.has_value());
	ASSERT_EQ(1u, parsed->Stations.size());
	EXPECT_TRUE(parsed->Stations[0].HasAudioRoutes);
	EXPECT_TRUE(parsed->Stations[0].LoopTakes[0].HasAudioRoutes);
	ASSERT_EQ(1u, parsed->Stations[0].AudioRoutes.size());
	ASSERT_EQ((std::vector<unsigned long>{1}), parsed->Stations[0].AudioRoutes[0]);
	ASSERT_EQ((std::vector<unsigned long>{1, 0}), parsed->Stations[0].LoopTakes[0].AudioRoutes[0]);

	std::stringstream output;
	ASSERT_TRUE(JamFile::ToStream(parsed.value(), output));
	auto roundTrip = JamFile::FromStream(std::move(output));
	ASSERT_TRUE(roundTrip.has_value());
	EXPECT_EQ(parsed->Stations[0].LoopTakes[0].AudioRoutes, roundTrip->Stations[0].LoopTakes[0].AudioRoutes);
}

TEST(JamFile, RoundTripsStationAndTakeMixerLevels)
{
	const auto loop = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop.wav"), std::regex("%INDEX%"), "1");
	const auto text = "{\"formatVersion\":\"0.2.0\",\"name\":\"jam\","
		"\"transport\":{\"masterLengthSamps\":100,\"quantiseSamps\":1,\"absoluteSamplePos\":\"0\"},"
		"\"stations\":[{\"name\":\"station\",\"masterLevel\":0.31,\"busLevels\":[1.0,0.51],\"takes\":[{\"name\":\"take\",\"masterLevel\":0.61,\"busLevels\":[1.0,0.71],\"loops\":[" + loop + "]}]}]}";
	auto parsed = JamFile::FromStream(std::stringstream(text));
	ASSERT_TRUE(parsed.has_value());
	ASSERT_EQ(1u, parsed->Stations.size());
	EXPECT_DOUBLE_EQ(0.31, parsed->Stations[0].MasterLevel);
	EXPECT_EQ((std::vector<double>{ 1.0, 0.51 }), parsed->Stations[0].BusLevels);
	ASSERT_EQ(1u, parsed->Stations[0].LoopTakes.size());
	EXPECT_DOUBLE_EQ(0.61, parsed->Stations[0].LoopTakes[0].MasterLevel);
	EXPECT_EQ((std::vector<double>{ 1.0, 0.71 }), parsed->Stations[0].LoopTakes[0].BusLevels);

	std::stringstream serialized;
	ASSERT_TRUE(JamFile::ToStream(parsed.value(), serialized));
	auto roundTrip = JamFile::FromStream(std::move(serialized));
	ASSERT_TRUE(roundTrip.has_value());
	EXPECT_DOUBLE_EQ(0.31, roundTrip->Stations[0].MasterLevel);
	EXPECT_EQ((std::vector<double>{ 1.0, 0.51 }), roundTrip->Stations[0].BusLevels);
	EXPECT_DOUBLE_EQ(0.61, roundTrip->Stations[0].LoopTakes[0].MasterLevel);
	EXPECT_EQ((std::vector<double>{ 1.0, 0.71 }), roundTrip->Stations[0].LoopTakes[0].BusLevels);
}

TEST(JamFile, DistinguishesMissingAndExplicitlyEmptyAudioRoutes)
{
	const auto loop = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop.wav"), std::regex("%INDEX%"), "1");
	const auto take = "{\"name\":\"take\",\"loops\":[" + loop + "]}";
	const auto missingText = std::string("{\"name\":\"jam\",\"stations\":[{\"name\":\"station\",\"takes\":[") + take + "]}]}";
	auto missing = JamFile::FromStream(std::stringstream(missingText));
	ASSERT_TRUE(missing.has_value());
	ASSERT_EQ(1u, missing->Stations.size());
	EXPECT_FALSE(missing->Stations[0].HasAudioRoutes);

	const auto emptyText = std::string("{\"name\":\"jam\",\"stations\":[{\"name\":\"station\",\"takes\":[") + take + "],\"audioRoutes\":[]}]}" ;
	auto empty = JamFile::FromStream(std::stringstream(emptyText));
	ASSERT_TRUE(empty.has_value());
	ASSERT_EQ(1u, empty->Stations.size());
	EXPECT_TRUE(empty->Stations[0].HasAudioRoutes);
	EXPECT_TRUE(empty->Stations[0].AudioRoutes.empty());

	std::stringstream serialized;
	ASSERT_TRUE(JamFile::ToStream(empty.value(), serialized));
	EXPECT_NE(std::string::npos, serialized.str().find("\"audioRoutes\":[]"));
}

TEST(JamFile, ValidatesAudioRoutesAtBothOwnerLevels)
{
	const auto parse = [](const std::string& field)
	{
		return Json::FromStream(std::stringstream(R"({"name":"routed")" + field + "}"));
	};
	for (const auto& value : {R"(true)", R"([1])", R"([{"input":0,"outputs":true}])",
		R"([{"input":0,"outputs":[]},{"input":0,"outputs":[]}])", R"([{"input":0,"outputs":[1,1]}])",
		R"([{"input":0,"outputs":[-1]}])"})
	{
		SCOPED_TRACE(value);
		const auto json = parse(std::string(R"(,"audioRoutes":)") + value);
		ASSERT_TRUE(json);
		const auto& owner = std::get<Json::JsonPart>(*json);
		EXPECT_FALSE(JamFile::Station::FromJson(owner));
		EXPECT_FALSE(JamFile::LoopTake::FromJson(owner));
	}

	const auto check = [&]<typename Owner>(std::size_t limit)
	{
		const auto missing = parse("");
		const auto empty = parse(R"(,"audioRoutes":[])");
		ASSERT_TRUE(missing);
		ASSERT_TRUE(empty);
		const auto absent = Owner::FromJson(std::get<Json::JsonPart>(*missing));
		const auto disconnected = Owner::FromJson(std::get<Json::JsonPart>(*empty));
		ASSERT_TRUE(absent);
		ASSERT_TRUE(disconnected);
		EXPECT_FALSE(absent->HasAudioRoutes);
		EXPECT_TRUE(disconnected->HasAudioRoutes);
		EXPECT_TRUE(disconnected->AudioRoutes.empty());

		const auto row = [&](std::size_t input, std::size_t output)
		{
			return parse(R"(,"audioRoutes":[{"input":)" + std::to_string(input)
				+ R"(,"outputs":[)" + std::to_string(output) + "]}]");
		};
		const auto maxInput = limit - 1u;
		const auto maxOutput = JamFile::MaxAudioRouteChannels - 1u;
		const auto valid = row(maxInput, maxOutput);
		const auto invalidInput = row(limit, maxOutput);
		const auto invalidOutput = row(maxInput, JamFile::MaxAudioRouteChannels);
		ASSERT_TRUE(valid);
		ASSERT_TRUE(invalidInput);
		ASSERT_TRUE(invalidOutput);
		const auto routed = Owner::FromJson(std::get<Json::JsonPart>(*valid));
		ASSERT_TRUE(routed);
		ASSERT_EQ(limit, routed->AudioRoutes.size());
		EXPECT_TRUE(routed->HasAudioRoutes);
		EXPECT_EQ((std::vector<unsigned long>{static_cast<unsigned long>(maxOutput)}), routed->AudioRoutes.back());
		EXPECT_FALSE(Owner::FromJson(std::get<Json::JsonPart>(*invalidInput)));
		EXPECT_FALSE(Owner::FromJson(std::get<Json::JsonPart>(*invalidOutput)));
	};
	check.operator()<JamFile::Station>(JamFile::MaxAudioRouteChannels);
	check.operator()<JamFile::LoopTake>(JamFile::MaxLoopsPerTake);
}

TEST(JamFile, SignedTransportOffsetClampsEndpointsAndDefaultsMissingToZero) {
	for (const auto [serialized, expected] : {
		std::pair{ "-2", -1.0 },
		std::pair{ "-1", -1.0 },
		std::pair{ "-0.25", -0.25 },
		std::pair{ "0", 0.0 },
		std::pair{ "0.25", 0.25 },
		std::pair{ "1", 1.0 },
		std::pair{ "2", 1.0 } })
	{
		auto str = std::string("{\"name\":\"jam\",\"transportoffsetloopfrac\":")
			+ serialized + ",\"stations\":[]}";
		auto parsed = JamFile::FromStream(std::stringstream(str));
		ASSERT_TRUE(parsed.has_value());
		EXPECT_DOUBLE_EQ(expected, parsed->TransportOffsetLoopFrac);

		std::stringstream output;
		ASSERT_TRUE(JamFile::ToStream(parsed.value(), output));
		// A manifest with no constructible station is intentionally rejected at
		// load time, even though the DTO can still be serialised.
		EXPECT_FALSE(JamFile::FromStream(std::move(output)).has_value());
	}

	auto missing = JamFile::FromStream(std::stringstream("{\"name\":\"jam\",\"stations\":[]}"));
	ASSERT_TRUE(missing.has_value());
	EXPECT_DOUBLE_EQ(0.0, missing->TransportOffsetLoopFrac);
}

TEST(JamFile, MissingMidiQuantFieldsDefaultToOffDisabledQuarter) {
	auto loop = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop"), std::regex("%INDEX%"), "1");
	auto take = "{\"name\":\"take\",\"loops\":[" + loop + "]}";
	auto station = "{\"name\":\"station\",\"takes\":[" + take + "]}";
	auto str = "{\"name\":\"jam\",\"stations\":[" + station + "]}";

	auto parsed = JamFile::FromStream(std::stringstream(str));

	ASSERT_TRUE(parsed.has_value());
	EXPECT_EQ(JamFile::GlobalMidiQuantState::Off, parsed->GlobalMidiQuantStateValue);
	ASSERT_EQ(1, parsed->Stations.size());
	ASSERT_EQ(1, parsed->Stations[0].LoopTakes.size());
	EXPECT_FALSE(parsed->Stations[0].LoopTakes[0].MidiQuantEnabled);
	EXPECT_EQ(2, parsed->Stations[0].LoopTakes[0].MidiQuantFraction);
}

TEST(JamFile, ParsesMidiQuantFieldsPerTakeAndGlobalStateString) {
	auto loop = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop"), std::regex("%INDEX%"), "1");
	auto take = "{\"name\":\"take\",\"midiquantenabled\":true,\"midiquantfraction\":2,\"takephaseoffsetsamps\":7,\"loops\":[" + loop + "]}";
	auto station = "{\"name\":\"station\",\"takes\":[" + take + "]}";
	auto str = "{\"name\":\"jam\",\"globalmidiquantstate\":\"all\",\"stations\":[" + station + "]}";

	auto parsed = JamFile::FromStream(std::stringstream(str));

	ASSERT_TRUE(parsed.has_value());
	EXPECT_EQ(JamFile::GlobalMidiQuantState::All, parsed->GlobalMidiQuantStateValue);
	ASSERT_EQ(1, parsed->Stations.size());
	ASSERT_EQ(1, parsed->Stations[0].LoopTakes.size());
	EXPECT_TRUE(parsed->Stations[0].LoopTakes[0].MidiQuantEnabled);
	EXPECT_EQ(2, parsed->Stations[0].LoopTakes[0].MidiQuantFraction);
	EXPECT_EQ(7, parsed->Stations[0].LoopTakes[0].TakePhaseOffsetSamps);
}

TEST(JamFile, ParsesGlobalMidiQuantStateNumericFallbackToMixed) {
	auto loop = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop"), std::regex("%INDEX%"), "1");
	auto take = "{\"name\":\"take\",\"loops\":[" + loop + "]}";
	auto station = "{\"name\":\"station\",\"takes\":[" + take + "]}";
	auto str = "{\"name\":\"jam\",\"globalmidiquantstate\":99,\"stations\":[" + station + "]}";

	auto parsed = JamFile::FromStream(std::stringstream(str));

	ASSERT_TRUE(parsed.has_value());
	EXPECT_EQ(JamFile::GlobalMidiQuantState::Mixed, parsed->GlobalMidiQuantStateValue);
}

TEST(JamFile, RoundTripsMidiQuantFieldsAndGlobalState) {
	JamFile jam;
	jam.Version = JamFile::VERSION_V;
	jam.Name = "jam";
	jam.GlobalMidiQuantStateValue = JamFile::GlobalMidiQuantState::Off;

	JamFile::Loop loop;
	loop.Name = "loop.wav";
	loop.Length = 220;
	loop.Index = 0;
	loop.MasterLoopCount = 0;
	loop.Level = 1.0;
	loop.Speed = 1.0;
	loop.MuteGroups = 0;
	loop.SelectGroups = 0;
	loop.Muted = false;
	loop.Mix.Mix = JamFile::LoopMix::MIX_PAN;
	loop.Mix.Params = std::vector<double>{ 0.5, 0.5 };

	JamFile::LoopTake take;
	take.Name = "take";
	take.MidiQuantEnabled = true;
	take.MidiQuantFraction = 3;
	take.TakePhaseOffsetSamps = -9;
	take.Loops.push_back(loop);

	JamFile::Station station;
	station.Name = "station";
	station.StationType = 0;
	station.LoopTakes.push_back(take);

	jam.Stations.push_back(station);

	std::stringstream out;
	ASSERT_TRUE(JamFile::ToStream(jam, out));

	auto parsed = JamFile::FromStream(std::move(out));
	ASSERT_TRUE(parsed.has_value());
	EXPECT_EQ(JamFile::GlobalMidiQuantState::Off, parsed->GlobalMidiQuantStateValue);
	ASSERT_EQ(1, parsed->Stations.size());
	ASSERT_EQ(1, parsed->Stations[0].LoopTakes.size());
	EXPECT_TRUE(parsed->Stations[0].LoopTakes[0].MidiQuantEnabled);
	EXPECT_EQ(3, parsed->Stations[0].LoopTakes[0].MidiQuantFraction);
	EXPECT_EQ(-9, parsed->Stations[0].LoopTakes[0].TakePhaseOffsetSamps);
}

TEST(JamFile, MidiQuantFractionOutOfRangeClamps) {
	auto loop = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop"), std::regex("%INDEX%"), "1");
	auto take = "{\"name\":\"take\",\"midiquantfraction\":999,\"loops\":[" + loop + "]}";
	auto station = "{\"name\":\"station\",\"takes\":[" + take + "]}";
	auto str = "{\"name\":\"jam\",\"stations\":[" + station + "]}";

	auto parsed = JamFile::FromStream(std::stringstream(str));

	ASSERT_TRUE(parsed.has_value());
	ASSERT_EQ(1, parsed->Stations.size());
	ASSERT_EQ(1, parsed->Stations[0].LoopTakes.size());
	EXPECT_LE(parsed->Stations[0].LoopTakes[0].MidiQuantFraction, 5);
}

TEST(JamFile, ParsesSignedPhaseOffsets) {
	auto loop = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop"), std::regex("%INDEX%"), "1");
	auto take = "{\"name\":\"take\",\"takephaseoffsetsamps\":-7,\"loops\":[" + loop + "]}";
	auto station = "{\"name\":\"station\",\"stationphaseoffsetsamps\":-11,\"takes\":[" + take + "]}";
	auto str = "{\"name\":\"jam\",\"globalphaseoffsetsamps\":-13,\"stations\":[" + station + "]}";

	auto parsed = JamFile::FromStream(std::stringstream(str));

	ASSERT_TRUE(parsed.has_value());
	EXPECT_EQ(-13, parsed->GlobalPhaseOffsetSamps);
	ASSERT_EQ(1, parsed->Stations.size());
	EXPECT_EQ(-11, parsed->Stations[0].StationPhaseOffsetSamps);
	ASSERT_EQ(1, parsed->Stations[0].LoopTakes.size());
	EXPECT_EQ(-7, parsed->Stations[0].LoopTakes[0].TakePhaseOffsetSamps);
}

TEST(JamFile, ParsesOverlargePhaseOffsetsWithinInt32Bounds) {
	auto loop = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop"), std::regex("%INDEX%"), "1");
	auto take = "{\"name\":\"take\",\"takephaseoffsetsamps\":4294967296,\"loops\":[" + loop + "]}";
	auto station = "{\"name\":\"station\",\"stationphaseoffsetsamps\":-4294967296,\"takes\":[" + take + "]}";
	auto str = "{\"name\":\"jam\",\"globalphaseoffsetsamps\":4294967296,\"stations\":[" + station + "]}";

	auto parsed = JamFile::FromStream(std::stringstream(str));

	ASSERT_TRUE(parsed.has_value());
	EXPECT_EQ((std::numeric_limits<std::int32_t>::max)(), parsed->GlobalPhaseOffsetSamps);
	EXPECT_EQ((std::numeric_limits<std::int32_t>::min)(), parsed->Stations[0].StationPhaseOffsetSamps);
	EXPECT_EQ((std::numeric_limits<std::int32_t>::max)(), parsed->Stations[0].LoopTakes[0].TakePhaseOffsetSamps);
}
TEST(JamFile, RoundTripsVstStateBlob) {
	const std::vector<std::uint8_t> stateBlob{ 0x00, 0xff, 0x10, 0x41, 0x42, 0x43, 0x64 };

	JamFile::VstEntry entry;
	entry.Path = "C:\\Plugins\\Example.dll";
	entry.Bypass = false;
	entry.State = JamFile::VstEntry::EncodeState(stateBlob);
	entry.Id = "loop-state-plugin";

	JamFile::Loop loop;
	loop.Name = "loop.wav";
	loop.Length = 220;
	loop.Index = 0;
	loop.MasterLoopCount = 0;
	loop.Level = 1.0;
	loop.Speed = 1.0;
	loop.MuteGroups = 0;
	loop.SelectGroups = 0;
	loop.Muted = false;
	loop.Mix.Mix = JamFile::LoopMix::MIX_PAN;
	loop.Mix.Params = std::vector<double>{ 0.5, 0.5 };
	loop.VstChain.push_back(entry);

	JamFile::LoopTake take;
	take.Name = "take";
	take.Loops.push_back(loop);

	JamFile::Station station;
	station.Name = "station";
	station.StationType = 0;
	station.LoopTakes.push_back(take);

	JamFile jam;
	jam.Version = JamFile::VERSION_V;
	jam.Name = "jam";
	jam.Stations.push_back(station);

	std::stringstream out;
	ASSERT_TRUE(JamFile::ToStream(jam, out));

	auto parsed = JamFile::FromStream(std::move(out));
	ASSERT_TRUE(parsed.has_value());
	ASSERT_EQ(1, parsed->Stations.size());
	ASSERT_EQ(1, parsed->Stations[0].LoopTakes.size());
	ASSERT_EQ(1, parsed->Stations[0].LoopTakes[0].Loops.size());

	const auto& parsedLoop = parsed->Stations[0].LoopTakes[0].Loops[0];
	ASSERT_EQ(1, parsedLoop.VstChain.size());
	ASSERT_EQ(entry.Path, parsedLoop.VstChain[0].Path);
	ASSERT_FALSE(parsedLoop.VstChain[0].State.empty());
	ASSERT_EQ(stateBlob, parsedLoop.VstChain[0].DecodeState());
}

TEST(JamFile, SerializesEmptyVstStateField) {
	JamFile::VstEntry entry;
	entry.Path = "C:/Plugins/Example.dll";
	entry.Bypass = false;
	entry.State = "";

	JamFile::Station station;
	station.Name = "station";
	station.StationType = 0;
	station.VstChain.push_back(entry);

	JamFile jam;
	jam.Version = JamFile::VERSION_V;
	jam.Name = "jam";
	jam.Stations.push_back(station);

	std::stringstream out;
	ASSERT_TRUE(JamFile::ToStream(jam, out));

	const auto json = out.str();
	ASSERT_NE(std::string::npos, json.find("\"state\":\"\""));

	auto parsed = JamFile::FromStream(std::move(out));
	ASSERT_TRUE(parsed.has_value());
	ASSERT_EQ(1, parsed->Stations.size());
	ASSERT_EQ(1, parsed->Stations[0].VstChain.size());
	ASSERT_EQ("", parsed->Stations[0].VstChain[0].State);
}

TEST(JamFile, RoundTripsStationWithNoTakesAndVstChain) {
	JamFile::VstEntry entry;
	entry.Path = "C:/Plugins/Example.dll";
	entry.Bypass = false;
	entry.State = "dGVzdA==";

	JamFile::Station station;
	station.Name = "HiHat";
	station.StationType = 0;
	station.VstChain.push_back(entry);

	JamFile jam;
	jam.Version = JamFile::VERSION_V;
	jam.Name = "export";
	jam.Stations.push_back(station);

	std::stringstream out;
	ASSERT_TRUE(JamFile::ToStream(jam, out));

	auto parsed = JamFile::FromStream(std::move(out));
	ASSERT_TRUE(parsed.has_value());
	ASSERT_EQ(1, parsed->Stations.size());
	ASSERT_EQ("HiHat", parsed->Stations[0].Name);
	ASSERT_TRUE(parsed->Stations[0].LoopTakes.empty());
	EXPECT_EQ(JamFile::VstRackMode::SharedStation, parsed->Stations[0].RackMode);
	EXPECT_FALSE(parsed->Stations[0].RackTemplate);
	EXPECT_FALSE(parsed->Stations[0].ActiveRack);
	EXPECT_TRUE(parsed->Stations[0].LiveTakeRacks.empty());
	EXPECT_TRUE(parsed->Stations[0].LiveLoopRacks.empty());
	ASSERT_EQ(1, parsed->Stations[0].VstChain.size());
	ASSERT_EQ(entry.Path, parsed->Stations[0].VstChain[0].Path);
	ASSERT_EQ(entry.State, parsed->Stations[0].VstChain[0].State);
}

TEST(JamFile, RackTemplateAndBothLiveDepthsRoundTripWithOrderedIndependentState)
{
	std::vector<JamFile::VstEntry> entries(3u);
	for (std::size_t index = 0u; index < entries.size(); ++index)
	{
		auto& entry = entries[index];
		entry.Path = "C:/Plugins/Processor-" + std::to_string(index) + ".vst3";
		entry.Id = "processor-" + std::to_string(index);
		entry.State = JamFile::VstEntry::EncodeState({static_cast<std::uint8_t>(index + 1u), 0xA5u});
		entry.Bypass = index == 1u;
		entry.AudioEnabled = index != 2u;
		entry.MidiEnabled = index != 1u;
	}

	const auto group = [&](const std::string& id) {
		auto copy = entries;
		for (auto& entry : copy)
		{
			entry.Id = id + "-" + entry.Id;
			entry.GroupId = id;
		}
		return copy;
	};
	JamFile::Station station;
	station.Id = "station";
	station.Name = "Keys";
	station.StationType = 0;
	station.RackMode = JamFile::VstRackMode::NewRackPerLoop;
	station.RackTemplate = entries;
	station.ActiveRack = JamFile::VstRackGroup{15u, group("active")};
	station.ActiveRack->Entries[0].State = JamFile::VstEntry::EncodeState({0xB5u});
	station.VstChain = group("station-a");
	const auto second = group("station-b");
	station.VstChain.insert(station.VstChain.end(), second.begin(), second.end());
	station.MidiChannelRoutes[1].PluginIds = {station.VstChain[0].Id};
	station.MidiChannelRoutes[3].PluginIds = {station.VstChain[3].Id};
	station.LiveTakeRacks = {{7u, group("live-take")}};
	station.LiveLoopRacks = {{12u, group("live-loop")}};
	JamFile jam;
	jam.Version = JamFile::VERSION_V;
	jam.Name = "export";
	jam.Stations.push_back(station);
	std::stringstream manifest;
	ASSERT_TRUE(JamFile::ToStream(jam, manifest));
	const auto parsed = JamFile::FromStream(std::move(manifest));
	ASSERT_TRUE(parsed);
	ASSERT_EQ(1u, parsed->Stations.size());

	const auto compare = [](const auto& expect, const auto& actual) {
		ASSERT_EQ(expect.size(), actual.size());
		for (std::size_t index = 0u; index < expect.size(); ++index)
		{
			EXPECT_EQ(expect[index].Path, actual[index].Path);
			EXPECT_EQ(expect[index].Id, actual[index].Id);
			EXPECT_EQ(expect[index].GroupId, actual[index].GroupId);
			EXPECT_EQ(expect[index].DecodeState(), actual[index].DecodeState());
			EXPECT_EQ(expect[index].Bypass, actual[index].Bypass);
			EXPECT_EQ(expect[index].AudioEnabled, actual[index].AudioEnabled);
			EXPECT_EQ(expect[index].MidiEnabled, actual[index].MidiEnabled);
		}
	};
	const auto& saved = parsed->Stations.front();
	EXPECT_EQ(station.RackMode, saved.RackMode);
	ASSERT_TRUE(saved.RackTemplate);
	compare(entries, *saved.RackTemplate);
	ASSERT_TRUE(saved.ActiveRack);
	EXPECT_EQ(station.ActiveRack->Channel, saved.ActiveRack->Channel);
	compare(station.ActiveRack->Entries, saved.ActiveRack->Entries);
	EXPECT_FALSE(saved.AdoptLegacyRack);
	compare(station.VstChain, saved.VstChain);
	EXPECT_EQ(station.MidiChannelRoutes, saved.MidiChannelRoutes);
	ASSERT_EQ(1u, saved.LiveTakeRacks.size());
	ASSERT_EQ(1u, saved.LiveLoopRacks.size());
	EXPECT_EQ(7u, saved.LiveTakeRacks.front().Channel);
	EXPECT_EQ(12u, saved.LiveLoopRacks.front().Channel);
	compare(station.LiveTakeRacks.front().Entries, saved.LiveTakeRacks.front().Entries);
	compare(station.LiveLoopRacks.front().Entries, saved.LiveLoopRacks.front().Entries);
}

TEST(JamFile, SavesActiveFxTemplateWithoutStoreAndDistinguishesLegacyAdoption)
{
	JamFile::VstEntry effect;
	effect.Path = "Effect.vst3";
	effect.Id = "effect-slot";
	effect.GroupId = "active-group";
	effect.MidiEnabled = false;
	effect.State = JamFile::VstEntry::EncodeState({0x57u});

	JamFile::Station station{};
	station.Name = "Before Store";
	station.ActiveRack = JamFile::VstRackGroup{0u, {effect}};
	JamFile::Station legacy = station;
	legacy.Name = "Older JAM";
	legacy.ActiveRack.reset();
	legacy.AdoptLegacyRack = true;
	legacy.RackMode = JamFile::VstRackMode::NewRackPerTake;
	legacy.LiveTakeRacks = {{8u, {effect}}, {3u, {effect}}};
	auto emptyTemplate = legacy;
	emptyTemplate.Name = "No Active Rack";
	emptyTemplate.AdoptLegacyRack = false;
	auto duplicateSlotIds = station;
	duplicateSlotIds.Name = "Invalid Active Rack";
	duplicateSlotIds.ActiveRack->Entries.push_back(effect);

	JamFile jam{};
	jam.Version = JamFile::VERSION_V;
	jam.Name = "Templates";
	jam.Stations = {station, legacy, emptyTemplate, duplicateSlotIds};
	std::stringstream output;
	ASSERT_TRUE(JamFile::ToStream(jam, output));
	const auto restored = JamFile::FromStream(std::move(output));
	ASSERT_TRUE(restored);
	ASSERT_EQ(4u, restored->Stations.size());
	const auto& beforeStore = restored->Stations[0];
	EXPECT_FALSE(beforeStore.RackTemplate);
	EXPECT_FALSE(beforeStore.AdoptLegacyRack);
	ASSERT_TRUE(beforeStore.ActiveRack);
	EXPECT_EQ(0u, beforeStore.ActiveRack->Channel);
	ASSERT_EQ(1u, beforeStore.ActiveRack->Entries.size());
	EXPECT_EQ(effect.State, beforeStore.ActiveRack->Entries.front().State);
	EXPECT_FALSE(beforeStore.ActiveRack->Entries.front().MidiEnabled);

	const auto& older = restored->Stations[1];
	EXPECT_TRUE(older.AdoptLegacyRack);
	EXPECT_FALSE(older.ActiveRack);
	ASSERT_EQ(2u, older.LiveTakeRacks.size());
	EXPECT_EQ(8u, older.LiveTakeRacks[0].Channel);
	EXPECT_EQ(3u, older.LiveTakeRacks[1].Channel);
	const auto& empty = restored->Stations[2];
	EXPECT_FALSE(empty.AdoptLegacyRack);
	EXPECT_FALSE(empty.ActiveRack);
	EXPECT_EQ(2u, empty.LiveTakeRacks.size());
	EXPECT_FALSE(restored->Stations[3].ActiveRack);
}

TEST(JamFile, DefaultJsonIncludesNinjamConnectionIdentity) {
	auto parsed = JamFile::FromStream(std::stringstream(JamFile::DefaultJson));
	ASSERT_TRUE(parsed.has_value());
	ASSERT_TRUE(parsed->Ninjam.has_value());
	ASSERT_FALSE(parsed->Ninjam->Host.empty());
	ASSERT_FALSE(parsed->Ninjam->User.empty());
	ASSERT_EQ(1u, parsed->Stations.size());
	EXPECT_TRUE(parsed->Stations[0].LoopTakes.empty());
}

TEST(JamFile, NinjamConfigParsesOptionalBpmAndBpi) {
	auto str = std::string("{\"host\":\"h\",\"user\":\"u\",\"pass\":\"\",\"workdir\":\"\",\"bpm\":120.5,\"bpi\":16}");
	auto json = std::get<Json::JsonPart>(Json::FromStream(std::stringstream(str)).value());
	auto cfg = JamFile::NinjamConfig::FromJson(json);

	ASSERT_TRUE(cfg.has_value());
	ASSERT_TRUE(cfg->Bpm.has_value());
	ASSERT_DOUBLE_EQ(120.5, cfg->Bpm.value());
	ASSERT_TRUE(cfg->Bpi.has_value());
	ASSERT_EQ(16u, cfg->Bpi.value());
}

TEST(JamFile, NinjamConfigOmitsBpmAndBpiWhenAbsent) {
	auto str = std::string("{\"host\":\"h\",\"user\":\"u\",\"pass\":\"\",\"workdir\":\"\"}");
	auto json = std::get<Json::JsonPart>(Json::FromStream(std::stringstream(str)).value());
	auto cfg = JamFile::NinjamConfig::FromJson(json);

	ASSERT_TRUE(cfg.has_value());
	ASSERT_FALSE(cfg->Bpm.has_value());
	ASSERT_FALSE(cfg->Bpi.has_value());
}

TEST(JamFile, VersionPolicyAndMalformedRootsAreStrict)
{
	const auto loop = std::regex_replace(std::regex_replace(LoopString, std::regex("%NAME%"), "loop.wav"), std::regex("%INDEX%"), "1");
	const auto station = "{\"name\":\"station\",\"takes\":[{\"name\":\"take\",\"loops\":[" + loop + "]}]}";
	auto document = [&](const std::string& version, const std::string& absolute = "42")
	{
		return "{\"formatVersion\":\"" + version + "\",\"name\":\"jam\",\"transport\":{\"masterLengthSamps\":100,\"quantiseSamps\":1,\"absoluteSamplePos\":\"" + absolute + "\"},\"stations\":[" + station + "]}";
	};
	EXPECT_TRUE(JamFile::FromStream(std::stringstream(document("0.0.9"))).has_value());
	EXPECT_TRUE(JamFile::FromStream(std::stringstream(document("0.2.0"))).has_value());
	EXPECT_FALSE(JamFile::FromStream(std::stringstream(document("1.0.0"))).has_value());
	EXPECT_FALSE(JamFile::FromStream(std::stringstream(document("bad"))).has_value());
	EXPECT_FALSE(JamFile::FromStream(std::stringstream(document("0.1.0", "+42"))).has_value());
	EXPECT_FALSE(JamFile::FromStream(std::stringstream(document("0.1.0") + " trailing")).has_value());
}

TEST(JamFile, RejectsTraversalAndInvalidLoopBoundsBeforeSidecarLoad)
{
	const auto malformed = std::string("{\"name\":\"../outside.wav\",\"length\":100,\"mix\":{\"type\":\"pan\",\"chans\":[0.5]}}");
	auto parsed = Json::FromStream(std::stringstream(malformed));
	ASSERT_TRUE(parsed.has_value());
	EXPECT_FALSE(JamFile::Loop::FromJson(std::get<Json::JsonPart>(*parsed)).has_value());

	const auto oversized = std::string("{\"name\":\"loop.wav\",\"length\":2147483648,\"mix\":{\"type\":\"pan\",\"chans\":[0.5]}}");
	parsed = Json::FromStream(std::stringstream(oversized));
	ASSERT_TRUE(parsed.has_value());
	EXPECT_FALSE(JamFile::Loop::FromJson(std::get<Json::JsonPart>(*parsed)).has_value());
}

TEST(JamFile, MidiStreamOverridesRoundTripAndAbsentFieldsInherit)
{
	JamFile jam{};
	jam.Version = JamFile::VERSION_V;
	jam.Name = "override";
	JamFile::Station station{};
	station.Name = "station";
	JamFile::LoopTake take{};
	take.Name = "take";
	JamFile::MidiStream first{ "first.jmid", 0u, "device", 480u, 0u };
	first.MidiQuantEnabled = false;
	first.MidiQuantFraction = 6;
	first.PhaseOffsetSamps = -17;
	first.Arp.emplace();
	first.Arp->Enabled = false;
	first.Arp->Count = 2;
	first.Arp->Retrigger = true;
	first.Arp->StartStep = 1;
	first.Arp->FirstCellDelay = 370000;
	first.Arp->Steps[0] = {5, {1, 0, 127}, {25, 0, 100}, 11};
	take.MidiStreams.push_back(first);
	take.MidiStreams.push_back({ "second.jmid", 1u, "device", 480u, 0u });
	station.LoopTakes.push_back(take);
	jam.Stations.push_back(station);
	std::stringstream output;
	ASSERT_TRUE(JamFile::ToStream(jam, output));
	const auto saved = output.str();
	auto restored = JamFile::FromStream(std::move(output));
	ASSERT_TRUE(restored.has_value());
	ASSERT_EQ(2u, restored->Stations[0].LoopTakes[0].MidiStreams.size());
	const auto& streams = restored->Stations[0].LoopTakes[0].MidiStreams;
	EXPECT_EQ(first.Arp, streams[0].Arp);
	EXPECT_FALSE(streams[1].Arp);
	for (const std::string key : {"mask", "version", "gate", "gates", "rankOffset"})
	{
		auto invalid = saved;
		const auto at = invalid.find("\"" + key + "\"", invalid.find("\"arp\""));
		ASSERT_NE(at, std::string::npos);
		invalid.insert(invalid.find_first_of("0123456789", at), "9");
		const auto loaded = JamFile::FromStream(std::stringstream(invalid));
		ASSERT_TRUE(loaded);
		EXPECT_FALSE(loaded->Stations.at(0).LoopTakes.at(0).MidiStreams.at(0).Arp);
	}
	for (const std::string key : {"rankOffset", "retrigger", "startStep", "firstCellDelay"})
	{
		auto invalid = saved;
		const auto at = invalid.find("\"" + key + "\"", invalid.find("\"arp\""));
		ASSERT_NE(at, std::string::npos);
		const auto start = invalid.find(':', at) + 1;
		invalid.replace(start, invalid.find_first_of(",}", start) - start, "\"invalid\"");
		const auto loaded = JamFile::FromStream(std::stringstream(invalid));
		ASSERT_TRUE(loaded);
		const auto& restoredStreams = loaded->Stations.at(0).LoopTakes.at(0).MidiStreams;
		ASSERT_EQ(2u, restoredStreams.size());
		EXPECT_FALSE(restoredStreams.front().Arp);
		EXPECT_EQ("first.jmid", restoredStreams.front().SidecarPath);
		EXPECT_EQ("second.jmid", restoredStreams.back().SidecarPath);
	}
	EXPECT_EQ(first.MidiQuantEnabled, streams[0].MidiQuantEnabled);
	EXPECT_EQ(first.MidiQuantFraction, streams[0].MidiQuantFraction);
	EXPECT_EQ(first.PhaseOffsetSamps, streams[0].PhaseOffsetSamps);
	EXPECT_FALSE(streams[1].MidiQuantEnabled.has_value());
	EXPECT_FALSE(streams[1].MidiQuantFraction.has_value());
	EXPECT_FALSE(streams[1].PhaseOffsetSamps.has_value());
}

TEST(JamFile, CapturedTakeAndLoopRackOwnersRoundTripTheirExactMidiStream)
{
	JamFile jam{};
	jam.Version = JamFile::VERSION_V;
	jam.Name = "capture";
	JamFile::Station station{};
	station.Name = "Keys";
	JamFile::LoopTake take{};
	take.Name = "take";
	JamFile::MidiStream keys{"keys.jmid", 2u, "Keys", 480u, 0u};
	keys.Id = "keys-stream";
	JamFile::MidiStream synth{"synth.jmid", 2u, "Synth", 480u, 0u};
	synth.Id = "synth-stream";
	take.MidiStreams = {keys, synth};

	JamFile::VstEntry rack;
	rack.Path = "Instrument.vst3";
	rack.Id = "take-rack-instrument";
	take.VstChain = {rack};
	take.CapturedMidiStreamId = keys.Id;

	JamFile::Loop loop{};
	loop.Name = "synth.wav";
	loop.Length = 480u;
	loop.Level = loop.Speed = 1.0;
	rack.Id = "loop-rack-instrument";
	loop.VstChain = {rack};
	loop.CapturedMidiStreamId = synth.Id;
	take.Loops = {loop};
	station.LoopTakes = {take};
	station.SharedTemplateRoutes = {{keys.Id, "promoted-group"}, {synth.Id, "active-group"}};
	jam.Stations = {station};

	std::stringstream output;
	ASSERT_TRUE(JamFile::ToStream(jam, output));
	const auto restored = JamFile::FromStream(std::move(output));
	ASSERT_TRUE(restored);
	EXPECT_EQ(station.SharedTemplateRoutes, restored->Stations.at(0).SharedTemplateRoutes);
	const auto& saved = restored->Stations.at(0).LoopTakes.at(0);
	EXPECT_EQ(saved.MidiStreams.at(0).Id, saved.CapturedMidiStreamId);
	EXPECT_EQ(saved.MidiStreams.at(1).Id, saved.Loops.at(0).CapturedMidiStreamId);
	EXPECT_NE(saved.CapturedMidiStreamId, saved.Loops.at(0).CapturedMidiStreamId);
}

TEST(JamFile, TapBaseGridRoundTripAndMissingFields)
{
	JamFile jam{};
	jam.Version = JamFile::VERSION_V;
	jam.Name = "base-grid";
	JamFile::Station station{};
	station.Name = "station";
	JamFile::LoopTake take{};
	take.Name = "grid";
	take.BaseIntervalSamps = 96000ull;
	take.BaseDivisions = 12u;
	take.MidiStreams.push_back({ "first.jmid", 0u, "", 480u, 0u });
	station.LoopTakes.push_back(take);
	take.BaseIntervalSamps.reset();
	take.BaseDivisions.reset();
	station.LoopTakes.push_back(take);
	jam.Stations.push_back(station);
	std::stringstream output;
	ASSERT_TRUE(JamFile::ToStream(jam, output));
	const auto saved = output.str();
	auto restored = JamFile::FromStream(std::move(output));
	ASSERT_TRUE(restored.has_value());
	ASSERT_EQ(2u, restored->Stations[0].LoopTakes.size());
	const auto& takes = restored->Stations[0].LoopTakes;
	ASSERT_TRUE(takes[0].BaseIntervalSamps.has_value());
	ASSERT_TRUE(takes[0].BaseDivisions.has_value());
	EXPECT_EQ(96000ull, *takes[0].BaseIntervalSamps);
	EXPECT_EQ(12u, *takes[0].BaseDivisions);
	EXPECT_FALSE(takes[1].BaseIntervalSamps.has_value());
	EXPECT_FALSE(takes[1].BaseDivisions.has_value());
	const auto malformed = std::regex_replace(saved, std::regex("midiBaseDivisions\":12"), "midiBaseDivisions\":0");
	auto invalid = JamFile::FromStream(std::stringstream(malformed));
	ASSERT_TRUE(invalid.has_value());
	EXPECT_FALSE(invalid->Stations[0].LoopTakes[0].BaseIntervalSamps.has_value());
	EXPECT_FALSE(invalid->Stations[0].LoopTakes[0].BaseDivisions.has_value());
	const auto oversized = std::regex_replace(saved, std::regex("midiBaseIntervalSamps\":\"96000\""),
		"midiBaseIntervalSamps\":\"4294967301\"");
	auto invalidWide = JamFile::FromStream(std::stringstream(oversized));
	ASSERT_TRUE(invalidWide);
	EXPECT_FALSE(invalidWide->Stations[0].LoopTakes[0].BaseIntervalSamps);
}

#include "io/PerformanceGroupPersistence.h"

class GroupManifestFixture
{
public:
    static std::optional<JamFile> Read(const std::string& content)
    {
        auto parsed = Json::FromStream(std::stringstream(content));
        if (!parsed || !std::holds_alternative<Json::JsonPart>(*parsed)) return std::nullopt;
        JamFile jam;
        if (!io::PerformanceGroupPersistence::Read(std::get<Json::JsonPart>(*parsed), jam)) return std::nullopt;
        return jam;
    }
};

TEST(JamFileGroups, SparseEmptySlotsAndSelectionDepthRoundTrip)
{
    JamFile jam;
    jam.MuteGroups[6] = engine::MuteGroupSnapshot{};
    jam.SelectionGroups[2] = engine::SelectionGroupSnapshot{};
    jam.SelectionGroups[2]->Depth = engine::GroupTargetKind::AudioLoop;
    jam.SelectionGroups[2]->Targets.push_back({ { engine::GroupTargetKind::MidiLoop, "station", "take", "midi" }, false });
    jam.MuteActiveGroup = 6u;
    jam.SelectionActiveGroup = 2u;
    std::stringstream encoded;
    ASSERT_TRUE(io::PerformanceGroupPersistence::Write(jam, encoded));
    const auto loaded = GroupManifestFixture::Read("{\"performanceGroups\":" + encoded.str() + "}");
    ASSERT_TRUE(loaded);
    ASSERT_TRUE(loaded->MuteGroups[6]);
    EXPECT_TRUE(loaded->MuteGroups[6]->Targets.empty());
    EXPECT_FALSE(loaded->MuteGroups[0]);
    EXPECT_EQ(loaded->MuteActiveGroup, 6u);
    ASSERT_TRUE(loaded->SelectionGroups[2]);
    EXPECT_EQ(loaded->SelectionGroups[2]->Depth, engine::GroupTargetKind::AudioLoop);
    ASSERT_EQ(loaded->SelectionGroups[2]->Targets.size(), 1u);
    EXPECT_FALSE(loaded->SelectionGroups[2]->Targets[0].Selected);
}

TEST(JamFileGroups, FullMuteAndPluginBlobRoundTrip)
{
    JamFile jam;
    engine::GroupTargetId owner{ engine::GroupTargetKind::Take, "station", "take", "" };
    engine::MuteGroupSnapshot snapshot;
    snapshot.Targets.push_back({ owner, false, true });
    snapshot.Plugins.push_back({ owner, "plugin-stable-id", "synth.vst3", JamFile::VstEntry::EncodeState({ 0u, 1u, 254u, 255u }), true });
    jam.MuteGroups[0] = snapshot;
    std::stringstream encoded;
    ASSERT_TRUE(io::PerformanceGroupPersistence::Write(jam, encoded));
    const auto loaded = GroupManifestFixture::Read("{\"performanceGroups\":" + encoded.str() + "}");
    ASSERT_TRUE(loaded && loaded->MuteGroups[0]);
    EXPECT_FALSE(loaded->MuteGroups[0]->Targets[0].Muted);
    EXPECT_TRUE(loaded->MuteGroups[0]->Targets[0].EffectiveMuted);
    EXPECT_EQ(loaded->MuteGroups[0]->Plugins[0].State, snapshot.Plugins[0].State);
    EXPECT_EQ(loaded->MuteGroups[0]->Plugins[0].PluginId, "plugin-stable-id");
    EXPECT_TRUE(loaded->MuteGroups[0]->Plugins[0].Bypass);
}

TEST(JamFileGroups, LegacyAndMalformedRecords)
{
    ASSERT_TRUE(GroupManifestFixture::Read("{}"));
    EXPECT_FALSE(GroupManifestFixture::Read("{\"performanceGroups\":false}"));
    EXPECT_FALSE(GroupManifestFixture::Read("{\"performanceGroups\":{\"mute\":[{\"slot\":0,\"targets\":[],\"plugins\":[]}]}}"));
    EXPECT_FALSE(GroupManifestFixture::Read("{\"performanceGroups\":{\"mute\":[{\"slot\":1,\"targets\":[],\"plugins\":[]},{\"slot\":1,\"targets\":[],\"plugins\":[]}]}}"));
    EXPECT_FALSE(GroupManifestFixture::Read("{\"performanceGroups\":{\"selection\":[{\"slot\":1,\"depth\":8,\"targets\":[]}]}}"));
    EXPECT_FALSE(GroupManifestFixture::Read("{\"performanceGroups\":{\"muteActive\":1,\"mute\":[]}}"));
    EXPECT_FALSE(GroupManifestFixture::Read("{\"performanceGroups\":{\"mute\":[{\"slot\":1,\"targets\":[],\"plugins\":[{\"kind\":1,\"stationId\":\"s\",\"takeId\":\"t\",\"entityId\":\"\",\"pluginId\":\"p\",\"path\":\"v.dll\",\"state\":\"!!!!\",\"bypass\":false}]}]}}"));
}

TEST(JamFileGroups, RejectsAmbiguousTargetIdentityAndInvalidActiveWrite)
{
    JamFile jam;
    engine::GroupTargetId target{ engine::GroupTargetKind::Take, "s", "t", "" };
    jam.MuteGroups[0] = engine::MuteGroupSnapshot{};
    jam.MuteGroups[0]->Targets = { { target, true, true }, { target, false, false } };
    std::stringstream output;
    EXPECT_FALSE(io::PerformanceGroupPersistence::Write(jam, output));
    jam.MuteGroups[0]->Targets.clear();
    jam.MuteActiveGroup = 8u;
    EXPECT_FALSE(io::PerformanceGroupPersistence::Write(jam, output));
}

TEST(JamFileGroups, DuplicateExplicitEntityIdentityIsRejected)
{
    JamFile jam;
    JamFile::Station first, second;
    first.Id = "same-station";
    second.Id = "same-station";
    jam.Stations = { first, second };
    EXPECT_FALSE(io::PerformanceGroupPersistence::ValidateIdentities(jam));
    jam.Stations[1].Id = "different-station";
    JamFile::VstEntry plugin;
    plugin.Id = "same-plugin";
    jam.Stations[0].VstChain.push_back(plugin);
    jam.Stations[1].VstChain.push_back(plugin);
    EXPECT_FALSE(io::PerformanceGroupPersistence::ValidateIdentities(jam));
    std::stringstream output;
    std::string error;
    EXPECT_FALSE(JamFile::ToStream(jam, output, &error));
    EXPECT_EQ("Duplicate or invalid session identity", error);
    jam.Stations[1].VstChain[0].Id.clear(); // Legacy missing ID is assigned on construction.
    EXPECT_TRUE(io::PerformanceGroupPersistence::ValidateIdentities(jam));
}

TEST(JamFile, BuiltInNewSessionEnablesEveryMidiChannelWithoutCables)
{
	auto parsed = JamFile::FromStream(std::stringstream(JamFile::DefaultJson));
	ASSERT_TRUE(parsed); ASSERT_FALSE(parsed->Stations.empty());
	const std::vector<int> allChannels{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
	for (const auto& station : parsed->Stations)
	{
		EXPECT_EQ(allChannels, station.AllowedMidiChannels);
		for (const auto& route : station.MidiChannelRoutes) EXPECT_TRUE(route.PluginIds.empty());
	}
}

TEST(JamFile, StereoLinksAndDisabledGapsRoundTripAndValidate)
{
	JamFile jam{};
	JamFile::Station station{};
	station.Name = "stereo";
	station.StationType = 0u;
	station.BusLevels = { 0.75, 0.375 };
	station.AudioRoutes = { { 0ul }, { 1ul } };
	station.HasAudioRoutes = true;
	station.StereoLinks = { { 0u, -0.5f } };
	JamFile::LoopTake take;
	take.Name = "take";
	take.Loops.resize(2u);
	for (unsigned slot = 0; slot < 2; ++slot)
	{
		take.Loops[slot].Speed = 1;
		take.Loops[slot].Channel = slot;
		take.Loops[slot].Mix = {JamFile::LoopMix::MIX_WIRE, std::vector<unsigned long>{slot}};
	}
	take.Loops[0].Name = "left.wav";
	take.Loops[0].Length = 64ul;
	take.Loops[0].Level = 0.75;
	take.Loops[1].Name = "right.wav";
	take.Loops[1].Length = 64ul;
	take.Loops[1].Level = 0.375;
	take.StereoLinks = { { 0u, -0.5f } };
	take.AudioRoutes = { { 0ul }, { 1ul } };
	take.HasAudioRoutes = true;
	station.LoopTakes.push_back(take);
	jam.Stations.push_back(station);
	std::stringstream output;
	std::string error;
	ASSERT_TRUE(JamFile::ToStream(jam, output, &error)) << error;
	const auto restored = JamFile::FromStream(std::move(output));
	ASSERT_TRUE(restored);
	ASSERT_EQ(1u, restored->Stations.size());
	ASSERT_EQ((audio::StereoLinks{ { 0u, -0.5f } }), restored->Stations[0].StereoLinks);
	ASSERT_EQ(1u, restored->Stations[0].LoopTakes.size());
	EXPECT_EQ((audio::StereoLinks{ { 0u, -0.5f } }), restored->Stations[0].LoopTakes[0].StereoLinks);

	// Each pair is valid alone, but bus 2 cannot be both R and L.
	auto conflicting = jam;
	conflicting.Stations[0].BusLevels.push_back(1.0);
	conflicting.Stations[0].LoopTakes[0].AudioRoutes = {{1ul}, {2ul}};
	std::stringstream conflictingOutput;
	EXPECT_FALSE(JamFile::ToStream(conflicting, conflictingOutput, &error));
	EXPECT_TRUE(conflictingOutput.str().empty());

	jam.Stations[0].StereoLinks.clear();
	jam.Stations[0].DisabledAutoLinks = { 0u, 1u };
	std::stringstream disabledOutput;
	ASSERT_TRUE(JamFile::ToStream(jam, disabledOutput, &error)) << error;
	const auto disabled = JamFile::FromStream(std::move(disabledOutput));
	ASSERT_TRUE(disabled);
	EXPECT_EQ((std::vector<unsigned int>{ 0u, 1u }), disabled->Stations[0].DisabledAutoLinks);

	jam.Stations[0].StereoLinks = { { 0u, 0.0f } };
	std::stringstream invalidOutput;
	EXPECT_FALSE(JamFile::ToStream(jam, invalidOutput, &error));
	const std::string malformed = "{\"name\":\"bad\",\"stations\":["
		"{\"name\":\"bad stereo\",\"stationtype\":0,\"busLevels\":[1.0,1.0],"
		"\"stereoLinks\":[{\"left\":0,\"balance\":2.0}],\"takes\":[]},"
		"{\"name\":\"otherwise valid\",\"stationtype\":0,\"takes\":[]}]}";
	EXPECT_FALSE(JamFile::FromStream(std::stringstream(malformed)));
}

TEST(JamFile, RetainsAudioShiftAndCreationSubdivisionIndependentlyOfMidiGrid)
{
	JamFile jam{}; jam.Name = "shift-and-subdivision"; jam.MasterAudioLoopId = "audio-master";
	jam.DefaultMidiQuantFraction = midi::MidiQuantisationFraction::Sixth;
	JamFile::Loop loop{}; loop.Level = 1.0; loop.Speed = 1.0; loop.Mix.Mix = JamFile::LoopMix::MIX_WIRE; loop.Name = "audio.wav"; loop.Length = 1000ul; loop.BodyPlayIndex = 300ul; loop.PlaybackOffsetSamps = -2000000017;
	JamFile::LoopTake take{}; take.Name = "take"; take.TakePhaseOffsetSamps = 19; take.Loops.push_back(loop);
	JamFile::Station station{}; station.Name = "station"; station.LoopTakes.push_back(take); jam.Stations.push_back(station);
	std::stringstream output; ASSERT_TRUE(JamFile::ToStream(jam,output));
	const auto restored = JamFile::FromStream(std::move(output)); ASSERT_TRUE(restored);
	EXPECT_EQ(midi::MidiQuantisationFraction::Sixth,restored->DefaultMidiQuantFraction);
	EXPECT_EQ("audio-master",restored->MasterAudioLoopId);
	ASSERT_EQ(1u,restored->Stations.size()); ASSERT_EQ(1u,restored->Stations[0].LoopTakes.size());
	const auto& savedTake = restored->Stations[0].LoopTakes[0]; ASSERT_EQ(1u,savedTake.Loops.size());
	EXPECT_EQ(19,savedTake.TakePhaseOffsetSamps); EXPECT_EQ(-2000000017,savedTake.Loops[0].PlaybackOffsetSamps); EXPECT_EQ(300ul,savedTake.Loops[0].BodyPlayIndex);
}

TEST(JamFile, RecordingBaselineRoundTripAndLegacyFallback)
{
	JamFile jam{};
	jam.Version = JamFile::VERSION_V;
	jam.Name = "recording-baseline";
	JamFile::Station station{};
	station.Name = "station";
	JamFile::LoopTake take{};
	take.Name = "recorded-at-128";
	take.RecordingMasterLengthSamps = 165375ul;
	take.RecordingBeatsPerInterval = 8u;
	station.LoopTakes.push_back(take);
	take.Name = "legacy";
	take.RecordingMasterLengthSamps = 0ul;
	take.RecordingBeatsPerInterval = 0u;
	station.LoopTakes.push_back(take);
	jam.Stations.push_back(station);
	std::stringstream output;
	ASSERT_TRUE(JamFile::ToStream(jam, output));
	const auto saved = output.str();
	const auto restored = JamFile::FromStream(std::move(output));
	ASSERT_TRUE(restored);
	ASSERT_EQ(2u, restored->Stations[0].LoopTakes.size());
	EXPECT_EQ(165375ul, restored->Stations[0].LoopTakes[0].RecordingMasterLengthSamps);
	EXPECT_EQ(8u, restored->Stations[0].LoopTakes[0].RecordingBeatsPerInterval);
	EXPECT_EQ(0ul, restored->Stations[0].LoopTakes[1].RecordingMasterLengthSamps);
	EXPECT_EQ(0u, restored->Stations[0].LoopTakes[1].RecordingBeatsPerInterval);

	for (const auto& malformed : {
		std::regex_replace(saved, std::regex("recordingBeatsPerInterval\":8"), "recordingBeatsPerInterval\":0"),
		std::regex_replace(saved, std::regex(",\"recordingBeatsPerInterval\":8"), ""),
		std::regex_replace(saved, std::regex("recordingMasterLengthSamps\":165375"), "recordingMasterLengthSamps\":2147483648") })
	{
		const auto invalid = JamFile::FromStream(std::stringstream(malformed));
		ASSERT_TRUE(invalid);
		EXPECT_EQ(0ul, invalid->Stations[0].LoopTakes[0].RecordingMasterLengthSamps);
		EXPECT_EQ(0u, invalid->Stations[0].LoopTakes[0].RecordingBeatsPerInterval);
	}
}

TEST(JamFile, StationRetainedMuteDefaultsFalseAndRoundTripsEmptyPopulatedAndExplicitFalse)
{
	auto legacy=JamFile::FromStream(std::stringstream(JamFile::DefaultJson)); ASSERT_TRUE(legacy); ASSERT_EQ(1u,legacy->Stations.size()); EXPECT_FALSE(legacy->Stations[0].Muted);
	for (const bool muted : {false,true})
	for (const bool populated : {false,true})
	{
		auto jam=*legacy; jam.Stations[0].Muted=muted;
		if (populated) { JamFile::LoopTake take{}; take.Name="take"; jam.Stations[0].LoopTakes.push_back(take); }
		std::stringstream output; ASSERT_TRUE(JamFile::ToStream(jam,output)); EXPECT_NE(std::string::npos,output.str().find(muted ? "\"muted\":true" : "\"muted\":false"));
		auto restored=JamFile::FromStream(std::move(output)); ASSERT_TRUE(restored); EXPECT_EQ(muted,restored->Stations[0].Muted); EXPECT_EQ(populated?1u:0u,restored->Stations[0].LoopTakes.size());
	}
	auto json=Json::FromStream(std::stringstream("{\"name\":\"bad\",\"stationtype\":0,\"muted\":\"true\",\"takes\":[]}")); ASSERT_TRUE(json);
	EXPECT_FALSE(JamFile::Station::FromJson(std::get<Json::JsonPart>(*json)));
}

TEST(JamFile, ChosenMasterPreservesTakeAndExplicitLeafProvenanceAndInvalidPresence)
{
    for(const bool leaf:{false,true})
    {
        JamFile jam; jam.Name="chosen master"; JamFile::Station station; station.Name="station"; jam.Stations.push_back(station);
        jam.ChosenMaster=engine::ChosenMasterReference{"station","take",leaf ? std::optional<std::string>{"audio"} : std::nullopt};
        std::stringstream output; ASSERT_TRUE(JamFile::ToStream(jam,output));
        const auto parsed=JamFile::FromStream(std::move(output)); ASSERT_TRUE(parsed); ASSERT_TRUE(parsed->ChosenMaster);
        EXPECT_EQ("station",parsed->ChosenMaster->StationId); EXPECT_EQ("take",parsed->ChosenMaster->TakeId);
        EXPECT_EQ(leaf,parsed->ChosenMaster->AudioLoopId.has_value());
        if(leaf) EXPECT_EQ("audio",*parsed->ChosenMaster->AudioLoopId);
    }
    for(const auto invalid:{"true","{}","{\"stationId\":\"s\",\"takeId\":\"t\",\"audioLoopId\":false}"})
    {
        const auto parsed=JamFile::FromStream(std::stringstream(std::string("{\"name\":\"invalid master\",\"stations\":[{\"name\":\"station\",\"takes\":[]}],\"transport\":{\"initialized\":false,\"masterAudioLoopId\":\"legacy\",\"chosenMaster\":")+invalid+"}}"));
        ASSERT_TRUE(parsed); ASSERT_TRUE(parsed->ChosenMaster); EXPECT_EQ("legacy",parsed->MasterAudioLoopId);
        if(parsed->ChosenMaster->StationId=="s") { ASSERT_TRUE(parsed->ChosenMaster->AudioLoopId); EXPECT_TRUE(parsed->ChosenMaster->AudioLoopId->empty()); }
    }
}


TEST(JamFile, ChildMidiRoutingRoundTripsIndependentMasksAndUnavailableCables)
{
	JamFile jam{};
	JamFile::Station station{};
	station.Name = "station";
	station.AllowedMidiChannels = {4, 5};
	station.MidiChannelRoutes[3].PluginIds = {"missing-station"};
	JamFile::LoopTake take{};
	take.Name = "take";
	take.AllowedMidiChannels = std::vector<int>{2, 3};
	take.MidiChannelRoutes[1].PluginIds = {"take-b", "missing-take"};
	take.VstChain = {{"missing-b.dll", false, {}, "take-b"}, {"missing-a.dll", false, {}, "take-a"}};
	JamFile::Loop loop{};
	loop.Name = "audio.wav";
	loop.Length = 64ul;
	loop.Speed = 1.0;
	loop.Level = 1.0;
	loop.Mix = {JamFile::LoopMix::MIX_WIRE, std::vector<unsigned long>{0ul}};
	loop.AllowedMidiChannels = std::vector<int>{1, 6};
	loop.MidiChannelRoutes[5].PluginIds = {"missing-loop"};
	take.Loops.push_back(loop);
	station.LoopTakes.push_back(take);
	auto disabled = take;
	disabled.Name = "disabled";
	disabled.VstChain.clear();
	disabled.AllowedMidiChannels.clear();
	disabled.Loops[0].AllowedMidiChannels.clear();
	station.LoopTakes.push_back(disabled);
	jam.Stations.push_back(station);
	std::stringstream output;
	ASSERT_TRUE(JamFile::ToStream(jam, output));
	EXPECT_TRUE(Json::FromStrictStream(std::stringstream(output.str())));
	const auto restored = JamFile::FromStream(std::move(output));
	ASSERT_TRUE(restored);
	const auto& savedStation = restored->Stations.at(0);
	const auto& savedTake = savedStation.LoopTakes.at(0);
	const auto& savedLoop = savedTake.Loops.at(0);
	EXPECT_EQ(station.AllowedMidiChannels, savedStation.AllowedMidiChannels);
	EXPECT_EQ(station.MidiChannelRoutes, savedStation.MidiChannelRoutes);
	EXPECT_EQ(take.AllowedMidiChannels, savedTake.AllowedMidiChannels);
	EXPECT_EQ(take.MidiChannelRoutes, savedTake.MidiChannelRoutes);
	EXPECT_EQ(loop.AllowedMidiChannels, savedLoop.AllowedMidiChannels);
	EXPECT_EQ(loop.MidiChannelRoutes, savedLoop.MidiChannelRoutes);
	ASSERT_EQ(2u, savedTake.VstChain.size());
	EXPECT_EQ("take-b", savedTake.VstChain[0].Id);
	EXPECT_EQ("take-a", savedTake.VstChain[1].Id);
	EXPECT_TRUE(savedStation.LoopTakes.at(1).AllowedMidiChannels.empty());
	EXPECT_TRUE(savedStation.LoopTakes.at(1).Loops.at(0).AllowedMidiChannels.empty());
	EXPECT_EQ(take.MidiChannelRoutes, savedStation.LoopTakes.at(1).MidiChannelRoutes);
	EXPECT_EQ(loop.MidiChannelRoutes, savedStation.LoopTakes.at(1).Loops.at(0).MidiChannelRoutes);
	EXPECT_EQ(JamFile::CurrentFormatMinor, restored->FormatMinor);
}

TEST(JamFile, RecoversLegacyMaterialArraysStartingWithAnObject)
{
	const auto manifest = R"({
		"name": "legacy",
		"stations": [
			{"name": "A", "vst": [
				{"path": "a.dll", "id": "a", "state": "AQ=="},
				null,
				{"path": "b.dll", "id": "b", "state": "Ag=="}
			], "takes": [
				{"name": "first", "loops": [
					{"name": "left.wav", "length": 220, "channel": 0},
					null,
					{"name": "right.wav", "length": 220, "channel": 1}
				], "midiStreams": [
					{"id": "left-midi", "sidecar": "left.mid", "channel": 0, "logicalLength": 220, "automationGlobalSampleOrigin": "0"},
					null,
					{"id": "right-midi", "sidecar": "right.mid", "channel": 1, "logicalLength": 220, "automationGlobalSampleOrigin": "0"}
				]},
				null,
				{"name": "second", "loops": [{"name": "later.wav", "length": 220}], "midiStreams": []}
			]},
			null,
			{"name": "B", "takes": []}
		]
	})";
	const auto jam = JamFile::FromStream(std::stringstream(manifest));
	ASSERT_TRUE(jam);
	ASSERT_EQ(2u, jam->Stations.size());
	EXPECT_EQ("A", jam->Stations[0].Name);
	EXPECT_EQ("B", jam->Stations[1].Name);
	const auto& plugins = jam->Stations[0].VstChain;
	ASSERT_EQ(2u, plugins.size());
	EXPECT_EQ("a.dll", plugins[0].Path);
	EXPECT_EQ("a", plugins[0].Id);
	EXPECT_EQ("AQ==", plugins[0].State);
	EXPECT_EQ("b.dll", plugins[1].Path);
	EXPECT_EQ("b", plugins[1].Id);
	EXPECT_EQ("Ag==", plugins[1].State);
	const auto& takes = jam->Stations[0].LoopTakes;
	ASSERT_EQ(2u, takes.size());
	EXPECT_EQ("first", takes[0].Name);
	EXPECT_EQ("second", takes[1].Name);
	ASSERT_EQ(2u, takes[0].Loops.size());
	EXPECT_EQ("left.wav", takes[0].Loops[0].Name);
	EXPECT_EQ("right.wav", takes[0].Loops[1].Name);
	ASSERT_EQ(1u, takes[1].Loops.size());
	EXPECT_EQ("later.wav", takes[1].Loops[0].Name);
	const auto& streams = takes[0].MidiStreams;
	ASSERT_EQ(2u, streams.size());
	EXPECT_EQ("left-midi", streams[0].Id);
	EXPECT_EQ("left.mid", streams[0].SidecarPath);
	EXPECT_EQ("right-midi", streams[1].Id);
	EXPECT_EQ("right.mid", streams[1].SidecarPath);
	EXPECT_TRUE(takes[1].MidiStreams.empty());

	EXPECT_FALSE(Json::FromStrictStream(std::stringstream(manifest)));
	const auto mixedHistory = R"({"name":"legacy","triggerHistories":[{"triggerId":"t","takes":[
		{"sourceType":0,"sourceTakeId":"","targetTakeId":"first"},null
	]}]})";
	EXPECT_FALSE(JamFile::FromStream(std::stringstream(mixedHistory)));
}

TEST(JamFile, LegacyChildVstsWithoutIdentitiesPreserveRecordedMaterial)
{
	const auto manifest = R"({"name":"legacy","stations":[{"name":"station","takes":[{"name":"take","vst":[{"path":"missing-take.dll"}],"loops":[{"name":"audio.wav","length":220,"vst":[{"path":"missing-loop.dll"}]}]}]}]})";
	const auto parsed = JamFile::FromStream(std::stringstream(manifest));
	ASSERT_TRUE(parsed);
	ASSERT_EQ(1u, parsed->Stations.size());
	ASSERT_EQ(1u, parsed->Stations[0].LoopTakes.size());
	const auto& take = parsed->Stations[0].LoopTakes[0];
	ASSERT_EQ(1u, take.VstChain.size());
	EXPECT_EQ("missing-take.dll", take.VstChain[0].Path);
	EXPECT_TRUE(take.VstChain[0].Id.empty()); // Reconstruction supplies legacy identities.
	ASSERT_EQ(1u, take.Loops.size());
	EXPECT_EQ("audio.wav", take.Loops[0].Name);
	EXPECT_EQ(220ul, take.Loops[0].Length);
	ASSERT_EQ(1u, take.Loops[0].VstChain.size());
	EXPECT_EQ("missing-loop.dll", take.Loops[0].VstChain[0].Path);
	EXPECT_TRUE(take.Loops[0].VstChain[0].Id.empty());
	std::stringstream output;
	std::string error;
	EXPECT_FALSE(JamFile::ToStream(*parsed, output, &error)); // Saving still requires migrated identities.
	EXPECT_EQ("Invalid child MIDI routing", error);
}

TEST(JamFile, ChildMidiRouteSchemaErrorsRejectOwnerInsteadOfEnablingBroadcast)
{
	for (const auto& routes : {"true", "[]", "[{\"plugins\":[\"missing\"]}]"})
	{
		const auto json = Json::FromStream(std::stringstream("{\"name\":\"take\",\"midiChannelRoutes\":" + std::string(routes) + "}"));
		ASSERT_TRUE(json);
		EXPECT_FALSE(JamFile::LoopTake::FromJson(std::get<Json::JsonPart>(*json)));
	}
	const auto json = Json::FromStream(std::stringstream("{\"name\":\"take\",\"allowedmidichannels\":true}"));
	ASSERT_TRUE(json);
	const auto disabled = JamFile::LoopTake::FromJson(std::get<Json::JsonPart>(*json));
	ASSERT_TRUE(disabled);
	EXPECT_TRUE(disabled->AllowedMidiChannels.empty());
}

TEST(JamFile, InvalidChildMidiRoutesRejectWithoutTruncation)
{
	for (const auto& ids : {std::vector<std::string>{""}, std::vector<std::string>{"same","same"},
		std::vector<std::string>{std::string("bad\0id",6u)}, std::vector<std::string>(33u,"missing")})
	{
		Json::JsonPart take;
		Json::JsonPart route;
		route.KeyValues["plugins"] = Json::JsonArray{static_cast<unsigned int>(ids.size()), ids};
		std::vector<Json::JsonPart> channels(16u);
		for (auto& channel : channels) channel.KeyValues["plugins"] = Json::JsonArray{0u, std::vector<bool>{}};
		channels[0] = route;
		take.KeyValues["midiChannelRoutes"] = Json::JsonArray{16u, channels};
		EXPECT_FALSE(JamFile::LoopTake::FromJson(take));
		JamFile jam{};
		JamFile::Station station{};
		JamFile::LoopTake descriptor{};
		descriptor.MidiChannelRoutes[0].PluginIds = ids;
		station.LoopTakes.push_back(descriptor);
		jam.Stations.push_back(station);
		std::stringstream output;
		std::string error;
		EXPECT_FALSE(JamFile::ToStream(jam, output, &error));
		EXPECT_EQ("Invalid child MIDI routing", error);
		EXPECT_TRUE(output.str().empty());
	}
}

TEST(JamFile, MasterOutputGainRoundTripsWithoutAnFxRackAndDefaultsToUnity)
{
	const auto legacy = JamFile::FromStream(std::stringstream(JamFile::DefaultJson));
	ASSERT_TRUE(legacy);
	EXPECT_FLOAT_EQ(legacy->MasterOutputGain, 1.f);
	for (const float gain : {0.f, 0.37f, 1.f})
	{
		auto jam = *legacy;
		jam.MasterOutputGain = gain;
		std::stringstream bytes;
		ASSERT_TRUE(JamFile::ToStream(jam, bytes));
		const auto restored = JamFile::FromStream(std::move(bytes));
		ASSERT_TRUE(restored);
		EXPECT_FLOAT_EQ(restored->MasterOutputGain, gain);
		EXPECT_EQ(restored->FormatMajor, 0u);
		EXPECT_EQ(restored->FormatMinor, 3u);
		EXPECT_EQ(restored->FormatPatch, 0u);
	}
}

TEST(JamFile, InvalidMasterOutputGainRejectsReadAndWrite)
{
	for (const auto* value : {"-0.1", "1.1", "true", "\"quiet\"", "null"})
		EXPECT_FALSE(JamFile::FromStream(std::stringstream(
			"{\"name\":\"invalid\",\"masterOutputGain\":" + std::string(value) + ",\"stations\":[]}")));
	for (const float gain : {-0.1f, 1.1f, std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()})
	{
		JamFile jam{};
		jam.MasterOutputGain = gain;
		std::stringstream bytes;
		EXPECT_FALSE(JamFile::ToStream(jam, bytes));
		EXPECT_TRUE(bytes.str().empty());
	}
}

TEST(JamFile, PerformanceMixKeepsWetIdentityAndInvertedRange)
{
	auto jam = JamFile::FromStream(std::stringstream(JamFile::DefaultJson));
	ASSERT_TRUE(jam);
	auto& fx = jam->Fx;
	auto& entry = fx.Slots.emplace_back();
	entry.Path = "echo.vst3";
	entry.ProgramClass = "vst3/test";
	entry.Id = fx.WetId = "wet";
	entry.State = JamFile::VstEntry::EncodeState({1,2,3});
	entry.MidiEnabled = false;
	fx.Enabled = true;
	fx.Controls["offline"] = {JamFile::KnobJob::Kind::Parameter, 0.7f, 0.1f, 81, "Cutoff", "vst3/test", "wet", "returnA"};
	jam->Master.Enabled = true;
	auto& insert = jam->Master.Slots.emplace_back(entry);
	insert.Id = "limiter";
	fx.Controls["desk"] = {JamFile::KnobJob::Kind::Parameter, 0.f, 1.f, 81, "Cutoff", "vst3/test", "limiter", "master"};
	jam->Stations[0].FxSend = 0.4f;
	std::stringstream bytes;
	ASSERT_TRUE(JamFile::ToStream(*jam, bytes));
	const auto parsed = JamFile::FromStream(std::stringstream(bytes.str()));
	ASSERT_TRUE(parsed);
	EXPECT_EQ(parsed->FormatMinor, 2u);
	EXPECT_EQ(parsed->Fx.Controls, fx.Controls);
	ASSERT_TRUE(parsed->Master.Enabled);
	ASSERT_EQ(parsed->Master.Slots.size(), 1u);
	EXPECT_EQ(parsed->Master.Slots[0].Id, "limiter");
	EXPECT_EQ(parsed->Master.Slots[0].State, insert.State);
	insert.Id = entry.Id;
	std::stringstream duplicate;
	EXPECT_FALSE(JamFile::ToStream(*jam, duplicate));
	insert.Id = "limiter";
	ASSERT_EQ(parsed->Fx.Slots.size(), 1u);
	EXPECT_EQ(parsed->Fx.Slots[0].State, entry.State);
	ASSERT_EQ(parsed->Stations.size(), 1u);
	EXPECT_FLOAT_EQ(parsed->Stations[0].FxSend, 0.4f);
	auto bad = bytes.str();
	const auto version = bad.find("1.2.0");
	ASSERT_NE(version, std::string::npos);
	bad.replace(version, 5, "0.3.0");
	EXPECT_FALSE(JamFile::FromStream(std::stringstream(bad)));
}

TEST(JamFile, EmptyPerformanceRacksRequireDisabledStateAndNoWetIdentity)
{
	auto session = JamFile::FromStream(std::stringstream(JamFile::DefaultJson));
	ASSERT_TRUE(session);
	auto& jam = *session;
	jam.Fx.Controls["trim"].Type = io::JamFile::KnobJob::Kind::Trim;
	std::stringstream valid;
	ASSERT_TRUE(JamFile::ToStream(jam, valid));
	ASSERT_TRUE(JamFile::FromStream(std::stringstream(valid.str())));
	for (const auto& [original, invalid] : {std::pair{"\"muted\":true", "\"muted\":false"},
		std::pair{"\"enabled\":false", "\"enabled\":true"},
		std::pair{"\"wetSlotId\":\"\"", "\"wetSlotId\":\"removed\""}})
	{
		auto bytes = valid.str();
		const auto position = bytes.find(original);
		ASSERT_NE(std::string::npos, position);
		bytes.replace(position, std::string_view(original).size(), invalid);
		EXPECT_FALSE(JamFile::FromStream(std::stringstream(bytes)));
	}
	for (const auto& [enableFx, enableMaster, wetId] : {std::tuple{true, false, ""},
		std::tuple{false, true, ""}, std::tuple{false, false, "removed"}})
	{
		jam.Fx.Enabled = enableFx;
		jam.Master.Enabled = enableMaster;
		jam.Fx.WetId = wetId;
		std::stringstream bytes;
		std::string error;
		EXPECT_FALSE(JamFile::ToStream(jam, bytes, &error));
		EXPECT_EQ("Invalid performance rack", error);
		EXPECT_TRUE(bytes.str().empty());
	}
}

TEST(JamFile, SparsePerformanceBindingsWithoutAnImplicitSend)
{
	auto jam = JamFile::FromStream(std::stringstream(JamFile::DefaultJson));
	ASSERT_TRUE(jam);
	EXPECT_TRUE(jam->Fx.Controls.empty());
	jam->Fx.FollowDepth = true;
	std::stringstream empty;
	ASSERT_TRUE(JamFile::ToStream(*jam, empty));
	EXPECT_EQ(empty.str().find("\"bindings\""), std::string::npos);
	ASSERT_TRUE(JamFile::FromStream(std::stringstream(empty.str())));
	auto& controls = jam->Fx.Controls;
	for (int i = 0; i < 32; ++i)
		controls[std::to_string(i)] = {JamFile::KnobJob::Kind::FixedSend, 1, 0, 0, {}, {}, {}, "loop", "station", "take", "loop"};
	auto& group = controls["band"];
	group.Type = JamFile::KnobJob::Kind::StationGroup;
	group.StationIds = {"drums", "keys"};
	std::stringstream bytes;
	ASSERT_TRUE(JamFile::ToStream(*jam, bytes));
	const auto parsed = JamFile::FromStream(std::stringstream(bytes.str()));
	ASSERT_TRUE(parsed);
	EXPECT_EQ(parsed->Fx.Controls, controls);
	group.StationIds = {"keys", "keys"};
	EXPECT_FALSE(JamFile::ToStream(*jam, bytes));
	group.StationIds = {"keys"};
	EXPECT_FALSE(JamFile::ToStream(*jam, bytes));
	controls.erase("band");
	auto bad = bytes.str();
	const auto binding = bad.find(R"("id":"1")", bad.find("\"bindings\""));
	ASSERT_NE(binding, std::string::npos);
	bad[binding + 6] = '0';
	EXPECT_FALSE(JamFile::FromStream(std::stringstream(bad)));
	controls["1"].TakeId.clear();
	EXPECT_FALSE(JamFile::ToStream(*jam, bytes));
}
