#include <array>
#include <memory>
#include <span>
#include "gtest/gtest.h"
#include "audio/AudioMixer.h"
#include "audio/ChannelMixer.h"
#include "audio/LiveInputMonitor.h"
#include "engine/Station.h"

class LiveInputMonitorTest : public testing::Test
{
protected:
	static constexpr auto Frames = audio::LiveInputMonitor::FadeFrames + 1u;
	std::shared_ptr<engine::Station> Station = std::make_shared<engine::Station>(engine::StationParams{},
		engine::Station::GetMixerParams({200, 200}, audio::MergeMixBehaviourParams{}));
	audio::LiveInputMonitor Monitor;

	void SetUp() override { Monitor.Prepare(4u, Frames); }
};

TEST_F(LiveInputMonitorTest, RewireKeepsOldAndNewDryPathsSeparateAndMuteFadesToSilence)
{
	std::array<float, Frames * 2u> input{};
	for (unsigned int frame = 0u; frame < Frames; ++frame)
	{
		input[frame * 2u] = 0.5f;
		input[frame * 2u + 1u] = -0.25f;
	}
	std::array<float, Frames * 4u> output{};
	const std::array fromLeft{audio::LiveInputRoute{Station.get(), 0u, 1u}};
	const std::array fromRight{audio::LiveInputRoute{Station.get(), 1u, 1u}};
	const std::array oldDacs{0u, 1u};
	const std::array newDacs{3u};

	ASSERT_TRUE(Monitor.BeginBlock(input.data(), 2u, Frames, 1u, fromLeft));
	ASSERT_TRUE(Monitor.SelectStation(Station.get()));
	EXPECT_FALSE(Monitor.SelectBus(0u, 1u, oldDacs, 1.0f, false));
	ASSERT_TRUE(Monitor.SelectBus(1u, 1u, oldDacs, 1.0f, false));
	Monitor.MixBus(nullptr, 1.0f, Frames, 0u);
	EXPECT_EQ(Monitor.OutputChannel(2u), nullptr);
	Monitor.EndBlock(output.data(), 4u);
	EXPECT_EQ(output.front(), 0.0f);
	EXPECT_EQ(output[(Frames - 1u) * 4u], 0.5f);
	EXPECT_EQ(output[(Frames - 1u) * 4u + 1u], 0.5f);

	output.fill(0.0f);
	ASSERT_TRUE(Monitor.BeginBlock(input.data(), 2u, Frames, 2u, fromRight));
	ASSERT_TRUE(Monitor.SelectStation(Station.get()));
	ASSERT_TRUE(Monitor.SelectBus(1u, 2u, newDacs, 1.0f, false));
	Monitor.MixBus(nullptr, 1.0f, Frames, 0u);
	Monitor.EndBlock(output.data(), 4u);
	EXPECT_EQ(output.front(), 0.5f);
	EXPECT_EQ(output[3u], 0.0f);
	EXPECT_EQ(output[(Frames / 2u) * 4u], 0.25f);
	EXPECT_EQ(output[(Frames / 2u) * 4u + 3u], -0.125f);
	EXPECT_EQ(output[(Frames - 1u) * 4u], 0.0f);
	EXPECT_EQ(output.back(), -0.25f);

	output.fill(0.0f);
	ASSERT_TRUE(Monitor.BeginBlock(input.data(), 2u, Frames, 2u, fromRight));
	ASSERT_TRUE(Monitor.SelectStation(Station.get()));
	ASSERT_TRUE(Monitor.SelectBus(1u, 2u, newDacs, 1.0f, true));
	Monitor.MixBus(nullptr, 1.0f, Frames, 0u);
	Monitor.EndBlock(output.data(), 4u);
	EXPECT_EQ(output[3u], -0.25f);
	EXPECT_EQ(output.back(), 0.0f);

	ASSERT_TRUE(Monitor.BeginBlock(input.data(), 2u, Frames, 2u, fromRight));
	ASSERT_TRUE(Monitor.SelectStation(Station.get()));
	EXPECT_FALSE(Monitor.SelectBus(1u, 2u, newDacs, 1.0f, true));
	EXPECT_EQ(Monitor.OutputChannel(3u), nullptr);
	Monitor.EndBlock(output.data(), 4u);
}

