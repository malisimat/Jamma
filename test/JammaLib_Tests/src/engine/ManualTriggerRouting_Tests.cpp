#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "actions/TouchAction.h"
#include "engine/ManualTriggerRouting.h"
#include "engine/RigSnapshot.h"
#include "engine/Trigger.h"
#include "io/UserConfig.h"
#include "midi/MidiEvent.h"
#include "EngineTestBuilders.h"
#include "TriggerTestReceivers.h"

using actions::TouchAction;
using actions::TriggerAction;
using engine::Trigger;
using engine::TriggerParams;
using test::MakeTestStation;
using test::SequenceTriggerReceiver;
using test::TestTriggerPunchTarget;

class ManualTriggerRoutingTest : public testing::Test
{
protected:
	static constexpr std::uint64_t Revision = 12u;
	static constexpr unsigned int First = 65u, Second = 66u, DitchA = 67u, DitchB = 68u;

	engine::ManualTriggerRouting Routing;
	std::shared_ptr<engine::RigSnapshot> Rig = std::make_shared<engine::RigSnapshot>();
	std::shared_ptr<SequenceTriggerReceiver> FirstReceiver = std::make_shared<SequenceTriggerReceiver>();
	std::shared_ptr<SequenceTriggerReceiver> SecondReceiver = std::make_shared<SequenceTriggerReceiver>();
	std::shared_ptr<Trigger> A = std::make_shared<Trigger>(TriggerParams{});
	std::shared_ptr<Trigger> B = std::make_shared<Trigger>(TriggerParams{});
	std::shared_ptr<Trigger> Unassigned = std::make_shared<Trigger>(TriggerParams{});
	std::int64_t TimeUsec = 100000;
	std::optional<io::UserConfig> Config;

	void SetUp() override
	{
		Rig->Revision = Revision;
		Rig->Triggers = {{"a", 0u, A, 0u}, {"b", 1u, B, 1u}, {"unassigned", 2u, Unassigned}};
		A->SetReceiver(FirstReceiver);
		B->SetReceiver(SecondReceiver);
		Binding(engine::TRIGGER_CONTROL_ACTIVATE, engine::TRIGGER_KEY, First, First);
		Binding(engine::TRIGGER_CONTROL_ACTIVATE, engine::TRIGGER_KEY, Second, Second);
		Binding(engine::TRIGGER_CONTROL_DITCH, engine::TRIGGER_KEY, DitchA, DitchA);
		Binding(engine::TRIGGER_CONTROL_DITCH, engine::TRIGGER_KEY, DitchB, DitchB);
	}

	void Binding(engine::TriggerControl role, engine::TriggerSource source, unsigned int press,
		unsigned int release, const std::string& device = {}, unsigned int releaseState = 0u)
	{
		Rig->InputDispatch.ManualBindings.Add(role, {{source, press, 1u, device}, {source, release, releaseState, device}});
	}

	void Apply(std::initializer_list<std::string> ids)
	{
		Routing.PublishRig(Rig);
		for (const auto& id : ids) ASSERT_TRUE(Routing.Toggle(Revision, id));
		Boundary();
		Routing.Pump();
	}

	void Boundary()
	{
		for (const auto& row : Rig->Triggers) row.Instance->OnTick(std::chrono::steady_clock::now(), 0u, Config, {}, Rig->Revision);
	}

	void Settle()
	{
		// One input edge may be parked while an earlier structural command waits for its result.
		for (int i = 0; i < 5; ++i)
		{
			Boundary();
			for (const auto& row : Rig->Triggers) row.Instance->ProcessStructuralActionsOnJob(Config, {});
		}
		Boundary();
		Routing.Pump();
	}

	bool Key(unsigned int key, bool down, std::optional<std::uint32_t> sample = {})
	{
		return Physical(engine::TRIGGER_KEY, key, key, down, "", sample);
	}

	bool Physical(engine::TriggerSource source, unsigned int effective, unsigned int physical, bool down,
		const std::string& device, std::optional<std::uint32_t> sample = {})
	{
		TimeUsec += 100000;
		return Routing.Route(Rig->Revision, source == engine::TRIGGER_KEY ? engine::TRIGGER_INPUT_UI : engine::TRIGGER_INPUT_JOB,
			{source, effective, down ? 1u : 0u, physical, device, TimeUsec, sample}, true, true, {});
	}
};

