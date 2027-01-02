#include "gtest/gtest.h"

#include "actions/KeyAction.h"
#include "midi/MidiRouter.h"
#include "midi/MidiLoop.h"

static constexpr unsigned int PageUpKey = 0x21u;
static constexpr unsigned int PageDownKey = 0x22u;
static const std::vector<std::shared_ptr<engine::Station>> kEmptyStations{};
using KeyActionType = decltype(actions::KeyAction::KEY_UP);

TEST(MidiRouterAutomationKeys, BracketVirtualKeysCycleAndWrapInsteadOfWindowsOrMenuKeys)
{
	midi::MidiRouter router;
	actions::KeyAction action;
	action.KeyActionType = actions::KeyAction::KEY_DOWN;
	action.Modifiers = static_cast<base::Action::Modifiers>(base::Action::MODIFIER_CTRL | base::Action::MODIFIER_SHIFT);
	for (const auto key : { VK_LWIN, VK_APPS })
	{
		action.KeyChar = key;
		EXPECT_FALSE(router.HandleAutomationKey(action, {}, {}, {}).IsEaten);
	}
	testing::internal::CaptureStdout();
	action.KeyChar = VK_OEM_4; // The same virtual key Window forwards for '['.
	EXPECT_TRUE(router.HandleAutomationKey(action, {}, {}, {}).IsEaten);
	action.KeyChar = VK_OEM_6;
	EXPECT_TRUE(router.HandleAutomationKey(action, {}, {}, {}).IsEaten);
	EXPECT_TRUE(router.HandleAutomationKey(action, {}, {}, {}).IsEaten);
	const auto output = testing::internal::GetCapturedStdout();
	const auto expected = ">> Selected automation lane " + std::to_string(midi::MidiLoop::MaxAutomationLanes - 1u)
		+ " <<\n>> Selected automation lane 0 <<\n>> Selected automation lane 1 <<\n";
	EXPECT_EQ(output, expected);
	action.KeyActionType = actions::KeyAction::KEY_UP;
	EXPECT_FALSE(router.HandleAutomationKey(action, {}, {}, {}).IsEaten);
	action.KeyActionType = actions::KeyAction::KEY_DOWN;
	for (const auto modifiers : { base::Action::MODIFIER_NONE, base::Action::MODIFIER_CTRL, base::Action::MODIFIER_SHIFT })
	{
		action.Modifiers = modifiers;
		EXPECT_FALSE(router.HandleAutomationKey(action, {}, {}, {}).IsEaten);
	}
}

TEST(MidiRouterAutomationKeys, OnlyRetiringThePressedSessionReleasesInsert)
{
	auto owner = std::make_unique<midi::MidiRouter>();
	auto candidate = std::make_unique<midi::MidiRouter>();
	actions::KeyAction action{};
	action.KeyActionType = actions::KeyAction::KEY_DOWN;
	action.KeyChar = VK_INSERT;
	ASSERT_TRUE(owner->HandleAutomationKey(action, {}, {}, {}).IsEaten);
	candidate->CloseRigTriggerInputForever();
	EXPECT_TRUE(midi::MidiRouter::IsAutomationRecordHeld());
	owner->CloseRigTriggerInputForever();
	EXPECT_FALSE(midi::MidiRouter::IsAutomationRecordHeld());
}

static actions::KeyAction AltPageKey(unsigned int keyChar, KeyActionType keyActionType)
{
	actions::KeyAction action{};
	action.KeyChar = keyChar;
	action.KeyActionType = keyActionType;
	action.Modifiers = base::Action::MODIFIER_ALT;
	return action;
}

TEST(MidiRouterChannelOverride, RewriteLeavesSystemMessagesUnchanged)
{
	EXPECT_EQ(0xF8u, midi::MidiRouter::RewriteIncomingChannel(0xF8u, 8u));
	EXPECT_EQ(0xF1u, midi::MidiRouter::RewriteIncomingChannel(0xF1u, 8u));
}

TEST(MidiRouterChannelOverride, RewriteLeavesStatusUnchangedInOmniMode)
{
	EXPECT_EQ(0x93u, midi::MidiRouter::RewriteIncomingChannel(0x93u, 0u));
}

TEST(MidiRouterChannelOverride, RewriteReplacesOnlyChannelNibble)
{
	EXPECT_EQ(0x95u, midi::MidiRouter::RewriteIncomingChannel(0x92u, 6u));
	EXPECT_EQ(0xB0u, midi::MidiRouter::RewriteIncomingChannel(0xBFu, 1u));
	EXPECT_EQ(0xEFu, midi::MidiRouter::RewriteIncomingChannel(0xE4u, 16u));
}

