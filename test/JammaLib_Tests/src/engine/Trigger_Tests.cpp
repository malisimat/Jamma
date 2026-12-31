#include "EngineTestBuilders.h"
#include "SceneTestFixture.h"
#include "TriggerTestReceivers.h"

#include "gtest/gtest.h"
#include <initializer_list>
#include <optional>
#include <sstream>
#include <stdexcept>
#include "resources/ResourceLib.h"
#include "midi/MidiEvent.h"
#include "engine/LoopTake.h"
#include "engine/Scene.h"
#include "engine/Station.h"
#include "engine/Trigger.h"
#include "io/UserConfig.h"
#include "io/Json.h"
#include "io/RigFile.h"

namespace engine
{
    class TriggerSourceLossTestAccess
    {
    public:
		static void SeedHistoricalDelayedBorrowers(Trigger& trigger, base::ActionReceiver* removed,
			base::TriggerPunchTarget* removedTarget, base::TriggerPunchTarget* survivorTarget)
		{
			trigger._loopTakeHistorySize = 1u;
			trigger._loopTakeHistory[0].Receiver = removed;
			trigger._loopTakeHistory[0].Token = 17u;
			trigger._delayedPunchActions[0] = {removedTarget, 64u, true, 17u};
			trigger._delayedPunchActions[1] = {survivorTarget, 64u, true, 18u};
			trigger._delayedPunchActionCount = 2u;
			trigger._pendingDitchDelayedPunchActions[0] = {removedTarget, 64u, true, 17u};
			trigger._pendingDitchDelayedPunchActionCount = 1u;
			trigger._delayedActions[0] = {64u, 0.0, 17u, nullptr};
			trigger._delayedActionCount = 1u;
			trigger._pendingDitchDelayedActions[0] = {64u, 0.0, 17u, nullptr};
			trigger._pendingDitchDelayedActionCount = 1u;
		}
		static bool HasRemovedDelayedBorrowers(const Trigger& trigger)
		{
			return trigger._delayedActionCount != 0u || trigger._pendingDitchDelayedActionCount != 0u ||
				trigger._pendingDitchDelayedPunchActionCount != 0u;
		}
        static std::size_t CaptureSessionCount(const Trigger& trigger)
        {
            return trigger._captureSessionCount;
        }

        static unsigned int SaturateStructuralQueue(Trigger& trigger)
        {
            Trigger::StructuralCommand command;
            command.ActionType = actions::TriggerAction::TRIGGER_PUNCHIN_END;
            command.Sequence = 10000u;
            unsigned int count = 0u;
            while (trigger._structuralCommands.Push(command)) ++count;
            return count;
        }
    };
}

using base::ActionSender;
using base::ActionReceiver;
using engine::Loop;
using engine::LoopTake;
using engine::LoopTakeParams;
using engine::Scene;
using engine::SceneParams;
using engine::Station;
using engine::StationParams;
using engine::Trigger;
using engine::TriggerParams;
using utils::Timer;
using actions::TriggerAction;
using actions::KeyAction;
using audio::MergeMixBehaviourParams;
using test::MakeTestStation;
using test::SequenceTriggerReceiver;
using test::TestScene;
using test::TestTriggerPunchTarget;

const unsigned int ActivateChar = 49;
const unsigned int DitchChar = 50;

Time GetTime()
{
	return std::chrono::steady_clock::now();
}

Time OffsetTime(const Time t, unsigned int ms)
{
	return t + std::chrono::milliseconds(ms);
}

template <typename TriggerPointer>
static void CompleteQueuedStructuralAction(const TriggerPointer& trigger,
	const std::optional<io::UserConfig>& cfg = std::nullopt,
	std::uint64_t revision = 0u)
{
	trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt);
	trigger->OnTick(GetTime(), 0u, cfg, std::nullopt, revision);
}

template <typename TriggerPointer>
static void TickAndComplete(const TriggerPointer& trigger,
	unsigned int samps = 0u,
	const std::optional<io::UserConfig>& cfg = std::nullopt,
	std::uint64_t revision = 0u)
{
	trigger->OnTick(GetTime(), samps, cfg, std::nullopt, revision);
	CompleteQueuedStructuralAction(trigger, cfg, revision);
}

static void SendMidiEvent(const std::shared_ptr<Trigger>& trigger, const midi::MidiEvent& event, Time t)
{
	base::Action midiAction;
	midiAction.SetActionTime(t);
	const auto eventMicros = std::chrono::duration_cast<std::chrono::microseconds>(
		t.time_since_epoch()).count();
	trigger->QueueMidiInputEvent(engine::TRIGGER_INPUT_JOB, 0u,
		event, midiAction, eventMicros, "TriggerPad");
	TickAndComplete(trigger);
}

class MockedTriggerReceiver :
	public ActionReceiver
{
public:
	MockedTriggerReceiver() :
		ActionReceiver(),
		_expected(TriggerAction::TRIGGER_REC_START),
		_lastMatched(false),
		_numTimesCalled(0) {}
	MockedTriggerReceiver(TriggerAction::TriggerActionType expected) :
		ActionReceiver(),
		_expected(expected),
		_lastMatched(false),
		_numTimesCalled(0) {}
public:
	virtual actions::ActionResult OnAction(actions::TriggerAction action)
	{
		_numTimesCalled++;
		_lastMatched = action.ActionType == _expected;

		return { _lastMatched, "", "", actions::ACTIONRESULT_DEFAULT, nullptr, std::weak_ptr<base::GuiElement>() };
	};
	void SetExpected(TriggerAction::TriggerActionType expected) { _expected = expected; }
	bool GetLastMatched() const { return _lastMatched; }
	int GetNumTimesCalled() const { return _numTimesCalled; }

private:
	TriggerAction::TriggerActionType _expected;
	bool _lastMatched;
	int _numTimesCalled;
};

class BounceLevelSink : public base::MultiAudioSink
{
public:
	void OnBlockWriteChannel(unsigned int, const base::AudioWriteRequest& request, int) override
	{
		LastBounceLevel = request.fadeNew;
	}

	float LastBounceLevel = -1.0f;
};

class RoutingHistoryReceiver : public ActionReceiver
{
public:
	explicit RoutingHistoryReceiver(std::string name) : _name(std::move(name)) {}

	actions::ActionResult OnAction(actions::TriggerAction action) override
	{
		_actions.push_back(action);
		const auto id = action.ActionType == TriggerAction::TRIGGER_REC_START ?
			_name + "-" + std::to_string(++_nextTake) : std::string();
		actions::ActionResult result{ true, "", id, actions::ACTIONRESULT_DEFAULT, nullptr,
			std::weak_ptr<base::GuiElement>() };
		if (action.ActionType == TriggerAction::TRIGGER_DITCH)
			result.DitchResult = actions::DitchDisposition::Removed;
		return result;
	}

	const std::vector<TriggerAction>& Actions() const noexcept { return _actions; }

private:
	std::string _name;
	unsigned int _nextTake = 0u;
	std::vector<TriggerAction> _actions;
};

class ConfigurableTriggerReceiver :
	public ActionReceiver
{
public:
	explicit ConfigurableTriggerReceiver(bool eat = true,
		actions::DitchDisposition ditchResult = actions::DitchDisposition::Removed) :
		_eat(eat),
		_ditchResult(ditchResult)
	{
	}

	virtual actions::ActionResult OnAction(actions::TriggerAction action)
	{
		_actions.push_back(action);
		actions::ActionResult result{
			_eat,
			"source-loop-take",
			"target-loop-take",
			actions::ACTIONRESULT_DEFAULT,
			nullptr,
			std::weak_ptr<base::GuiElement>()
		};
		if (_eat && action.ActionType == TriggerAction::TRIGGER_DITCH)
			result.DitchResult = _ditchResult;
		return result;
	}

	const std::vector<TriggerAction>& Actions() const
	{
		return _actions;
	}

private:
	bool _eat;
	actions::DitchDisposition _ditchResult;
	std::vector<TriggerAction> _actions;
};

class TriggerTestTake :
	public LoopTake
{
public:
	TriggerTestTake(LoopTakeParams params,
		audio::AudioMixerParams mixerParams) :
		LoopTake(params, mixerParams)
	{
	}

	std::size_t MidiLoopEventCount(std::size_t index = 0u) const
	{
		if (index >= _midiLoops.size() || !_midiLoops[index])
			return 0u;

		return _midiLoops[index]->EventCount();
	}
};

std::shared_ptr<TriggerTestTake> MakeTestLoopTake(const std::string& id = "take-0")
{
	LoopTakeParams params;
	params.Id = id;
	params.Size = { 100, 100 };
	MergeMixBehaviourParams merge;
	auto mixerParams = LoopTake::GetMixerParams(params.Size, merge);
	return std::make_shared<TriggerTestTake>(params, mixerParams);
}

std::unique_ptr<Trigger> MakeDefaultTrigger(std::shared_ptr<ActionReceiver> receiver,
	unsigned int debounceMs)
{
	auto activateBind = engine::DualBinding();
	activateBind.SetDown(engine::TriggerBinding(engine::TRIGGER_KEY, ActivateChar, 1), true);

	auto ditchBind = engine::DualBinding();
	ditchBind.SetRelease(engine::TriggerBinding(engine::TRIGGER_KEY, DitchChar, 0), true);

	TriggerParams trigParams;
	trigParams.Activate = { activateBind };
	TriggerParams ditchParams;
	trigParams.Ditch = { ditchBind };
	trigParams.DebounceMs = debounceMs;
	auto trigger = std::make_unique<Trigger>(trigParams);
	trigger->SetReceiver(receiver);

	return std::move(trigger);
}

struct TriggerKeyEdge
{
	unsigned int Key;
	decltype(KeyAction::KeyActionType) State;
	int ExpectedCalls;
	std::optional<TriggerAction::TriggerActionType> ExpectedAction = std::nullopt;
	std::optional<unsigned int> AdvanceMs = std::nullopt;
	bool CheckPreviousMatch = false;
};

static void RunTriggerKeyEdges(Trigger& trigger, MockedTriggerReceiver& receiver,
	std::initializer_list<TriggerKeyEdge> edges)
{
	auto action = KeyAction();
	std::optional<Time> time;
	std::size_t index = 0u;
	for (const auto& edge : edges)
	{
		SCOPED_TRACE(testing::Message() << "Edge " << index << ", key " << edge.Key
			<< (edge.State == KeyAction::KEY_DOWN ? " down" : " up"));
		++index;
		if (edge.ExpectedAction)
			receiver.SetExpected(*edge.ExpectedAction);
		if (edge.AdvanceMs)
		{
			if (!time) time = GetTime();
			time = OffsetTime(*time, *edge.AdvanceMs);
			action.SetActionTime(*time);
		}
		action.KeyChar = edge.Key;
		action.KeyActionType = edge.State;
		trigger.OnAction(action);
		if (edge.ExpectedAction || edge.CheckPreviousMatch)
			ASSERT_TRUE(receiver.GetLastMatched());
		ASSERT_EQ(edge.ExpectedCalls, receiver.GetNumTimesCalled());
	}
}

std::shared_ptr<Trigger> MakeSharedDefaultTrigger(unsigned int debounceMs = 0u)
{
	auto activateBind = engine::DualBinding();
	activateBind.SetDown(engine::TriggerBinding(engine::TRIGGER_KEY, ActivateChar, 1), true);

	auto ditchBind = engine::DualBinding();
	ditchBind.SetRelease(engine::TriggerBinding(engine::TRIGGER_KEY, DitchChar, 0), true);

	TriggerParams trigParams;
	trigParams.Activate = { activateBind };
	trigParams.Ditch = { ditchBind };
	trigParams.DebounceMs = debounceMs;
	return std::make_shared<Trigger>(trigParams);
}

static io::RigFile::Trigger MakeMidiRigTrigger(const std::string& name,
	unsigned int activateState = 1u,
	io::RigFile::MidiTriggerEvent ditchKind = io::RigFile::CC,
	unsigned int ditchCode = 64u,
	unsigned int ditchState = 1u)
{
	io::RigFile::Trigger definition;
	definition.Id = "test-trigger";
	definition.Name = name;
	definition.ControlBindings.Activate.push_back({
		io::RigFile::BindingSource::Midi, "TriggerPad",
		{60u, activateState, io::RigFile::NOTE, 0u},
		{60u, 1u - activateState, io::RigFile::NOTE, 0u}
	});
	definition.ControlBindings.Ditch.push_back({
		io::RigFile::BindingSource::Midi, "TriggerPad",
		{ditchCode, ditchState, ditchKind, 0u},
		{ditchCode, 1u - ditchState, ditchKind, 0u}
	});
	return definition;
}

std::shared_ptr<Trigger> MakeTriggerFromRigDefinition(const io::RigFile::Trigger& definition,
	unsigned int debounceMs = 0u)
{
	TriggerParams trigParams;
	trigParams.DebounceMs = debounceMs;
	auto trigger = Trigger::FromFile(trigParams, definition);
	EXPECT_TRUE(trigger.has_value());
	return trigger.has_value() ? trigger.value() : nullptr;
}

TEST(Trigger, DitchReleaseWithoutPressDoesNotDitch) {
	auto receiver = std::make_shared<MockedTriggerReceiver>();
	auto trigger = MakeDefaultTrigger(receiver, 0);
	RunTriggerKeyEdges(*trigger, *receiver, {
		{ ActivateChar, KeyAction::KEY_DOWN, 1, TriggerAction::TRIGGER_REC_START },
		// A release without a ditch press leaves the earlier record-start match intact.
		{ .Key = DitchChar, .State = KeyAction::KEY_UP, .ExpectedCalls = 1, .CheckPreviousMatch = true },
	});
}

TEST(Trigger, ExternalControlActionsDriveTheExistingStateMachine) {
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	auto trigger = MakeDefaultTrigger(receiver, 0);
	base::Action action;
	ASSERT_TRUE(trigger->CanEditRouting());

	auto activateDown = trigger->QueueExternalControlAction(true, true, action);
	ASSERT_TRUE(activateDown.IsEaten);
	ASSERT_FALSE(trigger->CanEditRouting());
	ASSERT_EQ(actions::ACTIONRESULT_DEFAULT, activateDown.ResultType);
	ASSERT_TRUE(receiver->Actions().empty());
	TickAndComplete(trigger);
	ASSERT_EQ(TriggerAction::TRIGGER_REC_START, receiver->Actions()[0].ActionType);
	ASSERT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
	ASSERT_TRUE(trigger->IsActivateInputDown());
	ASSERT_TRUE(trigger->QueueExternalControlAction(true, false, action).IsEaten);
	TickAndComplete(trigger);
	ASSERT_FALSE(trigger->IsActivateInputDown());

	auto ditchDown = trigger->QueueExternalControlAction(false, true, action);
	ASSERT_TRUE(ditchDown.IsEaten);
	TickAndComplete(trigger);
	ASSERT_TRUE(trigger->IsDitchDown());
	ASSERT_TRUE(trigger->IsDitchInputDown());

	auto ditchUp = trigger->QueueExternalControlAction(false, false, action);
	ASSERT_TRUE(ditchUp.IsEaten);
	ASSERT_EQ(actions::ACTIONRESULT_DEFAULT, ditchUp.ResultType);
	TickAndComplete(trigger);
	ASSERT_EQ(TriggerAction::TRIGGER_DITCH, receiver->Actions()[1].ActionType);
	ASSERT_EQ(TriggerAction::TRIGGER_DITCH_UNMUTE, receiver->Actions()[2].ActionType);
	ASSERT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
	ASSERT_FALSE(trigger->IsActivateInputDown());
	ASSERT_FALSE(trigger->IsDitchInputDown());
	ASSERT_FALSE(trigger->IsDitchDown());
	ASSERT_TRUE(trigger->CanEditRouting());
}