TEST_F(LiveInputMonitorTest, MicAndPlaybackUseTheSameBusGainRamp)
{
	audio::AudioMixerParams params;
	params.Behaviour = audio::MergeMixBehaviourParams{};
	audio::AudioMixer mixer(params);
	audio::ChannelMixer device(audio::ChannelMixerParams{Frames, Frames, 1u, 1u});
	const std::array routes{audio::LiveInputRoute{Station.get(), 0u, 0u}};
	const std::array dacs{0u};
	const std::span<const unsigned int> playbackDacs{dacs};
	std::array<float, Frames> input;
	input.fill(1.0f);
	std::array<float, Frames> playback{};

	ASSERT_TRUE(Monitor.BeginBlock(input.data(), 1u, Frames, 1u, routes));
	ASSERT_TRUE(Monitor.SelectStation(Station.get()));
	ASSERT_TRUE(Monitor.SelectBus(0u, 1u, dacs, 1.0f, false));
	mixer.WriteBlock(nullptr, input.data(), Frames, &playbackDacs, &Monitor);
	Monitor.EndBlock(playback.data(), 1u);
	playback.fill(0.0f);

	mixer.SetUnmutedLevel(0.25);
	ASSERT_TRUE(Monitor.BeginBlock(input.data(), 1u, Frames, 1u, routes));
	ASSERT_TRUE(Monitor.SelectStation(Station.get()));
	ASSERT_TRUE(Monitor.SelectBus(0u, 1u, dacs, 1.0f, false));
	mixer.WriteBlock(device.Sink(), input.data(), Frames, &playbackDacs, &Monitor);
	device.ToDac(playback.data(), 1u, Frames);
	const auto* mic = Monitor.OutputChannel(0u);
	ASSERT_NE(mic, nullptr);
	EXPECT_LT(playback.back(), playback.front());
	for (unsigned int frame = 0u; frame < Frames; ++frame) EXPECT_EQ(mic[frame], playback[frame]);
	Monitor.EndBlock(playback.data(), 1u);
}

TEST_F(LiveInputMonitorTest, RapidRewiresKeepEveryNewRouteAtThePublishedInputLimit)
{
	constexpr auto routeCount = audio::LiveInputMonitor::MaxInputRoutes;
	constexpr auto inputChannels = routeCount * 3u;
	const std::array dacs{0u};
	std::array<std::array<audio::LiveInputRoute, routeCount>, 3u> routeSets{};
	std::array<float, Frames * inputChannels> input{};
	for (unsigned int set = 0u; set < routeSets.size(); ++set)
		for (unsigned int route = 0u; route < routeCount; ++route)
		{
			const auto adc = set * routeCount + route;
			routeSets[set][route] = {Station.get(), adc, 0u};
			for (unsigned int frame = 0u; frame < Frames; ++frame)
				input[frame * inputChannels + adc] = static_cast<float>(1u << set) / routeCount;
		}

	std::array<float, Frames> playback{};
	const auto render = [&](unsigned int set, unsigned int frames)
	{
		playback.fill(0.0f);
		ASSERT_TRUE(Monitor.BeginBlock(input.data(), inputChannels, frames, set + 1u, routeSets[set]));
		ASSERT_TRUE(Monitor.SelectStation(Station.get()));
		ASSERT_TRUE(Monitor.SelectBus(0u, 1u, dacs, 1.0f, false));
		Monitor.MixBus(nullptr, 1.0f, frames, 0u);
		Monitor.EndBlock(playback.data(), 1u);
	};
	render(0u, Frames);
	EXPECT_EQ(playback.back(), 1.0f);
	render(1u, 1u);
	EXPECT_EQ(playback.front(), 1.0f);
	render(2u, Frames);
	EXPECT_EQ(playback.front(), 2.0f / audio::LiveInputMonitor::FadeFrames);
	EXPECT_EQ(playback.back(), 4.0f);
}

TEST_F(LiveInputMonitorTest, LinkedStationSharesBalanceWithDryMonitorWithoutRestartingRouteFades)
{
	Station->SetNumBusChannels(2);
	Station->SetNumDacChannels(2);
	Station->SetupBuffers(Frames * 4);
	Station->CommitChanges();
	ASSERT_TRUE(Station->ToggleStereoLink(0));
	const std::array routes{audio::LiveInputRoute{Station.get(), 0u, 0u},
		audio::LiveInputRoute{Station.get(), 1u, 1u}};
	std::array<float, Frames * 2> input{};
	for (unsigned frame = 0; frame < Frames; ++frame)
	{
		input[2 * frame] = .5f;
		input[2 * frame + 1] = -.25f;
	}
	audio::ChannelMixer device({Frames * 4, Frames * 4, 2, 2});
	audio::DacRenderContext dac{};
	dac.Monitor = &Monitor;
	std::array<float, Frames * 2> output{};
	auto render = [&] {
		output.fill(0.f);
		EXPECT_TRUE(Monitor.BeginBlock(input.data(), 2, Frames, 1, routes));
		device.Sink()->Zero(Frames, base::Audible::AUDIOSOURCE_LOOPS);
		Station->Zero(Frames, base::Audible::AUDIOSOURCE_LOOPS);
		Station->WriteBlock(device.Sink(), nullptr, 0, Frames, 0, &dac);
		Station->EndMultiPlay(Frames);
		device.Sink()->EndMultiWrite(Frames, true, base::Audible::AUDIOSOURCE_LOOPS);
		Monitor.EndBlock(output.data(), 2);
	};
	render();
	EXPECT_FLOAT_EQ(output[Frames * 2 - 2], .5f);
	EXPECT_FLOAT_EQ(output.back(), -.25f);
	ASSERT_TRUE(Station->SetChannelControl(1, -.5));
	render();
	EXPECT_FLOAT_EQ(output.front(), .5f);
	EXPECT_FLOAT_EQ(output[1], -.25f);
	for (unsigned block = 0; block < 4096 / Frames + 1; ++block) render();
	EXPECT_NEAR(output[Frames * 2 - 2], .5f, .001f);
	EXPECT_NEAR(output.back(), -.125f, .001f);
}