TEST(MidiRouterChannelOverride, StepMethodsClampToSupportedRange)
{
	midi::MidiRouter router;

	router.StepChannelOverrideDown();
	EXPECT_EQ(0u, router.ForcedChannelOverride());

	for (int i = 0; i < 20; ++i)
		router.StepChannelOverrideUp();
	EXPECT_EQ(16u, router.ForcedChannelOverride());

	for (int i = 0; i < 20; ++i)
		router.StepChannelOverrideDown();
	EXPECT_EQ(0u, router.ForcedChannelOverride());
}

TEST(MidiRouterChannelOverride, SetterClampsOutOfRangeValues)
{
	midi::MidiRouter router;
	router.SetForcedChannelOverride(99u, kEmptyStations);
	EXPECT_EQ(16u, router.ForcedChannelOverride());
}

TEST(MidiRouterChannelOverride, AltPageUpStepsFromOmniToChannelOne)
{
	midi::MidiRouter router;
	auto result = router.HandleChannelOverrideKey(AltPageKey(PageUpKey, actions::KeyAction::KEY_DOWN), kEmptyStations);

	EXPECT_TRUE(result.IsEaten);
	EXPECT_EQ(1u, router.ForcedChannelOverride());

	router.HandleChannelOverrideKey(AltPageKey(PageUpKey, actions::KeyAction::KEY_UP), kEmptyStations);
}

TEST(MidiRouterChannelOverride, AltPageDownStepsFromOneBackToOmni)
{
	midi::MidiRouter router;
	router.SetForcedChannelOverride(1u, kEmptyStations);

	auto result = router.HandleChannelOverrideKey(AltPageKey(PageDownKey, actions::KeyAction::KEY_DOWN), kEmptyStations);

	EXPECT_TRUE(result.IsEaten);
	EXPECT_EQ(0u, router.ForcedChannelOverride());

	router.HandleChannelOverrideKey(AltPageKey(PageDownKey, actions::KeyAction::KEY_UP), kEmptyStations);
}

TEST(MidiRouterChannelOverride, DualHeldResetIsOrderIndependentAndSingleFire)
{
	midi::MidiRouter router;
	router.SetForcedChannelOverride(7u, kEmptyStations);

	router.HandleChannelOverrideKey(AltPageKey(PageUpKey, actions::KeyAction::KEY_DOWN), kEmptyStations);
	EXPECT_EQ(8u, router.ForcedChannelOverride());

	router.HandleChannelOverrideKey(AltPageKey(PageDownKey, actions::KeyAction::KEY_DOWN), kEmptyStations);
	EXPECT_EQ(0u, router.ForcedChannelOverride());

	router.SetForcedChannelOverride(9u, kEmptyStations);
	router.HandleChannelOverrideKey(AltPageKey(PageDownKey, actions::KeyAction::KEY_DOWN), kEmptyStations);
	EXPECT_EQ(9u, router.ForcedChannelOverride());

	router.HandleChannelOverrideKey(AltPageKey(PageUpKey, actions::KeyAction::KEY_DOWN), kEmptyStations);
	EXPECT_EQ(9u, router.ForcedChannelOverride());

	router.HandleChannelOverrideKey(AltPageKey(PageUpKey, actions::KeyAction::KEY_UP), kEmptyStations);
	router.HandleChannelOverrideKey(AltPageKey(PageDownKey, actions::KeyAction::KEY_UP), kEmptyStations);

	router.SetForcedChannelOverride(5u, kEmptyStations);
	router.HandleChannelOverrideKey(AltPageKey(PageDownKey, actions::KeyAction::KEY_DOWN), kEmptyStations);
	router.HandleChannelOverrideKey(AltPageKey(PageUpKey, actions::KeyAction::KEY_DOWN), kEmptyStations);
	EXPECT_EQ(0u, router.ForcedChannelOverride());
}

TEST(MidiRouterChannelOverride, UnrelatedKeysAreIgnored)
{
	midi::MidiRouter router;
	actions::KeyAction action{};
	action.KeyChar = 'A';
	action.KeyActionType = actions::KeyAction::KEY_DOWN;
	action.Modifiers = base::Action::MODIFIER_ALT;

	auto result = router.HandleChannelOverrideKey(action, kEmptyStations);
	EXPECT_FALSE(result.IsEaten);
	EXPECT_EQ(0u, router.ForcedChannelOverride());
}