TEST(Trigger, CaptureEditsAndStationMovesKeepDitchHistoryInRecordingOrder)
{
	auto firstStation = std::make_shared<RoutingHistoryReceiver>("first");
	auto secondStation = std::make_shared<RoutingHistoryReceiver>("second");
	auto trigger = MakeDefaultTrigger(firstStation, 0);
	base::Action action;

	auto applyRoute = [&](std::shared_ptr<base::ActionReceiver> receiver,
		std::vector<unsigned int> channels)
	{
		std::vector<std::string> midiDevices;
		auto mixer = std::make_shared<audio::AudioMixer>(Trigger::GetOverdubMixerParams(channels));
		auto writer = Trigger::CreateBounceWriter(mixer);
		trigger->ApplyCaptureRouting(receiver, channels, midiDevices, mixer, writer);
	};
	auto press = [&](bool activate, bool down)
	{
		ASSERT_TRUE(trigger->QueueExternalControlAction(activate, down, action).IsEaten);
		TickAndComplete(trigger);
	};
	auto record = [&]()
	{
		press(true, true);
		press(true, false);
		trigger->OnTick(GetTime(), 64u, std::nullopt, std::nullopt);
		press(true, true);
		press(true, false);
	};
	auto ditch = [&]() { press(false, true); press(false, false); };

	applyRoute(firstStation, { 0u });
	record();
	applyRoute(firstStation, { 0u, 1u });
	record();
	applyRoute(secondStation, { 0u, 1u });
	record();

	ASSERT_EQ(4u, firstStation->Actions().size());
	EXPECT_EQ((std::vector<unsigned int>{ 0u }), firstStation->Actions()[0].InputChannels);
	EXPECT_EQ((std::vector<unsigned int>{ 0u, 1u }), firstStation->Actions()[2].InputChannels);
	ASSERT_EQ(2u, secondStation->Actions().size());
	EXPECT_EQ((std::vector<unsigned int>{ 0u, 1u }), secondStation->Actions()[0].InputChannels);

	ditch();
	ASSERT_EQ(4u, secondStation->Actions().size());
	EXPECT_EQ("second-1", secondStation->Actions()[2].TargetId);
	ditch();
	ASSERT_EQ(6u, firstStation->Actions().size());
	EXPECT_EQ("first-2", firstStation->Actions()[4].TargetId);
	ditch();
	ASSERT_EQ(8u, firstStation->Actions().size());
	EXPECT_EQ("first-1", firstStation->Actions()[6].TargetId);
	EXPECT_TRUE(trigger->GetTakes().empty());
}

TEST(Trigger, RejectedStartDoesNotEndAnOlderHistoryEntry)
{
	auto acceptedReceiver = std::make_shared<ConfigurableTriggerReceiver>(true);
	auto rejectedReceiver = std::make_shared<ConfigurableTriggerReceiver>(false);
	auto trigger = MakeDefaultTrigger(acceptedReceiver, 0u);
	base::Action action;
	auto press = [&](bool down)
	{
		ASSERT_TRUE(trigger->QueueExternalControlAction(true, down, action).IsEaten);
		TickAndComplete(trigger, down ? 64u : 0u);
	};
	press(true); press(false); press(true); press(false);
	ASSERT_EQ(1u, trigger->GetTakes().size());
	ASSERT_EQ(2u, acceptedReceiver->Actions().size());

	std::shared_ptr<base::ActionReceiver> route = rejectedReceiver;
	std::vector<unsigned int> channels{ 0u };
	std::vector<std::string> midiDevices;
	auto mixer = std::make_shared<audio::AudioMixer>(Trigger::GetOverdubMixerParams(channels));
	auto writer = Trigger::CreateBounceWriter(mixer);
	trigger->ApplyCaptureRouting(route, channels, midiDevices, mixer, writer);
	press(true); press(false); press(true); press(false);

	EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
	EXPECT_EQ(1u, trigger->GetTakes().size());
	EXPECT_EQ(2u, acceptedReceiver->Actions().size());
	ASSERT_EQ(2u, rejectedReceiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_REC_START, rejectedReceiver->Actions()[0].ActionType);
	EXPECT_EQ(TriggerAction::TRIGGER_REC_START, rejectedReceiver->Actions()[1].ActionType);
}

TEST(Trigger, DitchPopsOnlyRemovedOrAlreadyAbsentHistory)
{
	for (const auto disposition : { actions::DitchDisposition::Removed,
		actions::DitchDisposition::AlreadyAbsent,
		actions::DitchDisposition::Failed })
	{
		auto receiver = std::make_shared<ConfigurableTriggerReceiver>(true, disposition);
		auto trigger = MakeDefaultTrigger(receiver, 0u);
		base::Action action;
		auto press = [&](bool activate, bool down)
		{
			ASSERT_TRUE(trigger->QueueExternalControlAction(activate, down, action).IsEaten);
			TickAndComplete(trigger, down ? 64u : 0u);
		};
		press(true, true); press(true, false); press(true, true); press(true, false);
		ASSERT_EQ(1u, trigger->GetTakes().size());
		press(false, true); press(false, false);
		if (disposition == actions::DitchDisposition::Failed)
			EXPECT_EQ(1u, trigger->GetTakes().size());
		else
			EXPECT_TRUE(trigger->GetTakes().empty());
	}
}

TEST(Trigger, OrphanedRestoredHistorySettlesAndReclaimsSession)
{
    auto trigger = MakeSharedDefaultTrigger();
    trigger->RestoreTakes({ { engine::TriggerTake::SOURCE_ADC, "missing-source", "missing-target" } },
        { { nullptr, nullptr } });
    ASSERT_TRUE(trigger->HasPendingSourceLoss());
    ASSERT_EQ(1u, engine::TriggerSourceLossTestAccess::CaptureSessionCount(*trigger));
    for (unsigned int step = 0u; step < 4u; ++step) TickAndComplete(trigger);
    EXPECT_FALSE(trigger->HasPendingSourceLoss());
    EXPECT_TRUE(trigger->GetTakes().empty());
    EXPECT_EQ(0u, engine::TriggerSourceLossTestAccess::CaptureSessionCount(*trigger));
    TickAndComplete(trigger);
    EXPECT_FALSE(trigger->HasPendingSourceLoss());
    EXPECT_TRUE(trigger->GetTakes().empty());
}

TEST(Trigger, RestoredHistoryDitchesItsMostRecentTake) {
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	auto trigger = MakeSharedDefaultTrigger();
	trigger->SetReceiver(receiver);
	trigger->RestoreTakes({
		{ engine::TriggerTake::SOURCE_ADC, "source-take", "older-take", receiver },
		{ engine::TriggerTake::SOURCE_LOOPTAKE, "older-take", "latest-take", receiver }
	});

	base::Action action;
	ASSERT_TRUE(trigger->QueueExternalControlAction(false, true, action).IsEaten);
	TickAndComplete(trigger);
	ASSERT_TRUE(trigger->QueueExternalControlAction(false, false, action).IsEaten);
	TickAndComplete(trigger);

	ASSERT_EQ(2u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_DITCH, receiver->Actions()[0].ActionType);
	EXPECT_EQ("latest-take", receiver->Actions()[0].TargetId);
	EXPECT_EQ(TriggerAction::TRIGGER_DITCH_UNMUTE, receiver->Actions()[1].ActionType);
	EXPECT_EQ("older-take", receiver->Actions()[1].TargetId);
	ASSERT_EQ(1u, trigger->GetTakes().size());
	EXPECT_EQ("older-take", trigger->GetTakes()[0].TargetTakeId);
}

TEST(Trigger, RestoredHistoryDitchesOriginalStationAfterCaptureTargetChanges)
{
	auto original = std::make_shared<SequenceTriggerReceiver>();
	auto replacement = std::make_shared<SequenceTriggerReceiver>();
	auto trigger = MakeSharedDefaultTrigger();
	trigger->RestoreTakes({
		{engine::TriggerTake::SOURCE_ADC, "recorded-source", "recorded-target", original}
	});
	trigger->SetReceiver(replacement);
	base::Action action;
	ASSERT_TRUE(trigger->QueueExternalControlAction(false, true, action).IsEaten);
	TickAndComplete(trigger);
	ASSERT_TRUE(trigger->QueueExternalControlAction(false, false, action).IsEaten);
	TickAndComplete(trigger);
	ASSERT_EQ(2u, original->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_DITCH, original->Actions()[0].ActionType);
	EXPECT_EQ("recorded-target", original->Actions()[0].TargetId);
	EXPECT_EQ(TriggerAction::TRIGGER_DITCH_UNMUTE, original->Actions()[1].ActionType);
	EXPECT_EQ("recorded-source", original->Actions()[1].TargetId);
	EXPECT_TRUE(replacement->Actions().empty());
	EXPECT_TRUE(trigger->GetTakes().empty());
}

TEST(Trigger, ResetClearsPublishedDitchState) {
	auto trigger = MakeSharedDefaultTrigger();
	base::Action action;

	ASSERT_TRUE(trigger->QueueExternalControlAction(false, true, action).IsEaten);
	trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt);
	ASSERT_TRUE(trigger->IsDitchDown());

	trigger->Reset();

	ASSERT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
	ASSERT_FALSE(trigger->IsActivateInputDown());
	ASSERT_FALSE(trigger->IsDitchInputDown());
	ASSERT_FALSE(trigger->IsDitchDown());
}

TEST(Trigger, RecordsTwoLoops) {
	auto receiver = std::make_shared<MockedTriggerReceiver>();
	auto trigger = MakeDefaultTrigger(receiver, 0);
	RunTriggerKeyEdges(*trigger, *receiver, {
		{ ActivateChar, KeyAction::KEY_DOWN, 1, TriggerAction::TRIGGER_REC_START },
		{ ActivateChar, KeyAction::KEY_UP, 1 },
		{ ActivateChar, KeyAction::KEY_DOWN, 2, TriggerAction::TRIGGER_REC_END },
		{ ActivateChar, KeyAction::KEY_UP, 2 },
	});
}

TEST(Trigger, SerialBindingFromRigOnlyMatchesSerialSource) {
	auto receiver = std::make_shared<MockedTriggerReceiver>();
	engine::TriggerParams trigParams;
	auto rigTrigger = io::RigFile::Trigger();
	rigTrigger.Name = "serial";
	rigTrigger.Id = "serial-trigger";
	rigTrigger.ControlBindings.Activate.push_back({
		io::RigFile::BindingSource::Serial, "pedal-a",
		{0u, 1u}, {0u, 0u}
	});
	rigTrigger.ControlBindings.Ditch.push_back({
		io::RigFile::BindingSource::Serial, "pedal-a",
		{1u, 1u}, {1u, 0u}
	});

	auto triggerOpt = Trigger::FromFile(trigParams, rigTrigger);
	ASSERT_TRUE(triggerOpt.has_value());
	auto trigger = triggerOpt.value();
	trigger->SetReceiver(receiver);

	base::Action action;
	action.SetActionTime(GetTime());

	receiver->SetExpected(TriggerAction::TRIGGER_REC_START);
	auto keyboardRes = trigger->OnEvent(engine::TRIGGER_KEY, 0u, 1u, action);
	EXPECT_FALSE(keyboardRes.IsEaten);
	EXPECT_EQ(0, receiver->GetNumTimesCalled());

	auto wrongDeviceRes = trigger->OnEvent(engine::TRIGGER_SERIAL, 0u, 1u, action, "pedal-b");
	EXPECT_FALSE(wrongDeviceRes.IsEaten);
	EXPECT_EQ(0, receiver->GetNumTimesCalled());

	auto serialRes = trigger->OnEvent(engine::TRIGGER_SERIAL, 0u, 1u, action, "pedal-a");
	EXPECT_TRUE(serialRes.IsEaten);
	EXPECT_TRUE(receiver->GetLastMatched());
	EXPECT_EQ(1, receiver->GetNumTimesCalled());
	EXPECT_EQ(actions::ACTIONRESULT_ACTIVATE, serialRes.ResultType);
}

TEST(Trigger, IndependentReleaseEventKeepsItsConfiguredPressPair)
{
	io::RigFile::Trigger definition;
	definition.Id = "paired-key"; definition.Name = "paired-key";
	definition.ControlBindings.Activate.push_back({io::RigFile::BindingSource::Keyboard, "keyboard",
		{70u, 1u}, {71u, 0u}});
	TriggerParams params; params.DebounceMs = 0u;
	const auto created = Trigger::FromFile(params, definition);
	ASSERT_TRUE(created);
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	const auto trigger = *created; trigger->SetReceiver(receiver);
	base::Action action;
	EXPECT_TRUE(trigger->OnEvent(engine::TRIGGER_KEY, 70u, 1u, action).IsEaten);
	ASSERT_EQ(1u, receiver->Actions().size());
	EXPECT_TRUE(trigger->IsActivateInputDown());
	EXPECT_FALSE(trigger->OnEvent(engine::TRIGGER_KEY, 70u, 0u, action).IsEaten);
	EXPECT_TRUE(trigger->IsActivateInputDown());
	EXPECT_FALSE(trigger->OnEvent(engine::TRIGGER_KEY, 70u, 1u, action).IsEaten);
	EXPECT_EQ(1u, receiver->Actions().size());
	EXPECT_TRUE(trigger->OnEvent(engine::TRIGGER_KEY, 71u, 0u, action).IsEaten);
	EXPECT_FALSE(trigger->IsActivateInputDown());
	EXPECT_TRUE(trigger->OnEvent(engine::TRIGGER_KEY, 70u, 1u, action).IsEaten);
	ASSERT_EQ(2u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_REC_START, receiver->Actions()[0].ActionType);
	EXPECT_EQ(TriggerAction::TRIGGER_REC_END, receiver->Actions()[1].ActionType);
}

TEST(Trigger, NoReleaseSkipsAction) {
	auto receiver = std::make_shared<MockedTriggerReceiver>();
	auto trigger = MakeDefaultTrigger(receiver, 0);
	RunTriggerKeyEdges(*trigger, *receiver, {
		{ ActivateChar, KeyAction::KEY_DOWN, 1, TriggerAction::TRIGGER_REC_START },
		{ .Key = ActivateChar, .State = KeyAction::KEY_DOWN, .ExpectedCalls = 1, .CheckPreviousMatch = true },
	});
}