TEST_F(ManualTriggerRoutingTest, ReorderWaitsForHoldsAndPreservesIdleManualSelection)
{
	Apply({"a", "b"});
	ASSERT_TRUE(Routing.CanReorderRig(Revision));
	ASSERT_TRUE(Key(DitchA, true));
	EXPECT_FALSE(Routing.CanReorderRig(Revision));
	ASSERT_TRUE(Key(DitchA, false));
	Settle();
	ASSERT_TRUE(Routing.CanReorderRig(Revision));

	const auto quarantined = engine::ManualTriggerRouting::PhysicalEdge{
		engine::TRIGGER_KEY, First, 1u, First, "", TimeUsec, {}, {}};
	EXPECT_TRUE(Routing.Route(Revision, engine::TRIGGER_INPUT_UI, quarantined, true, false, {}));
	EXPECT_TRUE(Routing.CanReorderRig(Revision));

	auto reordered = std::make_shared<engine::RigSnapshot>(*Rig);
	reordered->Revision = Revision + 1u;
	reordered->ReorderedFromRevision = Revision;
	std::swap(reordered->Triggers[0], reordered->Triggers[1]);
	Rig = reordered;
	Routing.PublishRig(Rig);
	EXPECT_EQ(reordered->Revision, Routing.Applied()->RigRevision);
	EXPECT_EQ((std::vector<std::string>{ "b", "a" }), Routing.Applied()->Selected);
	EXPECT_TRUE(Routing.CanReorderRig(reordered->Revision));
	EXPECT_TRUE(Key(First, true)); // Duplicate down remains quarantined.
	EXPECT_TRUE(Routing.CanReorderRig(reordered->Revision));
	EXPECT_TRUE(Key(First, false));
	EXPECT_TRUE(Key(First, true)); // New physical hold reaches the same selected Triggers.
	EXPECT_FALSE(Routing.CanReorderRig(reordered->Revision));
}

TEST_F(ManualTriggerRoutingTest, ConfiguredSourcesFanOutToSelectedRowsWithEmptyLocalBindings)
{
	Binding(engine::TRIGGER_CONTROL_ACTIVATE, engine::TRIGGER_SERIAL, 5u, 5u, "pedals");
	Binding(engine::TRIGGER_CONTROL_DITCH, engine::TRIGGER_KEY, First, First);
	Binding(engine::TRIGGER_CONTROL_ACTIVATE, engine::TRIGGER_KEY, First, First);
	Routing.PublishRig(Rig);
	bool legacy = false;
	EXPECT_FALSE(Routing.Route(Revision, engine::TRIGGER_INPUT_UI,
		{engine::TRIGGER_KEY, First, 1u, First, "", TimeUsec, {}}, true, true, [&](auto*) { legacy = true; }));
	EXPECT_TRUE(legacy);
	Routing.Route(Revision, engine::TRIGGER_INPUT_UI,
		{engine::TRIGGER_KEY, First, 0u, First, "", TimeUsec, {}}, true, true, [](auto*) {});

	Apply({"a", "b", "unassigned"});
	EXPECT_FALSE(Key(90u, true));
	EXPECT_FALSE(Physical(engine::TRIGGER_SERIAL, 5u, 5u, true, "other"));
	EXPECT_TRUE(Physical(engine::TRIGGER_SERIAL, 5u, 5u, true, "pedals"));
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_EQ(B->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_EQ(Unassigned->GetState(), engine::TRIGSTATE_DEFAULT);
	Physical(engine::TRIGGER_SERIAL, 5u, 5u, false, "pedals");
	EXPECT_TRUE(Key(First, true));
	Settle();
	ASSERT_EQ(FirstReceiver->Actions().size(), 2u);
	ASSERT_EQ(SecondReceiver->Actions().size(), 2u);
	EXPECT_EQ(FirstReceiver->Actions().back().ActionType, TriggerAction::TRIGGER_REC_END);
	EXPECT_FALSE(A->IsDitchInputDown());
}

TEST_F(ManualTriggerRoutingTest, StaleReleaseClearsOnlyQuarantinedHoldsItCouldHaveFollowed)
{
	const std::string keys = "keys", pedals = "pedals";
	const auto note = Trigger::MidiValueOnChannel(0x103cu, 1u);
	Binding(engine::TRIGGER_CONTROL_ACTIVATE, engine::TRIGGER_MIDI, note, note, keys);
	Binding(engine::TRIGGER_CONTROL_ACTIVATE, engine::TRIGGER_SERIAL, 5u, 5u, pedals);
	Routing.PublishRig(Rig);
	using Edge = engine::ManualTriggerRouting::PhysicalEdge;
	const std::array presses{Edge{engine::TRIGGER_MIDI, note, 1u, note, keys, TimeUsec, {}, {}},
		Edge{engine::TRIGGER_SERIAL, 5u, 1u, 5u, pedals, TimeUsec, {}, {}}};
	for (const auto& press : presses)
		Routing.Route(Revision, engine::TRIGGER_INPUT_JOB, press, true, false, {});

	auto reordered = std::make_shared<engine::RigSnapshot>(*Rig);
	reordered->Revision = Revision + 1u;
	reordered->ReorderedFromRevision = Revision;
	Routing.PublishRig(reordered);
	for (const auto& press : presses)
	{
		auto release = press;
		release.State = 0u;
		int dispatched = 0;
		const auto normal = [&](auto*) { ++dispatched; };
		Routing.ReleaseQuarantinedBeforeReorder(reordered->Revision, Revision, press);
		Routing.Route(reordered->Revision, engine::TRIGGER_INPUT_JOB, press, true, true, normal);
		EXPECT_EQ(0, dispatched);
		Routing.ReleaseQuarantinedBeforeReorder(reordered->Revision, Revision, release);
		Routing.Route(reordered->Revision, engine::TRIGGER_INPUT_JOB, press, true, false, {});
		Routing.ReleaseQuarantinedBeforeReorder(reordered->Revision, Revision, release);
		Routing.Route(reordered->Revision, engine::TRIGGER_INPUT_JOB, press, true, true, normal);
		EXPECT_EQ(0, dispatched);
		Routing.Route(reordered->Revision, engine::TRIGGER_INPUT_JOB, release, true, true, normal);
		Routing.Route(reordered->Revision, engine::TRIGGER_INPUT_JOB, press, true, true, normal);
		EXPECT_EQ(1, dispatched);
	}
}

TEST_F(ManualTriggerRoutingTest, IndependentActivateHoldsAndStaleStop)
{
	Apply({"a"});
	EXPECT_TRUE(Key(First, true, 1000u));
	Settle();
	EXPECT_TRUE(Key(Second, true, 999u));
	EXPECT_TRUE(Key(Second, false, 1200u));
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_TRUE(A->IsActivateInputDown());
	EXPECT_TRUE(Key(Second, true, 1500u));
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_DEFAULT);
	EXPECT_TRUE(Key(First, false, 1600u));
	Boundary();
	EXPECT_TRUE(A->IsActivateInputDown());
	EXPECT_TRUE(Key(Second, false, 1700u));
	Boundary();
	EXPECT_FALSE(A->IsActivateInputDown());
	EXPECT_TRUE(SecondReceiver->Actions().empty());
}