// --- DeriveStationEvent: trigger channel isolation from the station/live override ---
//
// MidiRouter::DeriveStationEvent is the exact seam the RtMidi callback and PumpMidi
// use to build the station/live-facing event copy from a raw ingress event. Trigger
// dispatch always uses the raw event untouched; only the derived copy is rewritten.

TEST(MidiRouterChannelOverride, DeriveStationEventAppliesOverrideWithoutMutatingRawEvent)
{
	// Physical channel 1 (channel nibble 0), as a pedal would transmit.
	const auto rawEvent = midi::MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u);
	const auto stationEvent = midi::MidiRouter::DeriveStationEvent(rawEvent, 2u);

	EXPECT_EQ(0u, rawEvent.Channel());
	EXPECT_EQ(1u, stationEvent.Channel());
	EXPECT_EQ(midi::MidiEvent::NoteOn, stationEvent.MessageType());
}

TEST(MidiRouterChannelOverride, DeriveStationEventOmniModeIsPassThrough)
{
	const auto rawEvent = midi::MidiEvent::MakeNoteOn(50u, 5u, 64u, 90u);
	const auto stationEvent = midi::MidiRouter::DeriveStationEvent(rawEvent, 0u);

	EXPECT_EQ(rawEvent.status, stationEvent.status);
	EXPECT_EQ(5u, stationEvent.Channel());
}

TEST(MidiRouterChannelOverride, DeriveStationEventLeavesSystemMessagesUnchanged)
{
	const midi::MidiEvent rawEvent{ 10u, 0xF8u, 0u, 0u, 0u };
	const auto stationEvent = midi::MidiRouter::DeriveStationEvent(rawEvent, 9u);

	EXPECT_EQ(0xF8u, stationEvent.status);
}

TEST(MidiRouterChannelOverride, DeriveStationEventPreservesPayloadAndSampleOffset)
{
	const auto rawEvent = midi::MidiEvent::MakeNoteOn(4096u, 3u, 72u, 111u);
	const auto stationEvent = midi::MidiRouter::DeriveStationEvent(rawEvent, 8u);

	EXPECT_EQ(rawEvent.sampleOffset, stationEvent.sampleOffset);
	EXPECT_EQ(rawEvent.data1, stationEvent.data1);
	EXPECT_EQ(rawEvent.data2, stationEvent.data2);
	EXPECT_EQ(7u, stationEvent.Channel());
	EXPECT_EQ(3u, rawEvent.Channel());
}

TEST(MidiRouterChannelOverride, DeriveStationEventChannelDivergesFromRawTriggerChannel)
{
	// Approved behavior: a pedal on physical channel 1 (raw event, channel nibble 0)
	// must still match a trigger bound to channel 1, while the station/live copy
	// reflects the UI override (channel 2, nibble 1).
	const auto rawEvent = midi::MidiEvent::MakeNoteOn(0u, 0u, 36u, 127u);
	const auto stationEvent = midi::MidiRouter::DeriveStationEvent(rawEvent, 2u);

	EXPECT_EQ(0u, rawEvent.Channel());
	EXPECT_EQ(1u, stationEvent.Channel());
	EXPECT_NE(rawEvent.Channel(), stationEvent.Channel());
}

TEST(MidiRouterChannelOverride, RigTriggerInputGateIsRevisionSpecificAndReversible)
{
	midi::MidiRouter router;
	EXPECT_TRUE(router.OpenRigTriggerInput(7u));
	EXPECT_TRUE(router.TryAcceptUiRigTriggerInput(7u));
	EXPECT_FALSE(router.TryAcceptUiRigTriggerInput(8u));
	EXPECT_TRUE(router.RequestCloseRigTriggerInputFromUi(7u));
	EXPECT_FALSE(router.TryAcceptUiRigTriggerInput(7u));
	EXPECT_EQ(7u, router.AcknowledgeRigTriggerInputCloseFromJob());
	EXPECT_TRUE(router.RigTriggerInputReadyForAudioBoundary(7u));
	EXPECT_TRUE(router.OpenRigTriggerInput(7u));
	EXPECT_TRUE(router.TryAcceptUiRigTriggerInput(7u));
}

TEST(MidiRouterChannelOverride, StaleAndUntaggedIngressCannotCrossRoutingRevisions)
{
	EXPECT_TRUE(midi::MidiRouter::IsCurrentRigIngressRevision(12u, 12u));
	EXPECT_FALSE(midi::MidiRouter::IsCurrentRigIngressRevision(11u, 12u));
	EXPECT_FALSE(midi::MidiRouter::IsCurrentRigIngressRevision(13u, 12u));
	EXPECT_FALSE(midi::MidiRouter::IsCurrentRigIngressRevision(0u, 12u));
}