TEST(Trigger, OverDubReleasingActivateFirst) {
	auto receiver = std::make_shared<MockedTriggerReceiver>();
	auto trigger = MakeDefaultTrigger(receiver, 0);
	RunTriggerKeyEdges(*trigger, *receiver, {
		{ DitchChar, KeyAction::KEY_DOWN, 0 },
		{ ActivateChar, KeyAction::KEY_DOWN, 1, TriggerAction::TRIGGER_OVERDUB_START },
		{ ActivateChar, KeyAction::KEY_UP, 1 },
		{ DitchChar, KeyAction::KEY_UP, 1 },
		{ ActivateChar, KeyAction::KEY_DOWN, 2, TriggerAction::TRIGGER_PUNCHIN_START },
		{ ActivateChar, KeyAction::KEY_UP, 3, TriggerAction::TRIGGER_PUNCHIN_END },
		{ DitchChar, KeyAction::KEY_DOWN, 3 },
		{ ActivateChar, KeyAction::KEY_DOWN, 4, TriggerAction::TRIGGER_OVERDUB_END },
		{ ActivateChar, KeyAction::KEY_UP, 4 },
		{ DitchChar, KeyAction::KEY_UP, 4 },
	});
}

TEST(Trigger, OverDubReleasingDitchFirst) {
	auto receiver = std::make_shared<MockedTriggerReceiver>();
	auto trigger = MakeDefaultTrigger(receiver, 0);
	RunTriggerKeyEdges(*trigger, *receiver, {
		{ DitchChar, KeyAction::KEY_DOWN, 0 },
		{ ActivateChar, KeyAction::KEY_DOWN, 1, TriggerAction::TRIGGER_OVERDUB_START },
		{ DitchChar, KeyAction::KEY_UP, 1 },
		{ ActivateChar, KeyAction::KEY_UP, 1 },
		{ DitchChar, KeyAction::KEY_DOWN, 1 },
		{ ActivateChar, KeyAction::KEY_DOWN, 2, TriggerAction::TRIGGER_OVERDUB_END },
		{ DitchChar, KeyAction::KEY_UP, 2 },
		{ ActivateChar, KeyAction::KEY_UP, 2 },
	});
}

TEST(Trigger, OverDubNotReleasingActivateBeforeDub) {
	auto receiver = std::make_shared<MockedTriggerReceiver>();
	auto trigger = MakeDefaultTrigger(receiver, 0);
	RunTriggerKeyEdges(*trigger, *receiver, {
		{ DitchChar, KeyAction::KEY_DOWN, 0 },
		{ ActivateChar, KeyAction::KEY_DOWN, 1, TriggerAction::TRIGGER_OVERDUB_START },
		{ DitchChar, KeyAction::KEY_DOWN, 1 },
		{ ActivateChar, KeyAction::KEY_DOWN, 1 },
		{ ActivateChar, KeyAction::KEY_UP, 1 },
		{ ActivateChar, KeyAction::KEY_DOWN, 2, TriggerAction::TRIGGER_OVERDUB_END },
		{ DitchChar, KeyAction::KEY_UP, 2 },
	});
}


TEST(Trigger, DebounceSimpleTest) {
	auto receiver = std::make_shared<MockedTriggerReceiver>();
	constexpr auto debounceMs = 100u;
	auto trigger = MakeDefaultTrigger(receiver, debounceMs);
	RunTriggerKeyEdges(*trigger, *receiver, {
		{ ActivateChar, KeyAction::KEY_DOWN, 1, TriggerAction::TRIGGER_REC_START, 0u },
		{ ActivateChar, KeyAction::KEY_UP, 1, {}, debounceMs / 2 },
		{ ActivateChar, KeyAction::KEY_DOWN, 1, {}, debounceMs / 2 },
		{ ActivateChar, KeyAction::KEY_UP, 1, {}, debounceMs / 2 },
		{ ActivateChar, KeyAction::KEY_DOWN, 2, TriggerAction::TRIGGER_REC_END, debounceMs * 2 },
		{ ActivateChar, KeyAction::KEY_UP, 2, {}, debounceMs / 2 },
		{ ActivateChar, KeyAction::KEY_DOWN, 2, {}, debounceMs / 2 },
		{ ActivateChar, KeyAction::KEY_UP, 2, {}, debounceMs / 2 },
	});
}

TEST(Trigger, BounceWriterFollowsDelayedPunchMixerChanges) {
	auto receiver = std::make_shared<SequenceTriggerReceiver>(
		std::make_shared<TestTriggerPunchTarget>(),
		std::make_shared<TestTriggerPunchTarget>());
	auto trigger = MakeDefaultTrigger(receiver, 0);
	io::UserConfig cfg;
	cfg.Audio = { "", 48000, 256, 256, 0, 2, 2, 2 };
	cfg.Loop = { 0 };
	cfg.Trigger = { 64, 0 };
	auto action = KeyAction();
	action.SetUserConfig(cfg);
	action.KeyChar = DitchChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	trigger->OnAction(action);
	action.KeyChar = ActivateChar;
	trigger->OnAction(action);

	ASSERT_FALSE(receiver->Actions().empty());
	auto writer = receiver->Actions().front().OverdubWriter;
	ASSERT_NE(nullptr, writer);
	auto sink = std::make_shared<BounceLevelSink>();
	float samples[64]{};
	writer->WriteBlock(sink, samples, 64u, 0u);
	EXPECT_FLOAT_EQ(1.0f, sink->LastBounceLevel);

	action.KeyActionType = KeyAction::KEY_UP;
	trigger->OnAction(action);
	action.KeyActionType = KeyAction::KEY_DOWN;
	trigger->OnAction(action);
	ASSERT_GE(receiver->Actions().size(), 2u);
	EXPECT_EQ(TriggerAction::TRIGGER_PUNCHIN_START, receiver->Actions()[1].ActionType);
	EXPECT_EQ(engine::TRIGSTATE_PUNCHEDIN, trigger->GetState());
	const auto punchDelay = cfg.TriggerLoopAlignmentSamps();
	trigger->OnTick(GetTime(), punchDelay - 1u, cfg, std::nullopt);
	writer->WriteBlock(sink, samples, 64u, 0u);
	EXPECT_FLOAT_EQ(1.0f, sink->LastBounceLevel);
	trigger->OnTick(GetTime(), 1u, cfg, std::nullopt);
	for (int i = 0; i < 200; ++i)
	{
		writer->BeginCaptureBlock(64u);
		writer->WriteBlock(sink, samples, 64u, 0u);
		writer->EndCaptureBlock(64u);
	}
	EXPECT_LT(sink->LastBounceLevel, 0.1f);

	action.KeyActionType = KeyAction::KEY_UP;
	trigger->OnAction(action);
	ASSERT_GE(receiver->Actions().size(), 3u);
	EXPECT_EQ(TriggerAction::TRIGGER_PUNCHIN_END, receiver->Actions()[2].ActionType);
	trigger->OnTick(GetTime(), punchDelay, cfg, std::nullopt);
	for (int i = 0; i < 200; ++i)
	{
		writer->BeginCaptureBlock(64u);
		writer->WriteBlock(sink, samples, 64u, 0u);
		writer->EndCaptureBlock(64u);
	}
	EXPECT_GT(sink->LastBounceLevel, 0.9f);
}

static io::UserConfig DelayedPunchConfig()
{
	io::UserConfig cfg;
	cfg.Audio = { "", 48000, 256, 1000000, 0, 2, 2, 2 };
	cfg.Loop = { 0 };
	cfg.Trigger = { 64, 0 };
	return cfg;
}

static KeyAction StartOverdubChord(Trigger& trigger, const io::UserConfig& cfg)
{
	auto action = KeyAction();
	action.SetUserConfig(cfg);
	action.KeyActionType = KeyAction::KEY_DOWN;
	action.KeyChar = DitchChar;
	trigger.OnAction(action);
	action.KeyChar = ActivateChar;
	trigger.OnAction(action);
	return action;
}

TEST(Trigger, EndOverdubPreservesDelayedPunchActions) {
	auto sourceTake = std::make_shared<TestTriggerPunchTarget>();
	auto targetTake = std::make_shared<TestTriggerPunchTarget>();
	auto receiver = std::make_shared<SequenceTriggerReceiver>(sourceTake, targetTake);
	auto trigger = MakeDefaultTrigger(receiver, 0);

	const auto cfg = DelayedPunchConfig();
	// Start overdub (ditch down + activate down).
	auto action = StartOverdubChord(*trigger, cfg);

	// Punch in and out: source mute/unmute happens immediately, target-state changes are delayed.
	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_UP;
	trigger->OnAction(action);

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	trigger->OnAction(action);

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_UP;
	trigger->OnAction(action);

	// End overdub (Ditch down + Activate down simultaneously ends overdub).
	action.KeyChar = DitchChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	trigger->OnAction(action);

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	trigger->OnAction(action);

	auto actionsBeforeTick = receiver->Actions();
	ASSERT_EQ(4u, actionsBeforeTick.size());
	EXPECT_EQ(TriggerAction::TRIGGER_OVERDUB_START, actionsBeforeTick[0].ActionType);
	EXPECT_EQ(TriggerAction::TRIGGER_PUNCHIN_START, actionsBeforeTick[1].ActionType);
	EXPECT_FALSE(actionsBeforeTick[1].ApplyToTargetTake);
	EXPECT_FALSE(actionsBeforeTick[1].ApplyToSourceTake);
	EXPECT_EQ(TriggerAction::TRIGGER_PUNCHIN_END, actionsBeforeTick[2].ActionType);
	EXPECT_FALSE(actionsBeforeTick[2].ApplyToTargetTake);
	EXPECT_FALSE(actionsBeforeTick[2].ApplyToSourceTake);
	EXPECT_EQ(TriggerAction::TRIGGER_OVERDUB_END, actionsBeforeTick[3].ActionType);
	EXPECT_EQ(1u, sourceTake->MuteCount);
	EXPECT_EQ(1u, sourceTake->UnmuteCount);
	EXPECT_EQ(0u, targetTake->PunchInCount);
	EXPECT_EQ(0u, targetTake->PunchOutCount);

	// Even a removal unrelated to this session must recheck its pending punch target.
	std::vector<const base::TriggerPunchTarget*> punchTargets;
	EXPECT_TRUE(trigger->PrepareCaptureRemovalCheck({}, &punchTargets).empty());
	EXPECT_EQ(punchTargets, std::vector<const base::TriggerPunchTarget*>{targetTake.get()});

	// Flush delayed audio work; it remains valid after the job-side overdub end.
	trigger->OnTick(GetTime(), cfg.TriggerLoopAlignmentSamps(), cfg, std::nullopt);
	trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt);

	auto actionsAfterTick = receiver->Actions();
	ASSERT_EQ(4u, actionsAfterTick.size());
	EXPECT_EQ(1u, targetTake->PunchInCount);
	EXPECT_EQ(1u, targetTake->PunchOutCount);
}

TEST(Trigger, MixedAudioMidiPunchDelaysAudioTargetButNotMidiTarget) {
	auto sourceTake = std::make_shared<TestTriggerPunchTarget>();
	auto targetTake = std::make_shared<TestTriggerPunchTarget>();
	auto receiver = std::make_shared<SequenceTriggerReceiver>(sourceTake, targetTake);
	auto trigger = MakeDefaultTrigger(receiver, 0);
	trigger->AddInputChannel(0u);
	trigger->AddMidiInputDevice("Keys");

	const auto cfg = DelayedPunchConfig();
	auto action = StartOverdubChord(*trigger, cfg);

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_UP;
	trigger->OnAction(action);

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_DOWN;
	trigger->OnAction(action);

	action.KeyChar = ActivateChar;
	action.KeyActionType = KeyAction::KEY_UP;
	trigger->OnAction(action);

	auto actionsBeforeTick = receiver->Actions();
	ASSERT_EQ(3u, actionsBeforeTick.size());
	EXPECT_EQ(TriggerAction::TRIGGER_OVERDUB_START, actionsBeforeTick[0].ActionType);
	EXPECT_EQ(TriggerAction::TRIGGER_PUNCHIN_START, actionsBeforeTick[1].ActionType);
	EXPECT_TRUE(actionsBeforeTick[1].ApplyToTargetTake);
	EXPECT_FALSE(actionsBeforeTick[1].ApplyToSourceTake);
	EXPECT_FALSE(actionsBeforeTick[1].ApplyToTargetAudio);
	EXPECT_TRUE(actionsBeforeTick[1].ApplyToTargetMidi);
	EXPECT_EQ(TriggerAction::TRIGGER_PUNCHIN_END, actionsBeforeTick[2].ActionType);
	EXPECT_TRUE(actionsBeforeTick[2].ApplyToTargetTake);
	EXPECT_FALSE(actionsBeforeTick[2].ApplyToSourceTake);
	EXPECT_FALSE(actionsBeforeTick[2].ApplyToTargetAudio);
	EXPECT_TRUE(actionsBeforeTick[2].ApplyToTargetMidi);
	EXPECT_EQ(1u, sourceTake->MuteCount);
	EXPECT_EQ(1u, sourceTake->UnmuteCount);
	EXPECT_EQ(0u, targetTake->PunchInCount);
	EXPECT_EQ(0u, targetTake->PunchOutCount);

	trigger->OnTick(GetTime(), cfg.TriggerLoopAlignmentSamps(), cfg, std::nullopt);
	trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt);

	auto actionsAfterTick = receiver->Actions();
	ASSERT_EQ(3u, actionsAfterTick.size());
	EXPECT_EQ(1u, targetTake->PunchInCount);
	EXPECT_EQ(1u, targetTake->PunchOutCount);
}

TEST(Trigger, MidiBindingsDriveRecordAndDitchActions) {
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	auto trigStruct = MakeMidiRigTrigger("TrigMidi");

	TriggerParams trigParams;
	trigParams.DebounceMs = 0u;
	auto trigger = Trigger::FromFile(trigParams, trigStruct);
	ASSERT_TRUE(trigger.has_value());
	trigger.value()->SetReceiver(receiver);

	SendMidiEvent(trigger.value(), midi::MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), GetTime());
	ASSERT_EQ(1u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_REC_START, receiver->Actions()[0].ActionType);

	SendMidiEvent(trigger.value(), midi::MidiEvent::MakeNoteOff(0u, 0u, 60u), GetTime());
	ASSERT_EQ(1u, receiver->Actions().size());

	midi::MidiEvent ccDown{ 0u, 0xB0u, 64u, 127u, 0u };
	midi::MidiEvent ccUp{ 0u, 0xB0u, 64u, 0u, 0u };
	SendMidiEvent(trigger.value(), ccDown, GetTime());
	ASSERT_EQ(1u, receiver->Actions().size());

	SendMidiEvent(trigger.value(), ccUp, GetTime());
	ASSERT_EQ(3u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_DITCH, receiver->Actions()[1].ActionType);
	EXPECT_EQ(TriggerAction::TRIGGER_DITCH_UNMUTE, receiver->Actions()[2].ActionType);
}