TEST_F(ManualTriggerRoutingTest, TwoDitchReleasesCannotDiscardSuccessiveTakes)
{
	Apply({"a"});
	for (int i = 0; i < 2; ++i)
	{
		Key(First, true);
		Settle();
		Key(First, false);
		Key(Second, true);
		Settle();
		Key(Second, false);
		Boundary();
	}
	EXPECT_TRUE(Key(DitchA, true));
	EXPECT_TRUE(Key(DitchB, true));
	EXPECT_TRUE(Key(DitchB, false));
	EXPECT_TRUE(Key(DitchA, false));
	Settle();
	const auto count = std::count_if(FirstReceiver->Actions().begin(), FirstReceiver->Actions().end(),
		[](const auto& command) { return command.ActionType == TriggerAction::TRIGGER_DITCH; });
	EXPECT_EQ(count, 1);
	EXPECT_FALSE(A->IsDitchInputDown());
}

TEST_F(ManualTriggerRoutingTest, FirstAndLastSelectionQuarantineHoldsAcrossCutovers)
{
	Routing.PublishRig(Rig);
	Key(First, true);
	ASSERT_TRUE(Routing.Toggle(Revision, "a"));
	ASSERT_TRUE(Routing.Toggle(Revision, "b"));
	ASSERT_TRUE(Routing.Toggle(Revision, "b"));
	EXPECT_TRUE(Routing.Applied()->Selected.empty());
	Routing.Pump();
	EXPECT_TRUE(Routing.Applied()->Selected.empty());
	Boundary();
	Routing.Pump();
	EXPECT_EQ(Routing.Applied()->Selected, std::vector<std::string>{"a"});
	EXPECT_TRUE(Key(First, true)); // Repeat from before the cutover.
	Settle();
	EXPECT_TRUE(FirstReceiver->Actions().empty());
	EXPECT_TRUE(Key(First, false));
	EXPECT_TRUE(Key(First, true));
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);

	ASSERT_TRUE(Routing.Toggle(Revision, "a"));
	EXPECT_TRUE(Key(DitchA, true)); // Press while the fence is closed.
	Boundary();
	Routing.Pump();
	EXPECT_TRUE(Routing.Applied()->Selected.empty());
	EXPECT_TRUE(Key(First, false));
	EXPECT_TRUE(Key(DitchA, false));
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_FALSE(A->IsActivateInputDown());
	EXPECT_FALSE(A->IsDitchInputDown());
}