TEST(MidiRouter, SeparatePedalTogglesOnlyThePreparedKeyboardLessonWithoutPumping)
{
	midi::ArpInput pedal;
	auto keys = std::make_shared<midi::ArpInput>();
	pedal.Bind(7, 81);
	keys->Prepare(11, 7);
	pedal.LinkSwitch(keys, 11);
	auto tap = [&] {
		EXPECT_TRUE(pedal.Divert({0, 0xb0, 81, 127}, 7));
		EXPECT_TRUE(pedal.Divert({0, 0xb0, 81, 0}, 7));
	};
	tap();
	EXPECT_TRUE(keys->Divert(midi::MidiEvent::MakeNoteOn(1, 0, 60, 100), 7));
	tap();
	EXPECT_EQ(midi::ArpInput::Finished, keys->State());
	EXPECT_TRUE(keys->Divert(midi::MidiEvent::MakeNoteOff(2, 0, 60), 7));
	EXPECT_FALSE(keys->Divert(midi::MidiEvent::MakeNoteOn(3, 0, 61, 100), 7));
	keys->Prepare(12, 7);
	tap();
	EXPECT_EQ(midi::ArpInput::Ready, keys->State());
}

TEST(MidiRouter, ArpPedalGatesBothConsumersBeforePumpAndOwnsTrailingReleases)
{
	midi::ArpInput keys, other;
	keys.Bind(7, 81);
	keys.Prepare(1, 7);
	auto send = [&](midi::MidiEvent event) { return keys.Divert(event, 7); };
	const midi::MidiEvent pedal{0, 0xb0, 81, 127};
	const auto on = midi::MidiEvent::MakeNoteOn(0, 3, 60, 117);
	EXPECT_TRUE(send(pedal));
	EXPECT_TRUE(send(pedal));
	EXPECT_TRUE(send(on));
	EXPECT_TRUE(send({0, 0xb3, 64, 127}));
	EXPECT_FALSE(other.Divert(on, 7));
	EXPECT_TRUE(send({0, 0xb0, 81, 0}));
	EXPECT_TRUE(send(pedal));
	ASSERT_EQ(midi::ArpInput::Finished, keys.State());
	EXPECT_FALSE(send(midi::MidiEvent::MakeNoteOn(0, 4, 60, 50)));
	EXPECT_TRUE(send(midi::MidiEvent::MakeNoteOn(0, 3, 60, 0)));
	EXPECT_TRUE(send({0, 0xb3, 64, 0}));
	midi::ArpInput::Item item;
	ASSERT_TRUE(keys.Notes.Pop(item));
	EXPECT_EQ(117, item.Event.data2);
	EXPECT_FALSE(keys.Notes.Pop(item));
	keys.Prepare(2, 7);
	keys.Toggle();
	EXPECT_EQ(midi::ArpInput::Busy, keys.State());
	EXPECT_FALSE(send(midi::MidiEvent::MakeNoteOff(0, 4, 60)));
	keys.Prepare(3, 7);
	keys.Toggle();
	for (unsigned i = 0; i < 256; ++i) ASSERT_TRUE(send(on));
	EXPECT_EQ(midi::ArpInput::Failed, keys.State());
	keys.Cancel();
	EXPECT_TRUE(send(midi::MidiEvent::MakeNoteOff(0, 3, 60)));
	EXPECT_FALSE(send(on));
	keys.Bind(8, 82);
	EXPECT_TRUE(keys.Divert({0, 0xb0, 81, 0}, 8)); // Previous Rig still owns the up edge.
	EXPECT_FALSE(keys.Divert(pedal, 8));
	EXPECT_TRUE(keys.Divert({0, 0xb0, 82, 127}, 8));
	EXPECT_EQ(midi::ArpInput::Choose, keys.State());
	keys.Cancel();
	EXPECT_TRUE(keys.Divert({0, 0xb0, 82, 0}, 8));
	EXPECT_TRUE(keys.Divert({0, 0xb0, 82, 127}, 8));
	keys.ResetAfterSuspend();
	keys.Prepare(4, 8);
	EXPECT_TRUE(keys.Divert({0, 0xb0, 82, 127}, 8));
	EXPECT_TRUE(keys.Divert(on, 8));
}