TEST(Trigger, QueuedMidiDebounceUsesDriverEventTimeInsteadOfPumpActionTime)
{
	auto trigger = MakeTriggerFromRigDefinition(MakeMidiRigTrigger("TimedMidi"), 20u);
	ASSERT_NE(nullptr, trigger);
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	trigger->SetReceiver(receiver);

	const auto start = GetTime();
	const auto eventMicros = std::chrono::duration_cast<std::chrono::microseconds>(
		start.time_since_epoch()).count();
	base::Action action;
	action.SetActionTime(start);
	ASSERT_TRUE(trigger->QueueMidiInputEvent(engine::TRIGGER_INPUT_JOB, 0u,
		midi::MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), action, eventMicros, "TriggerPad").IsEaten);
	trigger->OnTick(OffsetTime(start, 1u), 0u, std::nullopt, std::nullopt);
	EXPECT_TRUE(trigger->IsActivateInputDown());
	CompleteQueuedStructuralAction(trigger);
	ASSERT_EQ(1u, receiver->Actions().size());

	// Pump delay exceeds debounce, but the driver's note-off is only 5 ms later.
	action.SetActionTime(OffsetTime(start, 100u));
	ASSERT_TRUE(trigger->QueueMidiInputEvent(engine::TRIGGER_INPUT_JOB, 0u,
		midi::MidiEvent::MakeNoteOff(0u, 0u, 60u), action, eventMicros + 5000, "TriggerPad").IsEaten);
	trigger->OnTick(OffsetTime(start, 6u), 0u, std::nullopt, std::nullopt);

	// A second press still falls within 20 ms of the driver-timed release.
	action.SetActionTime(OffsetTime(start, 200u));
	ASSERT_TRUE(trigger->QueueMidiInputEvent(engine::TRIGGER_INPUT_JOB, 0u,
		midi::MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), action, eventMicros + 10000, "TriggerPad").IsEaten);
	trigger->OnTick(OffsetTime(start, 11u), 0u, std::nullopt, std::nullopt);
	trigger->ProcessStructuralActionsOnJob(std::nullopt, std::nullopt);
	EXPECT_EQ(1u, receiver->Actions().size());
}

TEST(Trigger, QueuedMidiPressSampleReachesRecordStartAndEnd)
{
	auto trigger = MakeTriggerFromRigDefinition(MakeMidiRigTrigger("TimedMidi"), 0u);
	ASSERT_NE(nullptr, trigger);
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	trigger->SetReceiver(receiver);
	base::Action action;
	const auto eventMicros = std::chrono::duration_cast<std::chrono::microseconds>(
		GetTime().time_since_epoch()).count();
	ASSERT_TRUE(trigger->QueueMidiInputEvent(engine::TRIGGER_INPUT_JOB, 0u,
		midi::MidiEvent::MakeNoteOn(1000u, 0u, 60u, 100u), action, eventMicros, "TriggerPad").IsEaten);
	TickAndComplete(trigger);
	ASSERT_EQ(1u, receiver->Actions().size());
	EXPECT_EQ(1000u, receiver->Actions()[0].MidiSample);

	ASSERT_TRUE(trigger->QueueMidiInputEvent(engine::TRIGGER_INPUT_JOB, 0u,
		midi::MidiEvent::MakeNoteOff(1100u, 0u, 60u), action, eventMicros + 1000, "TriggerPad").IsEaten);
	TickAndComplete(trigger);
	ASSERT_TRUE(trigger->QueueMidiInputEvent(engine::TRIGGER_INPUT_JOB, 0u,
		midi::MidiEvent::MakeNoteOn(4000u, 0u, 60u, 100u), action, eventMicros + 2000, "TriggerPad").IsEaten);
	TickAndComplete(trigger);
	ASSERT_EQ(2u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_REC_END, receiver->Actions()[1].ActionType);
	EXPECT_EQ(4000u, receiver->Actions()[1].MidiSample);
}

TEST(Trigger, NoteOffMidiActivateBindingStartsAndEndsRecordingOnRelease) {
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	auto trigStruct = MakeMidiRigTrigger("TrigMidi", 0u);

	TriggerParams trigParams;
	trigParams.DebounceMs = 0u;
	auto trigger = Trigger::FromFile(trigParams, trigStruct);
	ASSERT_TRUE(trigger.has_value());
	trigger.value()->SetReceiver(receiver);

	SendMidiEvent(trigger.value(), midi::MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), GetTime());
	EXPECT_TRUE(receiver->Actions().empty());

	SendMidiEvent(trigger.value(), midi::MidiEvent::MakeNoteOff(0u, 0u, 60u), GetTime());
	ASSERT_EQ(1u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_REC_START, receiver->Actions()[0].ActionType);

	SendMidiEvent(trigger.value(), midi::MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), GetTime());
	ASSERT_EQ(1u, receiver->Actions().size());

	SendMidiEvent(trigger.value(), midi::MidiEvent::MakeNoteOff(0u, 0u, 60u), GetTime());
	ASSERT_EQ(2u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_REC_END, receiver->Actions()[1].ActionType);
}

TEST(Trigger, NoteOffMidiDitchBindingCompletesOnNextNoteOn) {
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	auto trigStruct = MakeMidiRigTrigger("TrigMidi", 1u, io::RigFile::NOTE, 61u, 0u);

	TriggerParams trigParams;
	trigParams.DebounceMs = 0u;
	auto trigger = Trigger::FromFile(trigParams, trigStruct);
	ASSERT_TRUE(trigger.has_value());
	trigger.value()->SetReceiver(receiver);

	SendMidiEvent(trigger.value(), midi::MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), GetTime());
	ASSERT_EQ(1u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_REC_START, receiver->Actions()[0].ActionType);

	SendMidiEvent(trigger.value(), midi::MidiEvent::MakeNoteOn(0u, 0u, 61u, 100u), GetTime());
	ASSERT_EQ(1u, receiver->Actions().size());

	SendMidiEvent(trigger.value(), midi::MidiEvent::MakeNoteOff(0u, 0u, 61u), GetTime());
	ASSERT_EQ(1u, receiver->Actions().size());

	SendMidiEvent(trigger.value(), midi::MidiEvent::MakeNoteOn(0u, 0u, 61u, 100u), GetTime());
	ASSERT_EQ(3u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_DITCH, receiver->Actions()[1].ActionType);
	EXPECT_EQ(TriggerAction::TRIGGER_DITCH_UNMUTE, receiver->Actions()[2].ActionType);
}


TEST(Trigger, GroupShortcutWithoutPublishedRigDoesNotUseStationTriggerFallback) {
	SceneParams sceneParams{ base::DrawableParams(),
		base::MoveableParams(),
		base::SizeableParams() };
	io::UserConfig userConfig = {};
	TestScene scene(sceneParams, userConfig);

	auto firstStation = MakeTestStation("station-a");
	scene.AddStationForTest(firstStation);

	auto secondStation = MakeTestStation("station-b");
	scene.AddStationForTest(secondStation);

	KeyAction action;
	action.KeyActionType = KeyAction::KEY_DOWN;
	action.KeyChar = 112u; // F1
	action.SetActionTime(GetTime());

	auto res = scene.OnAction(action);

	// Function-key shortcuts have group priority even without a published trigger rig.
	EXPECT_TRUE(res.IsEaten);
	EXPECT_EQ(0u, firstStation->NumTakes());
	EXPECT_EQ(0u, secondStation->NumTakes());
}

TEST(Trigger, FullUiQueueKeepsDroppedActivateReleaseWhenDitchStateArrivesLater)
{
	auto trigger = MakeSharedDefaultTrigger();
	base::Action action;
	const auto start = GetTime();
	for (std::size_t index = 0u; index < 63u; ++index)
	{
		action.SetActionTime(OffsetTime(start, static_cast<unsigned int>(index)));
		ASSERT_TRUE(trigger->QueueExternalControlAction(true, (index % 2u) == 0u, action).IsEaten);
	}
	action.SetActionTime(OffsetTime(start, 64u));
	EXPECT_TRUE(trigger->QueueExternalControlAction(true, false, action).IsEaten);
	action.SetActionTime(OffsetTime(start, 65u));
	EXPECT_TRUE(trigger->QueueExternalControlAction(false, true, action).IsEaten);
	action.SetActionTime(OffsetTime(start, 66u));
	EXPECT_TRUE(trigger->QueueExternalControlAction(false, false, action).IsEaten);
	EXPECT_EQ(3u, trigger->UiInputDropCount());
	trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt);
	EXPECT_FALSE(trigger->IsActivateInputDown());
	EXPECT_FALSE(trigger->IsDitchInputDown());
}

TEST(Trigger, FullUiQueueKeepsLatestStateForEachActivateBinding)
{
	auto first = engine::DualBinding(
		engine::TriggerBinding(engine::TRIGGER_KEY, 70u, 1u),
		engine::TriggerBinding(engine::TRIGGER_KEY, 70u, 0u));
	auto second = engine::DualBinding(
		engine::TriggerBinding(engine::TRIGGER_KEY, 71u, 1u),
		engine::TriggerBinding(engine::TRIGGER_KEY, 71u, 0u));
	TriggerParams params;
	params.Activate = { first, second };
	auto trigger = std::make_shared<Trigger>(params);
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	trigger->SetReceiver(receiver);

	base::Action action;
	const auto start = GetTime();
	for (std::size_t index = 0u; index < 62u; ++index)
	{
		action.SetActionTime(OffsetTime(start, static_cast<unsigned int>(index)));
		ASSERT_TRUE(trigger->QueueExternalControlAction(true, false, action, 1u).IsEaten);
	}
	action.SetActionTime(OffsetTime(start, 62u));
	ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_UI, 2u,
		engine::TRIGGER_KEY, 70u, 1u, action).IsEaten);
	action.SetActionTime(OffsetTime(start, 63u));
	ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_UI, 2u,
		engine::TRIGGER_KEY, 70u, 0u, action).IsEaten);
	action.SetActionTime(OffsetTime(start, 64u));
	ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_UI, 2u,
		engine::TRIGGER_KEY, 71u, 1u, action).IsEaten);
	ASSERT_EQ(2u, trigger->UiInputDropCount());

	trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt, 2u);
	CompleteQueuedStructuralAction(trigger, std::nullopt, 2u);
	CompleteQueuedStructuralAction(trigger, std::nullopt, 2u);
	ASSERT_EQ(2u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_REC_START, receiver->Actions()[0].ActionType);
	EXPECT_EQ(TriggerAction::TRIGGER_REC_END, receiver->Actions()[1].ActionType);
}

TEST(Trigger, RejectsBindingsBeyondFixedIngressCapacity)
{
	TriggerParams oversized;
	oversized.Activate.resize(Trigger::MaxBindingCount + 1u);
	oversized.Ditch.resize(Trigger::MaxBindingCount + 1u);
	EXPECT_THROW({ Trigger trigger(oversized); }, std::invalid_argument);

	io::RigFile::Trigger fileTrigger;
	fileTrigger.Name = "oversized";
	EXPECT_FALSE(Trigger::FromFile(oversized, fileTrigger).has_value());
}

TEST(Trigger, AddBindingReportsFixedIngressCapacity)
{
	TriggerParams params;
	params.Activate.resize(Trigger::MaxBindingCount);
	params.Ditch.resize(Trigger::MaxBindingCount);
	Trigger trigger(params);
	EXPECT_FALSE(trigger.AddBinding(engine::DualBinding(), engine::DualBinding()));
}

TEST(Trigger, TriggerFromFileRejectsInvalidMidiBindingSpecsFromNonJsonCallers) {
	auto trigStruct = MakeMidiRigTrigger("TrigMidi");
	trigStruct.ControlBindings.Activate.front().Press.Code = 128u;

	TriggerParams trigParams;
	trigParams.DebounceMs = 0u;
	auto trigger = Trigger::FromFile(trigParams, trigStruct);

	EXPECT_FALSE(trigger.has_value());
}

class StereoCaptureSampleSink : public base::MultiAudioSink
{
public:
	void OnBlockWriteChannel(unsigned int channel, const base::AudioWriteRequest& request, int) override
	{
		if (channel < 2u && request.numSamps)
			Samples[channel] = request.fadeNew * request.samples[0] + request.fadeCurrent * Samples[channel];
	}
	std::array<float, 2> Samples{ 0.0f, 0.0f };
};

TEST(Trigger, PreparedStereoEnvelopeAdvancesOncePerCaptureBlock)
{
	auto mixer = std::make_shared<audio::AudioMixer>(Trigger::GetOverdubMixerParams({ 0u, 1u }));
	mixer->SetUnmutedLevel(1.0);
	auto writer = Trigger::CreateBounceWriter(mixer);
	auto sink = std::make_shared<StereoCaptureSampleSink>();
	std::array<float, 64> samples;
	samples.fill(1.0f);
	mixer->SetUnmutedLevel(0.0);
	for (unsigned int block = 0u; block < 200u; ++block)
	{
		const auto before = mixer->Level();
		sink->Samples.fill(0.0f);
		writer->BeginCaptureBlock(64u);
		writer->WriteBlock(sink, samples.data(), 64u, 0u);
		writer->WriteBlock(sink, samples.data(), 64u, 1u);
		EXPECT_DOUBLE_EQ(before, mixer->Level());
		EXPECT_FLOAT_EQ(sink->Samples[0], sink->Samples[1]);
		EXPECT_FLOAT_EQ(static_cast<float>(before), sink->Samples[0]);
		writer->EndCaptureBlock(64u);
	}
	EXPECT_LT(mixer->Level(), 0.1);
}