TEST_F(ManualTriggerRoutingTest, SplitMidiReleasePinsDeviceAndOriginalChannelAcrossOverrideChanges)
{
	const auto original = Trigger::MidiValueOnChannel(0x103cu, 1u);
	const auto another = Trigger::MidiValueOnChannel(0x103cu, 2u);
	const auto effective = Trigger::MidiValueOnChannel(0x103cu, 7u);
	const auto release = Trigger::MidiValueOnChannel(0x103du, 7u);
	const auto physicalRelease = Trigger::MidiValueOnChannel(0x103du, 1u);
	const auto otherRelease = Trigger::MidiValueOnChannel(0x103du, 2u);
	Binding(engine::TRIGGER_CONTROL_ACTIVATE, engine::TRIGGER_MIDI, effective, release, "pad", 1u);
	Binding(engine::TRIGGER_CONTROL_DITCH, engine::TRIGGER_MIDI, release, release, "pad");
	Apply({"a"});
	EXPECT_TRUE(Physical(engine::TRIGGER_MIDI, effective, original, true, "pad", 100u));
	Settle();
	EXPECT_TRUE(Physical(engine::TRIGGER_MIDI, effective, another, true, "pad", 200u));
	Settle();
	EXPECT_FALSE(Physical(engine::TRIGGER_MIDI, physicalRelease, physicalRelease, true, "other", 211u));
	EXPECT_TRUE(Physical(engine::TRIGGER_MIDI, physicalRelease, physicalRelease, true, "pad", 213u));
	Boundary();
	EXPECT_TRUE(A->IsActivateInputDown());
	EXPECT_TRUE(Physical(engine::TRIGGER_MIDI, otherRelease, otherRelease, true, "pad", 214u));
	Boundary();
	EXPECT_FALSE(A->IsActivateInputDown());
	EXPECT_FALSE(A->IsDitchInputDown());
	EXPECT_EQ(FirstReceiver->Actions().size(), 2u);
}

TEST_F(ManualTriggerRoutingTest, ManualMidiStartKeepsStationChannelAndEachRecipientsCaptureDevice)
{
	const auto physical = Trigger::MidiValueOnChannel(0x103cu, 1u);
	const auto effectiveTrigger = Trigger::MidiValueOnChannel(0x103cu, 7u);
	constexpr std::uint8_t effectiveStation = 4u;
	const std::string device = "pad";
	Binding(engine::TRIGGER_CONTROL_ACTIVATE, engine::TRIGGER_MIDI, effectiveTrigger, effectiveTrigger, device);
	Rig->Rig.Triggers.resize(3u);
	Rig->Rig.Triggers[0].CaptureInputs.Midi = {"keys", device};
	Rig->Rig.Triggers[1].CaptureInputs.Midi = {device, "keys"};
	Rig->Rig.Triggers[2].CaptureInputs.Midi = {"keys"};
	auto thirdReceiver = std::make_shared<SequenceTriggerReceiver>();
	Unassigned->SetReceiver(thirdReceiver);
	Apply({"a", "b", "unassigned"});

	ASSERT_TRUE(Routing.Route(Revision, engine::TRIGGER_INPUT_JOB,
		{engine::TRIGGER_MIDI, effectiveTrigger, 1u, physical, device, TimeUsec, 100u, effectiveStation},
		true, true, {}));
	Settle();

	const auto expectSource = [=](const auto& receiver, std::optional<std::uint16_t> deviceIndex)
	{
		ASSERT_EQ(receiver->Actions().size(), 1u);
		const auto& action = receiver->Actions().front();
		EXPECT_EQ(action.ActionType, TriggerAction::TRIGGER_REC_START);
		ASSERT_TRUE(action.CaptureMidiSource);
		EXPECT_EQ(action.CaptureMidiSource->EffectiveChannel, effectiveStation);
		EXPECT_EQ(action.CaptureMidiSource->DeviceIndex, deviceIndex);
	};
	expectSource(FirstReceiver, 1u);
	expectSource(SecondReceiver, 0u);
	expectSource(thirdReceiver, std::nullopt);
}

TEST_F(ManualTriggerRoutingTest, NormalMidiReleaseUsesAdmittedBindingAcrossOverrideChanges)
{
	using namespace engine;
	const auto original = Trigger::MidiValueOnChannel(0x103cu, 1u);
	const auto effective = Trigger::MidiValueOnChannel(0x103cu, 7u);
	const auto splitRelease = Trigger::MidiValueOnChannel(0x103du, 7u);
	const auto physicalRelease = Trigger::MidiValueOnChannel(0x103du, 1u);
	const std::string device = "pad";
	Binding(TRIGGER_CONTROL_ACTIVATE, TRIGGER_MIDI, effective, splitRelease, device, 1u);
	ASSERT_TRUE(A->AddBinding({{TRIGGER_MIDI, effective, 1u, device}, {TRIGGER_MIDI, splitRelease, 1u, device}}, {}));
	Apply({});

	int normalDispatches = 0;
	auto press = [&]
	{
		TimeUsec += 100000;
		const auto normal = [&](std::vector<ManualTriggerRouting::NormalDestination>* recipients)
		{
			++normalDispatches;
			ASSERT_NE(recipients, nullptr);
			base::Action action;
			std::optional<KeyboardTriggerReceipt> receipt;
			A->QueueInputEvent(TRIGGER_INPUT_JOB, Revision, TRIGGER_MIDI, effective, 1u, action, device,
				TimeUsec, {}, &receipt);
			ASSERT_TRUE(receipt);
			recipients->push_back({A, *receipt});
		};
		Routing.Route(Revision, TRIGGER_INPUT_JOB,
			{TRIGGER_MIDI, effective, 1u, original, device, TimeUsec, {}}, true, true, normal);
	};
	press();
	Settle();
	ASSERT_TRUE(A->IsActivateInputDown());

	TimeUsec += 100000;
	Routing.Route(Revision, TRIGGER_INPUT_JOB,
		{TRIGGER_MIDI, physicalRelease, 1u, physicalRelease, device, TimeUsec, {}},
		true, true, [&](auto*) { ++normalDispatches; });
	Settle();
	EXPECT_FALSE(A->IsActivateInputDown());
	EXPECT_EQ(normalDispatches, 1);
	press();
	Settle();
	EXPECT_EQ(normalDispatches, 2);
	ASSERT_EQ(FirstReceiver->Actions().size(), 2u);
	EXPECT_EQ(FirstReceiver->Actions().back().ActionType, TriggerAction::TRIGGER_REC_END);
}

TEST_F(ManualTriggerRoutingTest, SharedSplitReleaseRetiresEveryMatchingManualPress)
{
	using namespace engine;
	Binding(TRIGGER_CONTROL_ACTIVATE, TRIGGER_SERIAL, 10u, 12u, "pedals", 1u);
	Binding(TRIGGER_CONTROL_ACTIVATE, TRIGGER_SERIAL, 11u, 12u, "pedals", 1u);
	Binding(TRIGGER_CONTROL_DITCH, TRIGGER_SERIAL, 12u, 13u, "pedals");
	Apply({"a"});

	ASSERT_TRUE(Physical(TRIGGER_SERIAL, 10u, 10u, true, "pedals"));
	Settle();
	ASSERT_TRUE(Physical(TRIGGER_SERIAL, 11u, 11u, true, "pedals"));
	Settle();
	ASSERT_TRUE(A->IsActivateInputDown());
	EXPECT_TRUE(Physical(TRIGGER_SERIAL, 12u, 12u, true, "pedals"));
	Settle();
	EXPECT_FALSE(A->IsActivateInputDown());
	EXPECT_FALSE(A->IsDitchInputDown());
}

TEST_F(ManualTriggerRoutingTest, NormalSplitReleaseAlsoAdmitsAnotherTriggersPress)
{
	using namespace engine;
	const auto cc = [](unsigned int number)
	{
		midi::MidiEvent event{};
		event.status = 0xB0u;
		event.data1 = static_cast<std::uint8_t>(number);
		event.data2 = 127u;
		unsigned int value = 0u, state = 0u;
		EXPECT_TRUE(Trigger::TryEncodeMidiEvent(event, value, state));
		return value;
	};
	const std::string device = "pad";
	Binding(TRIGGER_CONTROL_ACTIVATE, TRIGGER_MIDI, cc(10u), cc(11u), device, 1u);
	Binding(TRIGGER_CONTROL_ACTIVATE, TRIGGER_MIDI, cc(11u), cc(12u), device, 1u);
	ASSERT_TRUE(A->AddBinding({{TRIGGER_MIDI, cc(10u), 1u, device}, {TRIGGER_MIDI, cc(11u), 1u, device}}, {}));
	ASSERT_TRUE(B->AddBinding({{TRIGGER_MIDI, cc(11u), 1u, device}, {TRIGGER_MIDI, cc(12u), 1u, device}}, {}));
	Apply({});

	const auto routeControl = [&](unsigned int number)
	{
		TimeUsec += 100000;
		const auto value = cc(number);
		const auto dispatch = [&](std::vector<ManualTriggerRouting::NormalDestination>* recipients, bool pressOnly)
		{
			for (const auto& trigger : {A, B})
			{
				base::Action action;
				std::optional<KeyboardTriggerReceipt> admitted, released;
				trigger->QueueInputEvent(TRIGGER_INPUT_JOB, Revision, TRIGGER_MIDI, value, 1u, action, device,
					TimeUsec, {}, &admitted, &released, std::nullopt, pressOnly);
				EXPECT_FALSE(released);
				if (admitted && recipients) recipients->push_back({trigger, *admitted});
			}
		};
		Routing.Route(Revision, TRIGGER_INPUT_JOB, {TRIGGER_MIDI, value, 1u, value, device, TimeUsec, {}},
			true, true, [&](auto* recipients) { dispatch(recipients, false); },
			[&](auto* recipients) { dispatch(recipients, true); });
		Settle();
	};

	routeControl(10u);
	ASSERT_TRUE(A->IsActivateInputDown());
	ASSERT_FALSE(B->IsActivateInputDown());
	routeControl(11u);
	EXPECT_FALSE(A->IsActivateInputDown());
	EXPECT_TRUE(B->IsActivateInputDown());
	routeControl(12u);
	EXPECT_FALSE(B->IsActivateInputDown());
	ASSERT_EQ(FirstReceiver->Actions().size(), 1u);
	ASSERT_EQ(SecondReceiver->Actions().size(), 1u);
}