TEST(Trigger, NewOverdubUsesIndependentWriterWhileOldDelayedPunchDrains)
{
	auto source = std::make_shared<TestTriggerPunchTarget>();
	auto target = std::make_shared<TestTriggerPunchTarget>();
	auto receiver = std::make_shared<SequenceTriggerReceiver>(source, target);
	auto trigger = MakeDefaultTrigger(receiver, 0u);
	io::UserConfig cfg;
	cfg.Audio = { "", 48000, 256, 256, 0, 2, 2, 2 };
	cfg.Loop = { 0 };
	cfg.Trigger = { 64, 0 };
	base::Action action;
	auto press = [&](bool activate, bool down)
	{
		ASSERT_TRUE(trigger->QueueExternalControlAction(activate, down, action).IsEaten);
		TickAndComplete(trigger, 0u, cfg);
	};
	press(false, true);
	press(true, true);
	press(true, false);
	press(true, true);
	ASSERT_EQ(engine::TRIGSTATE_PUNCHEDIN, trigger->GetState());
	press(true, false);
	press(false, true);
	press(true, true);
	press(true, false);
	ASSERT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
	auto oldWriter = receiver->Actions().front().OverdubWriter;
	ASSERT_NE(nullptr, oldWriter);
	press(false, true);
	press(true, true);
	ASSERT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
	std::shared_ptr<base::BounceWriter> newWriter;
	for (const auto& request : receiver->Actions())
		if (request.ActionType == TriggerAction::TRIGGER_OVERDUB_START) newWriter = request.OverdubWriter;
	ASSERT_NE(nullptr, newWriter);
	EXPECT_NE(oldWriter, newWriter);
	trigger->OnTick(GetTime(), cfg.TriggerLoopAlignmentSamps(), cfg, std::nullopt);
	EXPECT_EQ(1u, target->PunchInCount);
	EXPECT_EQ(1u, target->PunchOutCount);
	EXPECT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
	press(true, false);
	press(true, true);
	trigger->OnTick(GetTime(), cfg.TriggerLoopAlignmentSamps(), cfg, std::nullopt);
	auto oldSink = std::make_shared<StereoCaptureSampleSink>();
	auto newSink = std::make_shared<StereoCaptureSampleSink>();
	std::array<float, 64> samples;
	samples.fill(1.0f);
	for (unsigned int block = 0u; block < 200u; ++block)
	{
		oldSink->Samples.fill(0.0f);
		newSink->Samples.fill(0.0f);
		oldWriter->BeginCaptureBlock(64u);
		newWriter->BeginCaptureBlock(64u);
		for (unsigned int channel = 0u; channel < 2u; ++channel)
		{
			oldWriter->WriteBlock(oldSink, samples.data(), 64u, channel);
			newWriter->WriteBlock(newSink, samples.data(), 64u, channel);
		}
		oldWriter->EndCaptureBlock(64u);
		newWriter->EndCaptureBlock(64u);
		EXPECT_FLOAT_EQ(oldSink->Samples[0], oldSink->Samples[1]);
		EXPECT_FLOAT_EQ(newSink->Samples[0], newSink->Samples[1]);
		EXPECT_FLOAT_EQ(1.0f, oldSink->Samples[0]);
	}
	EXPECT_LT(newSink->Samples[0], 0.1f);

}

TEST(Trigger, RemovedAndRejectedSessionsDoNotExhaustPreparedCapacity)
{
	for (const auto accepts : { false, true })
	{
		auto receiver = std::make_shared<ConfigurableTriggerReceiver>(accepts);
		auto trigger = MakeDefaultTrigger(receiver, 0u);
		base::Action action;
		auto press = [&](bool activate, bool down)
		{
			ASSERT_TRUE(trigger->QueueExternalControlAction(activate, down, action).IsEaten);
			TickAndComplete(trigger);
		};
		for (unsigned int session = 0u; session < 130u; ++session)
		{
			press(true, true);
			EXPECT_EQ(accepts ? engine::TRIGSTATE_RECORDING : engine::TRIGSTATE_DEFAULT, trigger->GetState());
			press(true, false);
			if (accepts) { press(false, true); press(false, false); }
			EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
		}
		EXPECT_TRUE(trigger->GetTakes().empty());
	}
}

TEST(Trigger, TwoAudioOrMixedTailsFinishIndependentlyWhileNewestCaptureStaysLive)
{
	for (const bool mixed : { false, true })
	{
		SCOPED_TRACE(mixed ? "mixed" : "audio");
		StationParams stationParams;
		stationParams.Name = "independent-tails";
		stationParams.Size = { 100u, 100u };
		audio::MergeMixBehaviourParams merge;
		auto station = std::make_shared<Station>(stationParams, Station::GetMixerParams(stationParams.Size, merge));
		station->SetAllowedMidiChannels({ 1u });
		TriggerParams params;
		params.InputChannels = { 0u, 1u };
		if (mixed) params.MidiInputDevices = { "Keys" };
		auto trigger = std::make_shared<Trigger>(params);
		trigger->SetReceiver(station);
		io::UserConfig cfg{};
		cfg.Loop = { 0u };
		base::Action action;
		std::uint32_t boundary = 0u;
		auto press = [&](bool down)
		{
			ASSERT_TRUE(trigger->QueueExternalControlAction(true, down, action).IsEaten);
			station->BeginCaptureAudioBoundary(boundary, boundary, boundary);
			trigger->OnTick(GetTime(), 0u, cfg, std::nullopt, 0u, boundary);
			CompleteQueuedStructuralAction(trigger, cfg);
			station->CommitChanges();
		};
		for (unsigned int recording = 0u; recording < 2u; ++recording)
		{
			press(true); press(false);
			trigger->OnTick(GetTime(), 64u, cfg, std::nullopt);
			boundary += 64u;
			press(true); press(false);
		}
		press(true); press(false);
		const auto takes = station->GetLoopTakes();
		ASSERT_EQ(3u, takes.size());
		EXPECT_EQ(LoopTake::STATE_PLAYINGRECORDING, takes[0]->TakeState());
		EXPECT_EQ(LoopTake::STATE_PLAYINGRECORDING, takes[1]->TakeState());
		EXPECT_EQ(LoopTake::STATE_RECORDING, takes[2]->TakeState());
		for (unsigned int tail = 0u; tail < 2u; ++tail)
		{
			std::array<float, 256u> silence{};
			base::AudioWriteRequest request;
			request.samples = silence.data();
			request.numSamps = static_cast<unsigned int>(silence.size());
			request.stride = 1u;
			request.source = base::Audible::AUDIOSOURCE_ADC;
			const auto sourceAge = takes[tail]->CaptureTiming().SourceAgeSamps;
			ASSERT_LT(sourceAge, constants::MaxLoopBufferSize);
			// The frozen source age includes the unused 200ms history reserve;
			// the legacy fade-only duration is not a source-coverage deadline.
			for (std::uint32_t elapsed = 0u; elapsed < sourceAge + 256u; elapsed += 256u)
			{
				takes[tail]->BeginCaptureAudioBoundary(boundary + elapsed, boundary + elapsed, boundary + elapsed);
				for (unsigned int channel = 0u; channel < 2u; ++channel)
					takes[tail]->OnBlockWriteChannel(channel, request, 0);
				takes[tail]->EndMultiWrite(256u, true, base::Audible::AUDIOSOURCE_ADC);
			}
			if (mixed) station->CompleteMidiIngressPump(boundary + sourceAge + 256u);
			bool completed = false;
			for (const auto& job : takes[tail]->CommitChanges())
				if (job.JobActionType == actions::JobAction::JOB_ENDRECORDING)
				{
					EXPECT_TRUE(takes[tail]->OnAction(job).IsEaten);
					completed = true;
				}
			EXPECT_TRUE(completed);
			EXPECT_EQ(LoopTake::STATE_PLAYING, takes[tail]->TakeState());
			EXPECT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
			EXPECT_EQ(LoopTake::STATE_RECORDING, takes[2]->TakeState());
		}
	}
}

TEST(Trigger, PunchAdmissionReservesDelayedAndStructuralReleaseCapacity)
{
	auto source = std::make_shared<TestTriggerPunchTarget>();
	auto target = std::make_shared<TestTriggerPunchTarget>();
	auto receiver = std::make_shared<SequenceTriggerReceiver>(source, target);
	auto trigger = MakeDefaultTrigger(receiver, 0u);
	io::UserConfig cfg;
	cfg.Audio = { "", 48000, 256, 256, 0, 2, 2, 2 };
	cfg.Trigger = { 1000000u, 0u };
	base::Action action;
	trigger->QueueExternalControlAction(false, true, action);
	TickAndComplete(trigger, 0u, cfg);
	trigger->QueueExternalControlAction(true, true, action);
	TickAndComplete(trigger, 0u, cfg);
	trigger->QueueExternalControlAction(true, false, action);
	trigger->OnTick(GetTime(), 0u, cfg, std::nullopt);
	unsigned int admitted = 0u;
	for (unsigned int attempt = 0u; attempt < 40u; ++attempt)
	{
		trigger->QueueExternalControlAction(true, true, action);
		trigger->OnTick(GetTime(), 0u, cfg, std::nullopt);
		if (trigger->GetState() == engine::TRIGSTATE_PUNCHEDIN) ++admitted;
		trigger->QueueExternalControlAction(true, false, action);
		trigger->OnTick(GetTime(), 0u, cfg, std::nullopt);
		EXPECT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
	}
	EXPECT_GT(admitted, 0u);
	EXPECT_LT(admitted, 40u);
	trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt);
	trigger->OnTick(GetTime(), cfg.TriggerLoopAlignmentSamps(), cfg, std::nullopt);
	EXPECT_EQ(admitted, target->PunchInCount);
	EXPECT_EQ(admitted, target->PunchOutCount);
	EXPECT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
}

TEST(Trigger, RejectedDitchReleasesRollbackCapacityAfterRestoredCommandsDrain)
{
	auto receiver = std::make_shared<ConfigurableTriggerReceiver>(true, actions::DitchDisposition::Failed);
	auto trigger = MakeDefaultTrigger(receiver, 0u);
	io::UserConfig cfg;
	cfg.Audio = { "", 48000, 256, 256, 0, 2, 2, 2 };
	cfg.Trigger = { 1000000u, 0u };
	base::Action action;
	auto press = [&](bool activate, bool down)
	{
		ASSERT_TRUE(trigger->QueueExternalControlAction(activate, down, action).IsEaten);
		TickAndComplete(trigger, 0u, cfg);
	};
	press(false, true);
	press(true, true);
	press(true, false);
	for (unsigned int pair = 0u; pair < 32u; ++pair)
	{
		press(true, true);
		ASSERT_EQ(engine::TRIGSTATE_PUNCHEDIN, trigger->GetState());
		press(true, false);
	}
	// This receiver rejects ditch; all delayed commands must be restored.
	press(false, true);
	press(false, false);
	ASSERT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
	trigger->OnTick(GetTime(), cfg.TriggerLoopAlignmentSamps(),
		cfg, std::nullopt);
	press(true, true);
	EXPECT_EQ(engine::TRIGSTATE_PUNCHEDIN, trigger->GetState());
	press(true, false);
	EXPECT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
}

TEST(Trigger, ContextualKeyboardCompletesOnlyAdmittedOrdinaryAndInverseReleases)
{
    for (const bool inverse : { false, true })
    for (const bool modalStillOpen : { false, true })
    {
        auto receiver = std::make_shared<SequenceTriggerReceiver>();
        engine::DualBinding binding;
        binding.SetDown(engine::TriggerBinding(engine::TRIGGER_KEY, ActivateChar, inverse ? 0u : 1u), true);
        TriggerParams params;
        params.Activate = { binding };
        auto trigger = std::make_shared<Trigger>(params);
        trigger->SetReceiver(receiver);
        engine::RigSnapshot rig;
        rig.Revision = 1u;
        engine::RigSnapshotTrigger runtime;
        runtime.Id = "stable-trigger";
        runtime.Instance = trigger;
        rig.Triggers = { runtime };
        rig.InputDispatch.KeyboardTriggers = { trigger };
        engine::ContextualKeyboardInput keyboard;
        engine::RigTriggerInputGate gate;
        ASSERT_TRUE(gate.Open(rig.Revision));
        KeyAction key;
        key.SetActionTime(GetTime());
        key.KeyChar = ActivateChar;
        key.KeyActionType = inverse ? KeyAction::KEY_UP : KeyAction::KEY_DOWN;
        std::optional<engine::KeyboardTriggerReceipt> receipt;
        ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_UI, rig.Revision,
            engine::TRIGGER_KEY, ActivateChar, inverse ? 0u : 1u, key, {},
            std::nullopt, std::nullopt, &receipt).IsEaten);
        ASSERT_TRUE(receipt);
        keyboard.Record(rig, runtime, *receipt);
        keyboard.Record(rig, runtime, *receipt); // Repeat admission occupies one slot.
        EXPECT_EQ(1u, keyboard.Outstanding());
        TickAndComplete(trigger, 0u, std::nullopt, rig.Revision);
        ASSERT_TRUE(trigger->IsActivateInputDown());
        ASSERT_TRUE(gate.RequestCloseFromUi(rig.Revision));
        key.KeyActionType = inverse ? KeyAction::KEY_DOWN : KeyAction::KEY_UP;
        keyboard.Observe(key, modalStillOpen, gate.TryAcceptUi(rig.Revision));
        EXPECT_FALSE(gate.TryAcceptUi(rig.Revision));
        EXPECT_EQ(1u, keyboard.Outstanding());
        TickAndComplete(trigger, 0u, std::nullopt, rig.Revision);
        EXPECT_TRUE(trigger->IsActivateInputDown());
        // A name-only accepted revision preserves stable instance and binding identity.
        trigger->SetName("renamed");
        rig.Revision = 2u;
        ASSERT_TRUE(gate.Open(rig.Revision));
        ASSERT_TRUE(gate.TryAcceptUi(rig.Revision));
        keyboard.Flush(rig, key);
        EXPECT_EQ(0u, keyboard.Outstanding());
        TickAndComplete(trigger, 0u, std::nullopt, rig.Revision);
        EXPECT_FALSE(trigger->IsActivateInputDown());
        keyboard.Flush(rig, key);
        TickAndComplete(trigger, 0u, std::nullopt, rig.Revision);
        EXPECT_FALSE(trigger->IsActivateInputDown());
        // Swallowed modal presses cannot produce a newly configured inverse attack on close.
        key.KeyActionType = KeyAction::KEY_DOWN;
        keyboard.Observe(key, true);
        key.KeyActionType = KeyAction::KEY_UP;
        EXPECT_TRUE(keyboard.Observe(key, false));
        EXPECT_FALSE(keyboard.Observe(key, false));
        auto wrongSignature = *receipt;
        wrongSignature.Down.Value += 1u;
        EXPECT_FALSE(trigger->QueueAdmittedKeyboardRelease(wrongSignature, rig.Revision, key));
        key.KeyActionType = inverse ? KeyAction::KEY_UP : KeyAction::KEY_DOWN;
        ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_UI, rig.Revision,
            engine::TRIGGER_KEY, ActivateChar, inverse ? 0u : 1u, key, {},
            std::nullopt, std::nullopt, &receipt).IsEaten);
        ASSERT_TRUE(receipt);
        keyboard.Record(rig, runtime, *receipt);
        TickAndComplete(trigger, 0u, std::nullopt, rig.Revision);
        ASSERT_TRUE(trigger->IsActivateInputDown());
        if (!inverse)
        {
            // An admitted press repeats inside a modal; its release arrives after close.
            keyboard.Observe(key, true);
            key.KeyActionType = KeyAction::KEY_UP;
            EXPECT_TRUE(keyboard.Observe(key, false, true));
            keyboard.Flush(rig, key);
            TickAndComplete(trigger, 0u, std::nullopt, rig.Revision);
            EXPECT_FALSE(trigger->IsActivateInputDown());
            key.KeyActionType = KeyAction::KEY_DOWN;
            ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_UI, rig.Revision,
                engine::TRIGGER_KEY, ActivateChar, 1u, key, {}, std::nullopt, std::nullopt, &receipt).IsEaten);
            keyboard.Record(rig, runtime, *receipt);
            TickAndComplete(trigger, 0u, std::nullopt, rig.Revision);
            ASSERT_TRUE(gate.RequestCloseFromUi(rig.Revision));
            key.KeyActionType = KeyAction::KEY_UP;
            keyboard.Observe(key, false, false);
            ASSERT_TRUE(gate.Open(rig.Revision));
            // Reopened input admits another press before the next UI frame.
            key.KeyActionType = KeyAction::KEY_DOWN;
            keyboard.Flush(rig, key); // The Scene prologue drains old pending UP first.
            keyboard.Observe(key, false, true);
            ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_UI, rig.Revision,
                engine::TRIGGER_KEY, ActivateChar, 1u, key, {}, std::nullopt, std::nullopt, &receipt).IsEaten);
            keyboard.Record(rig, runtime, *receipt);
            keyboard.Flush(rig, key); // A frame cannot release the newly admitted press.
            TickAndComplete(trigger, 0u, std::nullopt, rig.Revision);
            EXPECT_TRUE(trigger->IsActivateInputDown());
            EXPECT_EQ(1u, keyboard.Outstanding());
        }
        keyboard.FocusLost();
        keyboard.Flush(rig, key);
        TickAndComplete(trigger, 0u, std::nullopt, rig.Revision);
        EXPECT_FALSE(trigger->IsActivateInputDown());
        EXPECT_EQ(0u, keyboard.Outstanding());
    }
}