TEST_F(ManualTriggerRoutingTest, ExcludedAssignedPedalAndSourceCancellationUseTheManualRecipients)
{
	Apply({"a"});
	TouchAction pointer;
	pointer.State = TouchAction::TOUCH_DOWN;
	pointer.Touch = TouchAction::TOUCH_MOUSE;
	pointer.Index = 0;
	pointer.SetActionTime(std::chrono::steady_clock::now());
	EXPECT_TRUE(Routing.Direct(B, true, Revision, pointer, true).IsEaten);
	pointer.State = TouchAction::TOUCH_UP;
	Routing.Direct(B, true, Revision, pointer, true);
	Settle();
	EXPECT_EQ(B->GetState(), engine::TRIGSTATE_DEFAULT);
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);

	Key(DitchA, true);
	Boundary();
	Routing.RetireEndpoint(engine::TRIGGER_KEY, std::nullopt, engine::TRIGGER_INPUT_UI, false);
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_FALSE(A->IsActivateInputDown());
	EXPECT_FALSE(A->IsDitchInputDown());
	EXPECT_TRUE(Key(DitchA, false));
	EXPECT_EQ(FirstReceiver->Actions().size(), 1u);
}

TEST_F(ManualTriggerRoutingTest, UnassignedGuiPedalsUseManualRecipients)
{
	Apply({"a", "b"});
	TouchAction pointer;
	pointer.Touch = TouchAction::TOUCH_MOUSE;
	pointer.Index = 0;
	pointer.State = TouchAction::TOUCH_DOWN;
	pointer.SetActionTime(std::chrono::steady_clock::now());
	EXPECT_TRUE(Routing.Direct(Unassigned, true, Revision, pointer, true).IsEaten);
	pointer.State = TouchAction::TOUCH_UP;
	Routing.Direct(Unassigned, true, Revision, pointer, true);
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_EQ(B->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_EQ(Unassigned->GetState(), engine::TRIGSTATE_DEFAULT);
	EXPECT_FALSE(A->IsActivateInputDown());

	pointer.State = TouchAction::TOUCH_DOWN;
	Routing.Direct(Unassigned, false, Revision, pointer, true);
	pointer.State = TouchAction::TOUCH_UP;
	Routing.Direct(Unassigned, false, Revision, pointer, true);
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_DEFAULT);
	EXPECT_EQ(B->GetState(), engine::TRIGSTATE_DEFAULT);
	EXPECT_TRUE(A->GetTakes().empty());
	EXPECT_TRUE(B->GetTakes().empty());
	EXPECT_EQ(std::count_if(FirstReceiver->Actions().begin(), FirstReceiver->Actions().end(),
		[](const auto& command) { return command.ActionType == TriggerAction::TRIGGER_DITCH; }), 1);
}

TEST_F(ManualTriggerRoutingTest, SelectedPedalReachesEverySelectedTriggerAndNormalModeStaysAddressed)
{
	Apply({"a", "b"});
	TouchAction pointer;
	pointer.Touch = TouchAction::TOUCH_MOUSE;
	pointer.Index = 0;
	pointer.SetActionTime(std::chrono::steady_clock::now());
	const auto activate = [&]
	{
		pointer.State = TouchAction::TOUCH_DOWN;
		Routing.Direct(A, true, Revision, pointer, true);
		pointer.State = TouchAction::TOUCH_UP;
		Routing.Direct(A, true, Revision, pointer, true);
		Settle();
	};
	activate();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_EQ(B->GetState(), engine::TRIGSTATE_RECORDING);
	ASSERT_TRUE(Routing.Toggle(Revision, "a"));
	ASSERT_TRUE(Routing.Toggle(Revision, "b"));
	Boundary();
	Routing.Pump();
	activate();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_DEFAULT);
	EXPECT_EQ(B->GetState(), engine::TRIGSTATE_RECORDING);
}

TEST_F(ManualTriggerRoutingTest, FullDestinationRejectsPressAndFailedReleaseFencesAllRecipients)
{
	Apply({"a", "b"});
	base::Action fill;
	while (B->CanQueueManualEdge(engine::TRIGGER_INPUT_UI)) B->QueueExternalControlAction(false, false, fill, Revision);
	EXPECT_TRUE(Key(First, true));
	Settle();
	EXPECT_TRUE(FirstReceiver->Actions().empty());
	EXPECT_TRUE(SecondReceiver->Actions().empty());
	EXPECT_TRUE(Key(First, false));
	EXPECT_TRUE(Key(First, true));
	Settle();
	while (B->CanQueueManualEdge(engine::TRIGGER_INPUT_UI)) B->QueueExternalControlAction(false, false, fill, Revision);
	EXPECT_TRUE(Key(First, false));
	Boundary();
	Routing.Pump();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_EQ(B->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_FALSE(A->IsActivateInputDown());
	EXPECT_FALSE(B->IsActivateInputDown());
	EXPECT_TRUE(Key(Second, true));
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_DEFAULT);
	EXPECT_EQ(B->GetState(), engine::TRIGSTATE_DEFAULT);
}

TEST_F(ManualTriggerRoutingTest, ConsumerParksEachUncommittedBatchHeadAndUsesAdmissionSequence)
{
	Apply({"a", "b"});
	std::atomic<std::uint64_t> committed{0u};
	engine::ManualTriggerGesture firstA, firstB, secondA;
	firstA.Id = firstB.Id = 1u;
	secondA.Id = 2u;
	engine::TriggerInputEdge press{Revision, 0u, engine::TRIGGER_CONTROL_ACTIVATE, engine::TRIGGER_EDGE_DOWN, 500u};
	press.ManualGeneration = 1u;
	press.ManualSequence = 1u;
	press.CommittedSequence = &committed;
	press.Gesture = &firstA;
	A->QueueManualEdge(engine::TRIGGER_INPUT_JOB, press);
	Settle(); // Tick after the first write and before the rest of the publication.
	EXPECT_TRUE(FirstReceiver->Actions().empty());
	press.Gesture = &firstB;
	B->QueueManualEdge(engine::TRIGGER_INPUT_JOB, press);
	committed.store(1u, std::memory_order_release);
	press.Gesture = &secondA;
	press.ManualSequence = 2u;
	press.EventTimeUsec = 300u;
	A->QueueManualEdge(engine::TRIGGER_INPUT_UI, press);
	committed.store(2u, std::memory_order_release);
	Settle();
	ASSERT_EQ(FirstReceiver->Actions().size(), 2u);
	EXPECT_EQ(FirstReceiver->Actions().front().ActionType, TriggerAction::TRIGGER_REC_START);
	EXPECT_EQ(FirstReceiver->Actions().back().ActionType, TriggerAction::TRIGGER_REC_END);
	EXPECT_EQ(SecondReceiver->Actions().size(), 1u);
}


TEST_F(ManualTriggerRoutingTest, AcceptedEditKeepsStableSelectionAndUsesNewUnion)
{
	Apply({"a", "b"});
	EXPECT_FALSE(Routing.PrepareRigChange(Revision + 1u));
	Boundary();
	Routing.Pump();
	EXPECT_TRUE(Routing.PrepareRigChange(Revision + 1u));

	const auto before = Rig;
	Rig = std::make_shared<engine::RigSnapshot>();
	Rig->Revision = Revision + 1u;
	Rig->Triggers = {{"added", 0u, Unassigned}, {"a", 1u, A}};
	for (unsigned int i = 0; i < 128u; ++i)
		Binding(engine::TRIGGER_CONTROL_ACTIVATE, engine::TRIGGER_MIDI, 0x1000u + i, 0x1000u + i, "big");
	Binding(engine::TRIGGER_CONTROL_ACTIVATE, engine::TRIGGER_KEY, 'M', 'M');
	Routing.PublishRig(Rig);
	Routing.PublishRig(before);
	Boundary();
	Routing.Pump();
	EXPECT_EQ(Routing.Applied()->Selected, std::vector<std::string>{"a"});
	EXPECT_EQ(Routing.Applied()->RigRevision, Revision + 1u);
	EXPECT_FALSE(Routing.Toggle(Revision, "a"));
	EXPECT_FALSE(Key(First, true));
	EXPECT_TRUE(Physical(engine::TRIGGER_MIDI, 0x107fu, 0x107fu, true, "big"));
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_TRUE(Key('M', true));
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_DEFAULT);
	EXPECT_TRUE(SecondReceiver->Actions().empty());
}