TEST(Trigger, FutureRigReleaseWaitsForAudioRevisionInBothIngressDomains)
{
    for (const auto domain : { engine::TRIGGER_INPUT_UI, engine::TRIGGER_INPUT_JOB })
    {
        auto receiver = std::make_shared<SequenceTriggerReceiver>();
        auto trigger = MakeDefaultTrigger(receiver, 0u);
        base::Action action;
        ASSERT_TRUE(trigger->QueueInputEvent(domain, 1u, engine::TRIGGER_KEY,
            ActivateChar, 1u, action).IsEaten);
        TickAndComplete(trigger, 0u, std::nullopt, 1u);
        ASSERT_TRUE(trigger->IsActivateInputDown());
        ASSERT_TRUE(trigger->QueueInputEvent(domain, 2u, engine::TRIGGER_KEY,
            ActivateChar, 0u, action).IsEaten);
        trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt, 1u);
        EXPECT_TRUE(trigger->IsActivateInputDown());
        trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt, 2u);
        EXPECT_FALSE(trigger->IsActivateInputDown());
    }
}

TEST(Trigger, FutureFallbackReleaseWaitsWhileCurrentOtherDomainStillProcesses)
{
    auto receiver = std::make_shared<SequenceTriggerReceiver>();
    auto trigger = MakeDefaultTrigger(receiver, 0u);
    base::Action action;
    trigger->QueueExternalControlAction(true, true, action, 1u);
    TickAndComplete(trigger, 0u, std::nullopt, 1u);
    ASSERT_TRUE(trigger->IsActivateInputDown());
    for (unsigned int index = 0u; index < 80u; ++index)
        trigger->QueueExternalControlAction(true, false, action, 2u);
    ASSERT_GT(trigger->UiInputDropCount(), 0u);
    trigger->QueueInputEvent(engine::TRIGGER_INPUT_JOB, 1u, engine::TRIGGER_KEY,
        DitchChar, 1u, action);
    trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt, 1u);
    EXPECT_TRUE(trigger->IsActivateInputDown());
    EXPECT_TRUE(trigger->IsDitchInputDown());
    trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt, 2u);
    EXPECT_FALSE(trigger->IsActivateInputDown());
}

TEST(Trigger, SkippedFutureRigReleaseIsDiscardedAsStale)
{
    auto receiver = std::make_shared<SequenceTriggerReceiver>();
    auto trigger = MakeDefaultTrigger(receiver, 0u);
    base::Action action;
    trigger->QueueExternalControlAction(true, true, action, 1u);
    TickAndComplete(trigger, 0u, std::nullopt, 1u);
    trigger->QueueExternalControlAction(true, false, action, 2u);
    trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt, 1u);
    EXPECT_TRUE(trigger->IsActivateInputDown());
    trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt, 3u);
    EXPECT_TRUE(trigger->IsActivateInputDown());
}

TEST(Trigger, ZeroLengthEndsRetireTheirSessionsWithoutConsumingHistoryCapacity)
{
    for (const bool overdub : { false, true })
    {
        SCOPED_TRACE(overdub ? "overdub" : "record");
        auto station = MakeTestStation("zero-length-retirement");
        TriggerParams params;
        params.InputChannels = { 0u };
        auto trigger = std::make_shared<Trigger>(params);
        trigger->SetReceiver(station);
        io::UserConfig cfg;
        cfg.Loop = { 0u };
        base::Action action;
        auto press = [&](bool activate, bool down)
        {
            trigger->QueueExternalControlAction(activate, down, action);
            TickAndComplete(trigger, 0u, cfg);
            station->CommitChanges();
            station->AcknowledgeAudioBoundary();
            station->ReleaseRetiredAudioStates();
        };
        // Keep an independent earlier audio tail throughout the rapid discarded captures.
        press(true, true); press(true, false);
        trigger->OnTick(GetTime(), 64u, cfg, std::nullopt);
        press(true, true); press(true, false);
        ASSERT_EQ(1u, trigger->GetTakes().size());
        const auto olderTake = station->GetLoopTakeSnapshot().front();
        const auto olderId = olderTake->Id();
        for (unsigned int capture = 0u; capture < 96u; ++capture)
        {
            SCOPED_TRACE(capture);
            if (overdub) press(false, true);
            press(true, true); press(true, false);
            ASSERT_EQ(overdub ? engine::TRIGSTATE_OVERDUBBING : engine::TRIGSTATE_RECORDING,
                trigger->GetState());
            ASSERT_EQ(2u, trigger->GetTakes().size());
            std::weak_ptr<LoopTake> discarded = station->GetLoopTakeSnapshot().back();
            if (overdub) press(false, true);
            press(true, true); press(true, false);
            if (overdub) press(false, false);
            EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
            ASSERT_EQ(1u, trigger->GetTakes().size());
            ASSERT_EQ(1u, station->GetLoopTakeSnapshot().size());
            EXPECT_EQ(olderId, station->GetLoopTakeSnapshot().front()->Id());
            trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt);
            EXPECT_TRUE(discarded.expired());
        }
        EXPECT_EQ(LoopTake::STATE_PLAYINGRECORDING, olderTake->TakeState());
        press(true, true); press(true, false);
        ASSERT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
        trigger->OnTick(GetTime(), 64u, cfg, std::nullopt);
        press(true, true); press(true, false);
        EXPECT_EQ(2u, trigger->GetTakes().size());
        EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
    }
}

TEST(Trigger, ActivateRecordsConfiguredMidiLanesWithoutConnectedDevices)
{
    for (const bool mixed : { false, true })
    {
        for (const bool partiallyConnected : { false, true })
        {
            SCOPED_TRACE(mixed);
            SCOPED_TRACE(partiallyConnected);
            auto station = MakeTestStation("disconnected-midi-record");
            station->SetAllowedMidiChannels({ 1 });
            TriggerParams params;
            params.MidiInputDevices = { "missing", "keys" };
            if (mixed) params.InputChannels = { 0u };
            auto trigger = std::make_shared<Trigger>(params);
            trigger->SetReceiver(station);
            io::UserConfig cfg;
            cfg.Trigger = { 0u, 0u };
            cfg.Loop = { 0u };
            cfg.Audio.NumChannelsIn = 2u;
            trigger->ConfirmAudioAvailabilityOnJob(1u, "audio", 2u);
            trigger->ConfirmMidiAvailabilityOnJob(
                partiallyConnected ? std::vector<std::string>{ "keys" } : std::vector<std::string>{}, {});
            base::Action action;
			std::uint32_t boundary = 0u;
            auto press = [&](bool down) {
                trigger->QueueExternalControlAction(true, down, action);
				station->BeginCaptureAudioBoundary(boundary, boundary, boundary);
				trigger->OnTick(GetTime(), 0u, cfg, std::nullopt, 0u, boundary);
				CompleteQueuedStructuralAction(trigger, cfg);
                station->CommitChanges();
            };
            press(true); press(false);
            ASSERT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
            ASSERT_EQ(1u, trigger->GetTakes().size());
            ASSERT_EQ(1u, station->GetLoopTakeSnapshot().size());
            auto take = station->GetLoopTakeSnapshot().front();
            EXPECT_EQ(mixed ? 1u : 0u, take->GetLoops().size());
            ASSERT_EQ(32u, take->GetMidiLoops().size());
            ASSERT_EQ(32u, take->MidiLoopDevices().size());
            ASSERT_EQ(32u, take->MidiLoopChannels().size());
            for (auto stream = 0u; stream < 32u; ++stream)
            {
                EXPECT_EQ(params.MidiInputDevices[stream / 16u], take->MidiLoopDevices()[stream]);
                EXPECT_EQ(stream % 16u, take->MidiLoopChannels()[stream]);
            }
            EXPECT_FALSE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), "unrelated", 0u));
            trigger->OnTick(GetTime(), 256u, cfg, std::nullopt);
			boundary += 256u;
            press(true); press(false);
			station->CompleteMidiIngressPump(boundary + 4410u);
            EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
            ASSERT_EQ(1u, trigger->GetTakes().size());
            for (auto stream = 0u; stream < take->GetMidiLoops().size(); ++stream)
            {
                const auto& loop = take->GetMidiLoops()[stream];
                const auto channel = static_cast<std::uint8_t>(take->MidiLoopChannels()[stream]);
                EXPECT_EQ(midi::MidiLoopState::Playing, loop->State());
                EXPECT_GT(loop->CompletedLengthForEditor(), 0u);
                EXPECT_EQ(0u, loop->EventCount());
                midi::MidiLoop::EditState edit;
                ASSERT_TRUE(loop->SnapshotForEdit(edit));
                edit.Events[0] = midi::MidiEvent::MakeNoteOn(0u, channel, 60u, 100u);
                edit.Events[1] = midi::MidiEvent::MakeNoteOff(1u, channel, 60u);
                edit.EventCount = 2u;
                ASSERT_TRUE(loop->PublishEdit(edit));
                midi::MidiEvent published;
                ASSERT_TRUE(loop->TryGetPlaybackEvent(0u, published));
                EXPECT_TRUE(published.IsNoteOn());
            }
        }
    }
}

TEST(Trigger, MissingMidiDoesNotBypassInvalidAudioChannelValidation)
{
    auto station = MakeTestStation("invalid-mixed-audio");
    TriggerParams params;
    params.InputChannels = { 1u };
    params.MidiInputDevices = { "missing" };
    auto trigger = std::make_shared<Trigger>(params);
    trigger->SetReceiver(station);
    trigger->ConfirmAudioAvailabilityOnJob(1u, "audio", 1u);
    trigger->ConfirmMidiAvailabilityOnJob({}, {});
    io::UserConfig cfg;
    base::Action action;
    trigger->QueueExternalControlAction(true, true, action);
    TickAndComplete(trigger, 0u, cfg);
    EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
    EXPECT_TRUE(trigger->GetTakes().empty());
    EXPECT_TRUE(station->GetLoopTakeSnapshot().empty());
}

TEST(Trigger, ConfirmedActivationLossCancelsPendingStartBeforeAndAfterJobAcceptance)
{
    for (const bool acceptedByJob : { false, true })
    {
        SCOPED_TRACE(acceptedByJob);
        auto station = MakeTestStation("pending-source-loss");
        TriggerParams params;
        params.InputChannels = { 0u };
        auto trigger = std::make_shared<Trigger>(params);
        trigger->SetReceiver(station);
        io::UserConfig cfg;
        base::Action action;
        trigger->QueueExternalControlAction(true, true, action);
        trigger->OnTick(GetTime(), 0u, cfg, std::nullopt);
        if (acceptedByJob) trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt);
        trigger->ConfirmMidiAvailabilityOnJob({}, { "controller" }, true);
        // First audio observation can precede the outstanding start result.
        trigger->OnTick(GetTime(), 0u, cfg, std::nullopt);
        for (unsigned int step = 0u; step < 4u; ++step)
            TickAndComplete(trigger, 0u, cfg);
        EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
        EXPECT_TRUE(trigger->GetTakes().empty());
        EXPECT_FALSE(trigger->HasPendingSourceLoss());
        trigger->ConfirmMidiAvailabilityOnJob({ "controller" }, {});
        trigger->QueueExternalControlAction(true, true, action);
        TickAndComplete(trigger, 0u, cfg);
        EXPECT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
    }
}

TEST(Trigger, ConfirmedMidiSourceLossPreservesAnotherTriggersLiveCapture)
{
    auto lostStation = MakeTestStation("lost-source");
    auto healthyStation = MakeTestStation("healthy-source");
    TriggerParams lostParams;
    lostParams.MidiInputDevices = { "lost" };
    TriggerParams healthyParams;
    healthyParams.MidiInputDevices = { "healthy" };
    auto lost = std::make_shared<Trigger>(lostParams);
    auto healthy = std::make_shared<Trigger>(healthyParams);
    lost->SetReceiver(lostStation);
    healthy->SetReceiver(healthyStation);
    io::UserConfig cfg;
    base::Action action;
    for (auto trigger : { lost, healthy })
    {
        trigger->ConfirmMidiAvailabilityOnJob({ "lost", "healthy" }, {});
        trigger->QueueExternalControlAction(true, true, action);
        TickAndComplete(trigger, 0u, cfg);
    }
    lost->ConfirmMidiAvailabilityOnJob({ "healthy" }, { "lost" }, false, true);
    healthy->ConfirmMidiAvailabilityOnJob({ "healthy" }, { "lost" });
    for (unsigned int step = 0u; step < 4u; ++step)
    {
        TickAndComplete(lost, 0u, cfg);
        TickAndComplete(healthy, 0u, cfg);
    }
    EXPECT_EQ(engine::TRIGSTATE_DEFAULT, lost->GetState());
    EXPECT_TRUE(lost->GetTakes().empty());
    EXPECT_EQ(engine::TRIGSTATE_RECORDING, healthy->GetState());
    EXPECT_EQ(1u, healthy->GetTakes().size());
}

TEST(Trigger, LosingOlderTailPreservesNewIndependentPunchAndItsQueuedRelease)
{
    auto oldStation = MakeTestStation("old-tail-source");
    auto healthyStation = MakeTestStation("new-punch-source");
    oldStation->SetAllowedMidiChannels({});
    healthyStation->SetAllowedMidiChannels({}); // Rack permissions do not suppress the wired MIDI capture.
    TriggerParams params;
    params.InputChannels = { 0u };
    params.MidiInputDevices = { "old" };
    auto trigger = std::make_shared<Trigger>(params);
    trigger->SetReceiver(oldStation);
    io::UserConfig cfg;
    cfg.Trigger = { 0u, 0u };
    base::Action action;
    auto press = [&](bool activate, bool down) {
        trigger->QueueExternalControlAction(activate, down, action);
        TickAndComplete(trigger, 0u, cfg);
        oldStation->CommitChanges();
        healthyStation->CommitChanges();
    };
    trigger->ConfirmMidiAvailabilityOnJob({ "old", "healthy" }, {});
    press(true, true); press(true, false);
    trigger->OnTick(GetTime(), 64u, cfg, std::nullopt);
    press(true, true); press(true, false);
    ASSERT_EQ(1u, trigger->GetTakes().size());
    ASSERT_EQ(1u, oldStation->GetLoopTakeSnapshot().front()->GetLoops().size());
    ASSERT_TRUE(oldStation->GetLoopTakeSnapshot().front()->HasPendingTriggerCapture());
    std::shared_ptr<base::ActionReceiver> receiver = healthyStation;
    std::vector<unsigned int> channels{ 0u };
    std::vector<std::string> names{ "healthy" };
    std::shared_ptr<audio::AudioMixer> mixer;
    std::shared_ptr<base::BounceWriter> writer;
    // Serialized test boundary installs a distinct bounce source. The older
    // cancelled target is deliberately not a dependency of this new punch.
    trigger->ApplyCaptureRouting(receiver, channels, names, mixer, writer);
    press(true, true); press(true, false);
    trigger->OnTick(GetTime(), 64u, cfg, std::nullopt);
    press(true, true); press(true, false);
    // The wired source is mixed MIDI/audio even with its rack channels disabled.
    // Supply the device-phase observation normally published by the audio boundary.
    healthyStation->GetLoopTakeSnapshot().back()->BeginCaptureAudioBoundary(0u,0u,0u);
    press(false, true);
    press(true, true); press(true, false);
    ASSERT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
    press(true, true);
    ASSERT_EQ(engine::TRIGSTATE_PUNCHEDIN, trigger->GetState());
    trigger->QueueExternalControlAction(true, false, action);
    trigger->ConfirmMidiAvailabilityOnJob({ "healthy" }, { "old" });
    for (unsigned int step = 0u; step < 4u; ++step) TickAndComplete(trigger, 0u, cfg);
    EXPECT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
    EXPECT_FALSE(trigger->IsActivateInputDown());
    EXPECT_EQ(2u, trigger->GetTakes().size());
    EXPECT_TRUE(oldStation->GetLoopTakeSnapshot().empty());
}

TEST(Trigger, OverdubFromRestoredInactiveSourceIsNotMistakenForCancellation)
{
    auto station = MakeTestStation("restored-source-overdub");
    auto source = station->AddTake();
    source->AddLoop(0u, station->Name());
    station->CommitChanges();
    ASSERT_EQ(LoopTake::STATE_INACTIVE, source->TakeState());
    ASSERT_FALSE(source->IsTriggerCaptureInactive());
    TriggerParams params;
    params.InputChannels = { 0u };
    auto trigger = std::make_shared<Trigger>(params);
    trigger->SetReceiver(station);
    io::UserConfig cfg;
    base::Action action;
    trigger->QueueExternalControlAction(false, true, action);
    TickAndComplete(trigger, 0u, cfg);
    trigger->QueueExternalControlAction(true, true, action);
    TickAndComplete(trigger, 0u, cfg);
    for (unsigned int step = 0u; step < 4u; ++step) TickAndComplete(trigger, 0u, cfg);
    EXPECT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
    ASSERT_EQ(1u, trigger->GetTakes().size());
    EXPECT_EQ(source->Id(), trigger->GetTakes().front().SourceTakeId);
    EXPECT_FALSE(trigger->HasPendingSourceLoss());
    ASSERT_EQ(2u, station->GetLoopTakeSnapshot().size());
    const auto target = station->GetLoopTakeSnapshot().back();
    EXPECT_TRUE(trigger->WouldCancelOtherCapture({source}));
    EXPECT_FALSE(trigger->WouldCancelOtherCapture({target}));
    EXPECT_FALSE(trigger->WouldCancelOtherCapture({source, target}));
}

TEST(Trigger, EmptyAudioRouteRemainsMidiOnlyAndStreamReplacementCancelsItsPunch)
{
    auto station = MakeTestStation("midi-only-stream-replacement");
    station->SetAllowedMidiChannels({ 1 });
    auto source = station->AddTake();
    source->Record({}, station->Name(), { 0u }, { "healthy" });
    source->Play(0u, 1000u, 0u);
    source->BeginCaptureAudioBoundary(0u, 0u, 0u);
    station->CommitChanges();
    TriggerParams params;
    params.MidiInputDevices = { "healthy" };
    auto trigger = std::make_shared<Trigger>(params);
    trigger->SetReceiver(station);
    io::UserConfig cfg;
    cfg.Trigger = { 0u, 0u };
    cfg.Audio.NumChannelsIn = 2u;
    trigger->ConfirmAudioAvailabilityOnJob(1u, "same-device", 0u);
    trigger->ConfirmMidiAvailabilityOnJob({ "healthy" }, {});
    base::Action action;
    auto press = [&](bool activate, bool down) {
        trigger->QueueExternalControlAction(activate, down, action);
        TickAndComplete(trigger, 0u, cfg);
    };
    press(false, true);
    press(true, true); press(true, false);
    ASSERT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
    ASSERT_EQ(2u, station->GetLoopTakeSnapshot().size());
    auto target = station->GetLoopTakeSnapshot().back();
    EXPECT_TRUE(target->GetLoops().empty());
    ASSERT_FALSE(target->GetMidiLoops().empty());
    press(true, true);
    ASSERT_EQ(engine::TRIGSTATE_PUNCHEDIN, trigger->GetState());
    trigger->ConfirmAudioAvailabilityOnJob(2u, "same-device", 0u);
    for (unsigned int step = 0u; step < 4u; ++step) TickAndComplete(trigger, 0u, cfg);
    EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
    EXPECT_TRUE(trigger->GetTakes().empty());
    EXPECT_FALSE(trigger->IsActivateInputDown());
    EXPECT_TRUE(target->IsTriggerCaptureInactive());
    EXPECT_FALSE(source->IsTriggerCaptureInactive());
}

TEST(Trigger, ConfirmedLossRemainsPendingWhenStructuralQueueIsFull)
{
    auto station = MakeTestStation("queue-full-source-loss");
    TriggerParams params;
    params.InputChannels = { 0u };
    auto trigger = std::make_shared<Trigger>(params);
    trigger->SetReceiver(station);
    io::UserConfig cfg;
    base::Action action;
    trigger->QueueExternalControlAction(true, true, action);
    TickAndComplete(trigger, 0u, cfg);
    ASSERT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
    ASSERT_GT(engine::TriggerSourceLossTestAccess::SaturateStructuralQueue(*trigger), 0u);
    trigger->ConfirmMidiAvailabilityOnJob({}, { "controller" }, true);
    trigger->OnTick(GetTime(), 0u, cfg, std::nullopt);
    EXPECT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
    EXPECT_TRUE(trigger->HasPendingSourceLoss());
    for (unsigned int step = 0u; step < 5u; ++step) TickAndComplete(trigger, 0u, cfg);
    EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
    EXPECT_TRUE(trigger->GetTakes().empty());
    EXPECT_FALSE(trigger->HasPendingSourceLoss());
}

TEST(Trigger, LossDuringPendingEndSettlesBeforeReconnectAndRejectsOldQueuedRelease)
{
    auto station = MakeTestStation("pending-end-source-loss");
    TriggerParams params;
    params.InputChannels = { 0u };
    auto trigger = std::make_shared<Trigger>(params);
    trigger->SetReceiver(station);
    io::UserConfig cfg;
    base::Action action;
    trigger->QueueExternalControlAction(true, true, action);
    TickAndComplete(trigger, 0u, cfg);
    station->CommitChanges();
    ASSERT_EQ(1u, station->GetLoopTakeSnapshot().front()->GetLoops().size());
    trigger->QueueExternalControlAction(true, false, action);
    TickAndComplete(trigger, 64u, cfg);
    trigger->QueueExternalControlAction(true, true, action);
    trigger->OnTick(GetTime(), 0u, cfg, std::nullopt);
    trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt);
    ASSERT_TRUE(station->GetLoopTakeSnapshot().front()->HasPendingTriggerCapture());
    trigger->QueueExternalControlAction(true, false, action);
    trigger->ConfirmMidiAvailabilityOnJob({}, { "controller" }, true);
    for (unsigned int step = 0u; step < 4u; ++step) TickAndComplete(trigger, 0u, cfg);
    EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
    EXPECT_TRUE(trigger->GetTakes().empty());
    trigger->ConfirmMidiAvailabilityOnJob({ "controller" }, {});
    trigger->QueueExternalControlAction(true, true, action);
    TickAndComplete(trigger, 0u, cfg);
    EXPECT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
    EXPECT_TRUE(trigger->IsActivateInputDown());
    EXPECT_FALSE(trigger->HasPendingSourceLoss());
}

TEST(Trigger, ConfirmedTailLossStaysStickyAfterCompletionAndPreservesEarlierCompletedHistory)
{
    auto station = MakeTestStation("sticky-tail-loss");
    station->SetAllowedMidiChannels({}); // Disable rack reception, retaining the physical loss source.
    TriggerParams params;
    params.InputChannels = { 0u };
    params.MidiInputDevices = { "lost" };
    auto trigger = std::make_shared<Trigger>(params);
    trigger->SetReceiver(station);
    io::UserConfig cfg;
    base::Action action;
    auto press = [&](bool down) {
        trigger->QueueExternalControlAction(true, down, action);
        TickAndComplete(trigger, 0u, cfg);
        station->CommitChanges();
    };
    auto record = [&]() {
        press(true); press(false);
        trigger->OnTick(GetTime(), 64u, cfg, std::nullopt);
        press(true); press(false);
    };
    trigger->ConfirmMidiAvailabilityOnJob({ "lost" }, {});
    record();
    auto completed = station->GetLoopTakeSnapshot().front();
    completed->EndRecording();
    station->CompleteMidiIngressPump(100000u); // Close the wired MIDI side of the completed mixed take.
    ASSERT_FALSE(completed->HasPendingTriggerCapture());
    record();
    auto tail = station->GetLoopTakeSnapshot().back();
    ASSERT_TRUE(tail->HasPendingTriggerCapture());
    trigger->ConfirmMidiAvailabilityOnJob({}, { "lost" });
    tail->EndRecording(); // Completion races the already-confirmed request.
    station->CompleteMidiIngressPump(200000u);
    ASSERT_FALSE(tail->HasPendingTriggerCapture());
    for (unsigned int step = 0u; step < 4u; ++step) TickAndComplete(trigger, 0u, cfg);
    ASSERT_EQ(1u, trigger->GetTakes().size());
    EXPECT_EQ(completed->Id(), trigger->GetTakes().front().TargetTakeId);
    EXPECT_FALSE(completed->IsTriggerCaptureInactive());
    EXPECT_TRUE(tail->IsTriggerCaptureInactive());
}

TEST(Trigger, ConfirmedLossBeforeAcceptedMidiOnlyEndCannotEscapeAsCompletedHistory)
{
    auto station = MakeTestStation("sticky-midi-end-loss");
    station->SetAllowedMidiChannels({ 1 });
    TriggerParams params;
    params.MidiInputDevices = { "lost" };
    auto trigger = std::make_shared<Trigger>(params);
    trigger->SetReceiver(station);
    io::UserConfig cfg;
    base::Action action;
    trigger->ConfirmMidiAvailabilityOnJob({ "lost" }, {});
    trigger->QueueExternalControlAction(true, true, action);
    TickAndComplete(trigger, 0u, cfg);
    station->CommitChanges();
    auto target = station->GetLoopTakeSnapshot().front();
    ASSERT_TRUE(target->GetLoops().empty());
    ASSERT_FALSE(target->GetMidiLoops().empty());
    trigger->QueueExternalControlAction(true, false, action);
    TickAndComplete(trigger, 64u, cfg);
    trigger->QueueExternalControlAction(true, true, action);
    trigger->OnTick(GetTime(), 0u, cfg, std::nullopt);
    trigger->ConfirmMidiAvailabilityOnJob({}, { "lost" });
    trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt);
	// END remains pending until endpoint delivery coverage, so confirmed loss
	// must still cancel it before it can become completed history.
	ASSERT_TRUE(target->HasPendingTriggerCapture());
    for (unsigned int step = 0u; step < 4u; ++step) TickAndComplete(trigger, 0u, cfg);
	EXPECT_FALSE(target->HasPendingTriggerCapture());
    EXPECT_TRUE(trigger->GetTakes().empty());
    EXPECT_TRUE(target->IsTriggerCaptureInactive());
    EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
}

TEST(Trigger, RapidUnpublishedAudioEndKeepsTailAndAllowsIndependentNewCapture)
{
    auto station = MakeTestStation("rapid-unpublished-tail");
    TriggerParams params;
    params.InputChannels = { 0u };
    auto trigger = std::make_shared<Trigger>(params);
    trigger->SetReceiver(station);
    io::UserConfig cfg;
    base::Action action;
    auto press = [&](bool down) {
        trigger->QueueExternalControlAction(true, down, action);
        TickAndComplete(trigger, 0u, cfg);
    };
    press(true); press(false);
    trigger->OnTick(GetTime(), 64u, cfg, std::nullopt);
    press(true); press(false);
    auto oldTail = station->GetLoopTakeSnapshot().front();
    ASSERT_TRUE(oldTail->GetLoops().empty()); // No GUI publication yet.
    ASSERT_TRUE(oldTail->HasPendingTriggerCapture());
    press(true); press(false);
    EXPECT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
    EXPECT_EQ(2u, trigger->GetTakes().size());
    EXPECT_TRUE(oldTail->HasPendingTriggerCapture());
    station->CommitChanges();
    EXPECT_EQ(1u, oldTail->GetLoops().size());
    EXPECT_EQ(Loop::STATE_PLAYINGRECORDING, oldTail->GetLoops().front()->PlayState());
}

TEST(Trigger, HistoricalReceiverRemovalDiscardsDelayedBorrowersWithoutCancellingSurvivor)
{
 auto removed = std::make_shared<SequenceTriggerReceiver>();
 auto survivor = std::make_shared<SequenceTriggerReceiver>();
 auto removedTarget = std::make_shared<TestTriggerPunchTarget>();
 auto survivorTarget = std::make_shared<TestTriggerPunchTarget>();
 auto trigger = MakeDefaultTrigger(survivor, 0u);
 // Represent completed older history after a rebind: current binding belongs
 // to a survivor, while latency borrowers still reference the outgoing take.
 engine::TriggerSourceLossTestAccess::SeedHistoricalDelayedBorrowers(*trigger,
  removed.get(), removedTarget.get(), survivorTarget.get());
 trigger->RequestReceiverRemoval(removed.get());
 trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt);
 ASSERT_TRUE(trigger->ReceiverRemovalReady());
 EXPECT_FALSE(engine::TriggerSourceLossTestAccess::HasRemovedDelayedBorrowers(*trigger));
 trigger->CompleteReceiverRemovalOnJob();
 trigger->OnTick(GetTime(), 128u, std::nullopt, std::nullopt);
 EXPECT_EQ(0u, removedTarget->PunchInCount);
 EXPECT_EQ(1u, survivorTarget->PunchInCount);
}