TEST_F(ManualTriggerRoutingTest, DitchChordInvalidatesLateReleasesAndOnlyPunchOwnerCanEndPunch)
{
	auto source = std::make_shared<TestTriggerPunchTarget>();
	auto target = std::make_shared<TestTriggerPunchTarget>();
	FirstReceiver = std::make_shared<SequenceTriggerReceiver>(source, target);
	A->SetReceiver(FirstReceiver);
	Apply({"a", "b"});
	Key(DitchA, true);
	Key(DitchB, true);
	Key(First, true);
	Settle();
	ASSERT_EQ(A->GetState(), engine::TRIGSTATE_OVERDUBBING);
	Key(First, false);
	Key(DitchB, false);
	Key(DitchA, false);
	Key(First, true);
	Settle();
	ASSERT_EQ(A->GetState(), engine::TRIGSTATE_PUNCHEDIN);
	Key(Second, true);
	Key(Second, false);
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_PUNCHEDIN);
	ASSERT_TRUE(Routing.Toggle(Revision, "b"));
	Boundary();
	Routing.Pump();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_OVERDUBBING);
	EXPECT_FALSE(A->IsDitchInputDown());
	EXPECT_FALSE(A->IsActivateInputDown());
	EXPECT_TRUE(Key(First, false));
	EXPECT_EQ(std::count_if(FirstReceiver->Actions().begin(), FirstReceiver->Actions().end(),
		[](const auto& command) { return command.ActionType == TriggerAction::TRIGGER_DITCH; }), 0);
}

TEST_F(ManualTriggerRoutingTest, DebounceIsPerPhysicalControlAndARejectedGestureIsNeverReplayed)
{
	TriggerParams parameters;
	parameters.DebounceMs = 500u;
	A = std::make_shared<Trigger>(parameters);
	A->SetReceiver(FirstReceiver);
	Rig->Triggers[0].Instance = A;
	Apply({"a"});
	Key(First, true);
	Settle();
	Key(First, false);
	Key(First, true);
	Key(First, false);
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);
	EXPECT_FALSE(A->IsActivateInputDown());
	Key(Second, true);
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_DEFAULT);
	EXPECT_EQ(FirstReceiver->Actions().size(), 2u);
}


TEST_F(ManualTriggerRoutingTest, SharedStationKeepsIndependentCaptureOwnership)
{
	Config.emplace();
	Config->Audio.NumChannelsIn = 2u;
	Config->Trigger = {0u, 0u};
	Config->Loop = {0u};
	auto station = MakeTestStation("manual-shared-station");
	TriggerParams record;
	record.InputChannels = {0u};
	A = std::make_shared<Trigger>(record);
	B = std::make_shared<Trigger>(record);
	A->SetReceiver(station);
	B->SetReceiver(station);
	Rig->Triggers[0].Instance = A;
	Rig->Triggers[1].Instance = B;
	Apply({"a", "b"});
	Key(First, true, 10000u);
	Settle();
	ASSERT_EQ(A->GetState(), engine::TRIGSTATE_RECORDING);
	ASSERT_EQ(B->GetState(), engine::TRIGSTATE_RECORDING);
	ASSERT_EQ(A->GetTakes().size(), 1u);
	ASSERT_EQ(B->GetTakes().size(), 1u);
	const auto aId = A->GetTakes()[0].TargetTakeId;
	const auto bId = B->GetTakes()[0].TargetTakeId;
	EXPECT_NE(aId, bId);
	EXPECT_EQ(station->GetLoopTakeSnapshot().size(), 2u);

	ASSERT_TRUE(Routing.Toggle(Revision, "b"));
	Boundary();
	Routing.Pump();
	Key(First, false, 10200u);
	Key(DitchA, true, 10300u);
	Key(DitchA, false, 10400u);
	Settle();
	EXPECT_EQ(A->GetState(), engine::TRIGSTATE_DEFAULT);
	EXPECT_EQ(B->GetState(), engine::TRIGSTATE_RECORDING);
	ASSERT_EQ(station->GetLoopTakeSnapshot().size(), 1u);
	EXPECT_EQ(station->GetLoopTakeSnapshot().front()->Id(), bId);
}