TEST(Trigger, PerTriggerPredelayAndOriginalMidiSampleSurviveStructuralHandoff)
{
	auto definition = MakeMidiRigTrigger("PredelayMidi");
	definition.PreDelayMs = -86.125;
	auto trigger = MakeTriggerFromRigDefinition(definition, 0u);
	ASSERT_NE(nullptr, trigger);
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	trigger->SetReceiver(receiver);
	base::Action action;
	const auto now = GetTime();
	const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(
		now.time_since_epoch()).count();
	const auto event = midi::MidiEvent::MakeNoteOn(0xfffffff0u, 0u, 60u, 100u);
	ASSERT_TRUE(trigger->QueueMidiInputEvent(engine::TRIGGER_INPUT_JOB, 0u,
		event, action, micros, "TriggerPad").IsEaten);
	trigger->OnTick(now, 64u, std::nullopt, std::nullopt, 0u, 5000u);
	// The job can run much later without changing the admitted device timestamp.
	trigger->ProcessStructuralActionsOnJob(std::nullopt, std::nullopt);
	ASSERT_EQ(1u, receiver->Actions().size());
	EXPECT_EQ(event.sampleOffset, receiver->Actions()[0].MidiSample);
	EXPECT_DOUBLE_EQ(-86.125, receiver->Actions()[0].PreDelayMs);
	EXPECT_EQ(0xfffffff0u, event.sampleOffset);
}

TEST(Trigger, UntimestampedKeyboardUsesAdmissionBoundaryThroughDebounce)
{
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	auto trigger = MakeDefaultTrigger(receiver, 20u);
	const auto start = GetTime();
	auto queue = [&](unsigned int state, unsigned int elapsedMs, std::uint32_t boundary)
	{
		base::Action action;
		action.SetActionTime(OffsetTime(start, elapsedMs));
		ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_UI, 0u,
			engine::TRIGGER_KEY, ActivateChar, state, action).IsEaten);
		trigger->OnTick(OffsetTime(start, elapsedMs), 0u, std::nullopt, std::nullopt, 0u, boundary);
	};
	queue(1u, 0u, 1000u);
	CompleteQueuedStructuralAction(trigger);
	ASSERT_EQ(1u, receiver->Actions().size());
	EXPECT_EQ(1000u, receiver->Actions()[0].MidiSample);
	queue(0u, 30u, 2000u);
	// The next press is debounced, then admitted with its original boundary.
	queue(1u, 35u, 3000u);
	EXPECT_EQ(1u, receiver->Actions().size());
	trigger->OnTick(OffsetTime(start, 60u), 0u, std::nullopt, std::nullopt, 0u, 9000u);
	trigger->ProcessStructuralActionsOnJob(std::nullopt, std::nullopt);
	ASSERT_EQ(2u, receiver->Actions().size());
	EXPECT_EQ(TriggerAction::TRIGGER_REC_END, receiver->Actions()[1].ActionType);
	EXPECT_EQ(3000u, receiver->Actions()[1].MidiSample);
}

TEST(Trigger, KeyboardCaptureUsesForcedLiveChannelOnlyWhenPresent)
{
	for (const auto channel : {std::optional<std::uint8_t>{}, std::optional<std::uint8_t>{3u}})
	{
		auto receiver = std::make_shared<SequenceTriggerReceiver>();
		auto trigger = MakeDefaultTrigger(receiver, 0u);
		const auto start = GetTime();
		base::Action action;
		action.SetActionTime(start);
		ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_UI, 0u,
			engine::TRIGGER_KEY, ActivateChar, 1u, action).IsEaten);
		trigger->OnTick(start, 0u, std::nullopt, std::nullopt, 0u, 1000u);
		trigger->ProcessStructuralActionsOnJob(std::nullopt, std::nullopt, channel);
		ASSERT_EQ(1u, receiver->Actions().size());
		const auto& recording = receiver->Actions().front();
		EXPECT_EQ(TriggerAction::TRIGGER_REC_START, recording.ActionType);
		ASSERT_EQ(channel.has_value(), recording.CaptureMidiSource.has_value());
		if (channel)
		{
			EXPECT_EQ(*channel, recording.CaptureMidiSource->EffectiveChannel);
			EXPECT_FALSE(recording.CaptureMidiSource->DeviceIndex);
		}
	}
}

TEST(Trigger, MidiCaptureKeepsIngressProvenanceWhenForcedChannelChanges)
{
	auto trigger = MakeTriggerFromRigDefinition(MakeMidiRigTrigger("TimedMidi"), 0u);
	ASSERT_TRUE(trigger);
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	trigger->SetReceiver(receiver);
	const auto start = GetTime();
	base::Action action;
	action.SetActionTime(start);
	const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(start.time_since_epoch()).count();
	ASSERT_TRUE(trigger->QueueMidiInputEvent(engine::TRIGGER_INPUT_JOB, 0u,
		midi::MidiEvent::MakeNoteOn(1000u, 0u, 60u, 100u), action, micros, "TriggerPad",
		TriggerAction::MidiCaptureSource{2u, 1u}).IsEaten);
	trigger->OnTick(start, 0u, std::nullopt, std::nullopt);
	trigger->ProcessStructuralActionsOnJob(std::nullopt, std::nullopt, 3u);
	ASSERT_EQ(1u, receiver->Actions().size());
	const auto& source = receiver->Actions().front().CaptureMidiSource;
	ASSERT_TRUE(source);
	EXPECT_EQ(2u, source->EffectiveChannel);
	EXPECT_EQ(1u, source->DeviceIndex);
}

TEST(Trigger, UntimestampedSerialUsesAdmissionBoundary)
{
	TriggerParams params;
	params.Activate.emplace_back(
		engine::TriggerBinding(engine::TRIGGER_SERIAL, 7u, 1u, "pedal"),
		engine::TriggerBinding(engine::TRIGGER_SERIAL, 7u, 0u, "pedal"));
	auto trigger = std::make_shared<Trigger>(params);
	auto receiver = std::make_shared<SequenceTriggerReceiver>();
	trigger->SetReceiver(receiver);
	base::Action action;
	ASSERT_TRUE(trigger->QueueInputEvent(engine::TRIGGER_INPUT_JOB, 0u,
		engine::TRIGGER_SERIAL, 7u, 1u, action, "pedal").IsEaten);
	trigger->OnTick(GetTime(), 64u, std::nullopt, std::nullopt, 0u, 12345u);
	trigger->ProcessStructuralActionsOnJob(std::nullopt, std::nullopt);
	ASSERT_EQ(1u, receiver->Actions().size());
	EXPECT_EQ(12345u, receiver->Actions()[0].MidiSample);
	EXPECT_DOUBLE_EQ(0.0, receiver->Actions()[0].PreDelayMs);
}

// Build real completed members: admission must not depend on test-only state setters.
static std::shared_ptr<LoopTake> AddCompletedOverdubSource(const std::shared_ptr<Station>& station,
	const std::string& id, unsigned long length = 128ul)
{
	station->SetVisible(true);
	station->SetEnabled(true);
	auto take = MakeTestLoopTake(id);
	station->AddTake(take);
	take->Record({0u}, station->Name());
	take->CommitChanges();
	take->EndMultiWrite(constants::MaxLoopFadeSamps + length, true, base::Audible::AUDIOSOURCE_ADC);
	take->Play(constants::MaxLoopFadeSamps, length, 0u);
	station->CommitChanges();
	return take;
}

TEST(Trigger, ExplicitNextSourceIsOneShotAndActiveCaptureRemainsPinnedAcrossRebind)
{
	auto station = MakeTestStation();
	auto a = AddCompletedOverdubSource(station, "armed-A");
	auto b = AddCompletedOverdubSource(station, "latest-B", 256ul);
	auto trigger = MakeDefaultTrigger(station, 0u);
	ASSERT_TRUE(a->IsCompletedRecording());
	a->Mute(); // User mute is not an eligibility restriction.
	ASSERT_TRUE(trigger->BindNextOverdubSource(station, a));
	io::UserConfig cfg;
	cfg.Audio = { "", 48000, 256, 256, 0, 2, 2, 2 };
	cfg.Trigger = { 0, 0 };
	base::Action action;
	auto press = [&](bool activate, bool down)
	{
		ASSERT_TRUE(trigger->QueueExternalControlAction(activate, down, action).IsEaten);
		TickAndComplete(trigger, 0u, cfg);
	};
	press(false, true);
	press(true, true);
	ASSERT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
	ASSERT_FALSE(trigger->GetTakes().empty());
	EXPECT_EQ(a->Id(), trigger->GetTakes().back().SourceTakeId);
	EXPECT_FALSE(trigger->HasExplicitNextOverdubSource());
	ASSERT_TRUE(trigger->BindNextOverdubSource(station, b));
	press(true, false);
	press(true, true);
	ASSERT_EQ(engine::TRIGSTATE_PUNCHEDIN, trigger->GetState());
	EXPECT_EQ(a->Id(), trigger->GetTakes().back().SourceTakeId);
	EXPECT_EQ(b, trigger->NextOverdubSource());
	EXPECT_FALSE(b->IsSourceMuted());
	trigger->Reset();
	EXPECT_FALSE(trigger->HasExplicitNextOverdubSource());
}

TEST(Trigger, SupersededQueuedExplicitStartRejectsAndKeepsNewerBinding)
{
	auto station = MakeTestStation();
	auto a = AddCompletedOverdubSource(station, "queued-A");
	auto b = AddCompletedOverdubSource(station, "queued-B");
	auto trigger = MakeDefaultTrigger(station, 0u);
	ASSERT_TRUE(trigger->BindNextOverdubSource(station, a));
	base::Action action;
	ASSERT_TRUE(trigger->QueueExternalControlAction(false, true, action).IsEaten);
	TickAndComplete(trigger);
	ASSERT_TRUE(trigger->QueueExternalControlAction(true, true, action).IsEaten);
	trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt);
	ASSERT_TRUE(trigger->BindNextOverdubSource(station, b));
	CompleteQueuedStructuralAction(trigger);
	EXPECT_EQ(2u, station->GetLoopTakes().size());
	EXPECT_TRUE(trigger->GetTakes().empty());
	EXPECT_EQ(b, trigger->NextOverdubSource());
	EXPECT_NE(std::string::npos, trigger->NextOverdubSourceStatus().find("changed before start"));
}

TEST(Trigger, QueuedUnboundStartKeepsLatestAndDoesNotConsumeLaterArmedChoice)
{
	auto station = MakeTestStation();
	auto a = AddCompletedOverdubSource(station, "later-A");
	auto b = AddCompletedOverdubSource(station, "latest-B");
	auto trigger = MakeDefaultTrigger(station, 0u);
	base::Action action;
	ASSERT_TRUE(trigger->QueueExternalControlAction(false, true, action).IsEaten);
	TickAndComplete(trigger);
	ASSERT_TRUE(trigger->QueueExternalControlAction(true, true, action).IsEaten);
	trigger->OnTick(GetTime(), 0u, std::nullopt, std::nullopt);
	ASSERT_TRUE(trigger->BindNextOverdubSource(station, a));
	CompleteQueuedStructuralAction(trigger);
	ASSERT_FALSE(trigger->GetTakes().empty());
	EXPECT_EQ(b->Id(), trigger->GetTakes().back().SourceTakeId);
	EXPECT_EQ(a, trigger->NextOverdubSource());
}

TEST(Trigger, RemovedOrReroutedExplicitSourceLeavesInvalidTombstoneUntilClear)
{
	auto station = MakeTestStation();
	auto a = AddCompletedOverdubSource(station, "removed-A");
	auto b = AddCompletedOverdubSource(station, "surviving-B");
	auto trigger = MakeDefaultTrigger(station, 0u);
	ASSERT_TRUE(trigger->BindNextOverdubSource(station, a));
	actions::TriggerAction ditch;
	ditch.ActionType = TriggerAction::TRIGGER_DITCH;
	ditch.TargetId = a->Id();
	ASSERT_TRUE(station->OnAction(ditch).IsEaten);
	EXPECT_TRUE(trigger->NextOverdubSourceInvalid());
	EXPECT_EQ(nullptr, trigger->NextOverdubSource());
	EXPECT_TRUE(trigger->HasExplicitNextOverdubSource());
	base::Action action;
	trigger->QueueExternalControlAction(false, true, action);
	TickAndComplete(trigger);
	trigger->QueueExternalControlAction(true, true, action);
	TickAndComplete(trigger);
	EXPECT_TRUE(trigger->GetTakes().empty());
	EXPECT_EQ(1u, station->GetLoopTakes().size());
	trigger->Reset();
	ASSERT_TRUE(trigger->BindNextOverdubSource(station, b));
	std::shared_ptr<base::ActionReceiver> route = MakeTestStation("replacement");
	std::vector<unsigned int> channels;
	std::vector<std::string> devices;
	std::shared_ptr<audio::AudioMixer> mixer;
	std::shared_ptr<base::BounceWriter> writer;
	trigger->ApplyCaptureRouting(route, channels, devices, mixer, writer);
	EXPECT_TRUE(trigger->NextOverdubSourceInvalid());
	trigger->ClearNextOverdubSource();
	EXPECT_FALSE(trigger->HasExplicitNextOverdubSource());
}

TEST(Trigger, RejectedAdmissionRetainsBindingAndTimingFailureCreatesNoTake)
{
	auto station = MakeTestStation();
	auto a = AddCompletedOverdubSource(station, "retained-A");
	auto trigger = MakeDefaultTrigger(station, 0u);
	ASSERT_TRUE(trigger->BindNextOverdubSource(station, a));
	station->SetEnabled(false);
	base::Action action;
	trigger->QueueExternalControlAction(false, true, action);
	TickAndComplete(trigger);
	trigger->QueueExternalControlAction(true, true, action);
	TickAndComplete(trigger);
	EXPECT_EQ(a, trigger->NextOverdubSource());
	EXPECT_FALSE(trigger->NextOverdubSourceStatus().empty());
	EXPECT_EQ(1u, station->GetLoopTakes().size());
	station->SetEnabled(true);
	TriggerAction start;
	start.ActionType = TriggerAction::TRIGGER_OVERDUB_START;
	start.SourceId = a->Id();
	start.PreDelayMs = std::numeric_limits<double>::quiet_NaN();
	EXPECT_FALSE(station->OnAction(start).IsEaten);
	EXPECT_EQ(1u, station->GetLoopTakes().size());
	auto recording = station->AddTake();
	recording->Record({0u}, station->Name());
	EXPECT_FALSE(trigger->BindNextOverdubSource(station, recording));
	EXPECT_EQ(a, trigger->NextOverdubSource());
	station->SetMembershipRemoving(true);
	EXPECT_TRUE(trigger->NextOverdubSourceInvalid());
}
