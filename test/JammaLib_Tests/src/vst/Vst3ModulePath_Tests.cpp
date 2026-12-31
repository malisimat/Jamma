#include "../../../../JammaLib/src/utils/VstFileDialogEvents.h"
#include "../../../../JammaLib/src/vst/Vst3Plugin.h"
#include "../../../../JammaLib/src/vst/VstChain.h"
#include "../../../../Jamma/src/ConsoleCapture.h"
#include <gtest/gtest.h>
#include <array>
#include <bitset>
#include <filesystem>
#include <fstream>
#include <thread>
#include "../../TestPaths.h"
#if __has_include("vst3sdk/pluginterfaces/vst/ivsteditcontroller.h")
#include "vst3sdk/public.sdk/source/vst/vstaudioeffect.h"
#include "vst3sdk/pluginterfaces/base/ipluginbase.h"
#include "vst3sdk/pluginterfaces/vst/ivsteditcontroller.h"
#include "vst3sdk/pluginterfaces/vst/ivstevents.h"
#include "vst3sdk/pluginterfaces/vst/ivstparameterchanges.h"
#include "vst3sdk/pluginterfaces/vst/vstspeaker.h"
#endif

namespace vst
{
	struct Vst3PluginTestAccess
	{
		static std::wstring Resolve(const std::wstring& path, std::error_code& error) { return Vst3Plugin::ResolveModulePath(path, error); }
		static RenderRole InferRole(RenderRole reported, int inputBuses, int outputChannels)
		{ return Vst3Plugin::InferRoleFromAudioBuses(reported, inputBuses, outputChannels); }
		static bool SupportsVst3(const Vst3Plugin& plugin) { return plugin._impl != nullptr; }
		static bool LatencyRefreshPending(const Vst3Plugin& plugin) { return plugin._latencyRefreshRequested.load(); }
		static bool SkipBegin(Vst3Plugin& plugin, VstChain& chain)
		{
			Vst3Plugin::ExclusivePluginCallGuard guard(plugin);
			if (!guard) return false;
			chain.BeginMidiBlock(512, 64);
			return true;
		}
		static bool HoldExclusiveDuringRender(Vst3Plugin& plugin, float** buffers)
		{
			Vst3Plugin::ExclusivePluginCallGuard guard(plugin);
			if (!guard) return false;
			plugin.ProcessBlockMulti(buffers, 2, 512);
			return !plugin.MidiBlockWasProcessed();
		}
		static bool PreInit(Vst3Plugin& plugin, Steinberg::IPluginFactory& factory) { return plugin.PreInitFactory(factory); }
	};
}
TEST(Vst3Role, MissingMetadataUsesAudioBusShape)
{
	using vst::RenderRole;
	using Access = vst::Vst3PluginTestAccess;
	EXPECT_EQ(RenderRole::Instrument, Access::InferRole(RenderRole::Unknown, 0, 2));
	EXPECT_EQ(RenderRole::Effect, Access::InferRole(RenderRole::Unknown, 1, 2));
	EXPECT_EQ(RenderRole::Unknown, Access::InferRole(RenderRole::Unknown, 1, 0));
	EXPECT_EQ(RenderRole::Instrument, Access::InferRole(RenderRole::Instrument, 1, 2));
}
#if __has_include("vst3sdk/pluginterfaces/vst/ivsteditcontroller.h")
TEST(Vst3ControllerPolling, LatencyOnlyRestartSurvivesBusyPollAndClearsOnRetryOrUnload)
{
	using Access = vst::Vst3PluginTestAccess;
	vst::Vst3Plugin plugin;
	if (!Access::SupportsVst3(plugin)) GTEST_SKIP() << "VST3 hosting is disabled";

	plugin.OnRestartComponent(Steinberg::Vst::kLatencyChanged);
	ASSERT_TRUE(Access::LatencyRefreshPending(plugin));
	{
		vst::IVstPlugin::PluginCallGuard reader(plugin);
		ASSERT_TRUE(reader);
		plugin.PollPendingChanges();
		EXPECT_TRUE(Access::LatencyRefreshPending(plugin));
	}
	plugin.PollPendingChanges();
	EXPECT_FALSE(Access::LatencyRefreshPending(plugin));

	plugin.OnRestartComponent(Steinberg::Vst::kLatencyChanged);
	plugin.Unload();
	EXPECT_FALSE(Access::LatencyRefreshPending(plugin));
}
#endif

#if __has_include("vst3sdk/pluginterfaces/vst/ivsteditcontroller.h")
class Vst3SdkLifecycle : public testing::Test
{
protected:
	using FUnknown = Steinberg::FUnknown;
	using tresult = Steinberg::tresult;
	using int32 = Steinberg::int32;
	using uint32 = Steinberg::uint32;
	using TBool = Steinberg::TBool;
	using TUID = Steinberg::TUID;
	using ParamID = Steinberg::Vst::ParamID;
	using ParamValue = Steinberg::Vst::ParamValue;
	using IConnectionPoint = Steinberg::Vst::IConnectionPoint;
	using IComponentHandler = Steinberg::Vst::IComponentHandler;
	using ProcessData = Steinberg::Vst::ProcessData;
	using ProcessSetup = Steinberg::Vst::ProcessSetup;
	using SpeakerArrangement = Steinberg::Vst::SpeakerArrangement;
	using BusDirection = Steinberg::Vst::BusDirection;
	using IEditController = Steinberg::Vst::IEditController;
	using IBStream = Steinberg::IBStream;
	static constexpr ParamID EditorId = 7u;
	static constexpr ParamID MidiId = 71u;
	inline static const Steinberg::FUID ComponentId{0x6712, 0x4321, 0x1933, 0x4432};
	inline static const Steinberg::FUID ControllerId{0x7712, 0x4321, 0x1933, 0x4432};

	struct Counts
	{
		const DWORD UiThread = GetCurrentThreadId();
		int Initialize = 0, Terminate = 0, Connect = 0, Disconnect = 0, HandlersSet = 0, HandlersCleared = 0, Release = 0;
		int WrongThread = 0;
		void Observe(int& count)
		{
			++count;
			if (GetCurrentThreadId() != UiThread) ++WrongThread;
		}
	};
	struct Point { ParamID Id; int32 Offset; ParamValue Value; };
	struct State
	{
		Counts Component, Controller;
		bool RejectLayout = false, RejectSetup = false;
		int Setups = 0, Active = 0, Inactive = 0, Starts = 0, Stops = 0;
		DWORD SetupThread = 0;
		int Processes = 0, PointCount = 0, EventCount = 0;
		std::array<Point, 16> Points{};
		std::array<Steinberg::Vst::Event, 16> Events{};
		vst::Vst3Plugin* ReenterPoll = nullptr;
		int NestedPolls = 0;
		bool SparseParameters = false;
		int ValueReads = 0;
	};

	template<class Base>
	class Processor : public Base
	{
	public:
		explicit Processor(State& state) : Probe(state)
		{
			this->addAudioInput(u"Input", Steinberg::Vst::SpeakerArr::kStereo);
			this->addAudioOutput(u"Output", Steinberg::Vst::SpeakerArr::kStereo);
			this->addEventInput(u"MIDI");
		}
		tresult PLUGIN_API initialize(FUnknown* context) override
		{
			Probe.Component.Observe(Probe.Component.Initialize);
			return Base::initialize(context);
		}
		tresult PLUGIN_API terminate() override
		{
			Probe.Component.Observe(Probe.Component.Terminate);
			return Base::terminate();
		}
		uint32 PLUGIN_API release() override
		{
			Probe.Component.Observe(Probe.Component.Release);
			return Base::release();
		}
		tresult PLUGIN_API connect(IConnectionPoint* peer) override
		{
			Probe.Component.Observe(Probe.Component.Connect);
			return Base::connect(peer);
		}
		tresult PLUGIN_API disconnect(IConnectionPoint* peer) override
		{
			Probe.Component.Observe(Probe.Component.Disconnect);
			return Base::disconnect(peer);
		}
		tresult PLUGIN_API getControllerClassId(TUID cid) override
		{
			ControllerId.toTUID(cid);
			return Steinberg::kResultOk;
		}
		tresult PLUGIN_API getBusArrangement(BusDirection direction, int32 bus, SpeakerArrangement& arrangement) override
		{
			if (!Probe.RejectLayout) return Base::getBusArrangement(direction, bus, arrangement);
			arrangement = Steinberg::Vst::SpeakerArr::k50;
			return Steinberg::kResultOk;
		}
		tresult PLUGIN_API setupProcessing(ProcessSetup& setup) override
		{
			++Probe.Setups;
			Probe.SetupThread = GetCurrentThreadId();
			return Probe.RejectSetup ? Steinberg::kResultFalse : Base::setupProcessing(setup);
		}
		tresult PLUGIN_API setActive(TBool state) override
		{
			++(state ? Probe.Active : Probe.Inactive);
			return Base::setActive(state);
		}
		tresult PLUGIN_API setProcessing(TBool state) override
		{
			++(state ? Probe.Starts : Probe.Stops);
			return Steinberg::kResultOk;
		}
		tresult PLUGIN_API process(ProcessData& data) override
		{
			++Probe.Processes;
			Probe.PointCount = 0;
			Probe.EventCount = data.inputEvents->getEventCount();
			for (int32 i = 0; i < Probe.EventCount && i < static_cast<int32>(Probe.Events.size()); ++i)
				EXPECT_EQ(data.inputEvents->getEvent(i, Probe.Events[i]), Steinberg::kResultOk);
			for (int32 queueIndex = 0; queueIndex < data.inputParameterChanges->getParameterCount(); ++queueIndex)
			{
				auto* queue = data.inputParameterChanges->getParameterData(queueIndex);
				for (int32 pointIndex = 0; pointIndex < queue->getPointCount() &&
					Probe.PointCount < static_cast<int32>(Probe.Points.size()); ++pointIndex)
				{
					auto& point = Probe.Points[Probe.PointCount++];
					point.Id = queue->getParameterId();
					queue->getPoint(pointIndex, point.Offset, point.Value);
					EXPECT_GE(point.Offset, 0);
					EXPECT_LT(point.Offset, data.numSamples);
				}
			}
			return Steinberg::kResultOk;
		}
	protected:
		State& Probe;
	};

	template<class Base>
	class Controller : public Base, public IEditController
	{
	public:
		explicit Controller(State& state) : Base(state), Probe(state) {}
		tresult PLUGIN_API queryInterface(const TUID iid, void** object) override
		{
			if (Steinberg::FUnknownPrivate::iidEqual(iid, IEditController::iid))
			{
				*object = static_cast<IEditController*>(this);
				addRef();
				return Steinberg::kResultOk;
			}
			return Base::queryInterface(iid, object);
		}
		uint32 PLUGIN_API addRef() override { return Base::addRef(); }
		uint32 PLUGIN_API release() override { return Base::release(); }
		tresult PLUGIN_API initialize(FUnknown* context) override { return Base::initialize(context); }
		tresult PLUGIN_API terminate() override { return Base::terminate(); }
		tresult PLUGIN_API setComponentState(IBStream*) override { return Steinberg::kNotImplemented; }
		tresult PLUGIN_API setState(IBStream*) override { return Steinberg::kNotImplemented; }
		tresult PLUGIN_API getState(IBStream*) override { return Steinberg::kNotImplemented; }
		tresult PLUGIN_API getParamStringByValue(ParamID, ParamValue, Steinberg::Vst::String128) override { return Steinberg::kNotImplemented; }
		tresult PLUGIN_API getParamValueByString(ParamID, Steinberg::Vst::TChar*, ParamValue&) override { return Steinberg::kNotImplemented; }
		ParamValue PLUGIN_API normalizedParamToPlain(ParamID, ParamValue value) override { return value; }
		ParamValue PLUGIN_API plainParamToNormalized(ParamID, ParamValue value) override { return value; }
		tresult PLUGIN_API setParamNormalized(ParamID, ParamValue) override { return Steinberg::kResultOk; }
		Steinberg::IPlugView* PLUGIN_API createView(Steinberg::FIDString) override { return nullptr; }
		tresult PLUGIN_API setComponentHandler(IComponentHandler* handler) override
		{
			Probe.Controller.Observe(handler ? Probe.Controller.HandlersSet : Probe.Controller.HandlersCleared);
			return Steinberg::kResultOk;
		}
		int32 PLUGIN_API getParameterCount() override { return Probe.SparseParameters ? 9 : 1; }
		tresult PLUGIN_API getParameterInfo(int32 index, Steinberg::Vst::ParameterInfo& info) override
		{
			info = {};
			info.id = Probe.SparseParameters ? static_cast<ParamID>(index) * 1024u : EditorId;
			info.title[0] = 'P';
			info.flags = Steinberg::Vst::ParameterInfo::kCanAutomate;
			return Steinberg::kResultOk;
		}
		ParamValue PLUGIN_API getParamNormalized(ParamID id) override
		{
			++Probe.ValueReads;
			if (Probe.ReenterPoll)
			{
				++Probe.NestedPolls;
				Probe.ReenterPoll->PollPendingChanges();
			}
			return Probe.SparseParameters ? id / 8192.0 : 0.25;
		}
	protected:
		State& Probe;
	};

	class SeparateControllerBase : public Steinberg::Vst::ComponentBase
	{
	public:
		explicit SeparateControllerBase(State& state) : Probe(state) {}
		tresult PLUGIN_API initialize(FUnknown* context) override
		{
			Probe.Controller.Observe(Probe.Controller.Initialize);
			return ComponentBase::initialize(context);
		}
		tresult PLUGIN_API terminate() override
		{
			Probe.Controller.Observe(Probe.Controller.Terminate);
			return ComponentBase::terminate();
		}
		uint32 PLUGIN_API release() override
		{
			Probe.Controller.Observe(Probe.Controller.Release);
			return ComponentBase::release();
		}
		tresult PLUGIN_API connect(IConnectionPoint* peer) override
		{
			Probe.Controller.Observe(Probe.Controller.Connect);
			return ComponentBase::connect(peer);
		}
		tresult PLUGIN_API disconnect(IConnectionPoint* peer) override
		{
			Probe.Controller.Observe(Probe.Controller.Disconnect);
			return ComponentBase::disconnect(peer);
		}
	private:
		State& Probe;
	};

	class MappedController : public Controller<SeparateControllerBase>, public Steinberg::Vst::IMidiMapping
	{
	public:
		using Controller<SeparateControllerBase>::Controller;
		tresult PLUGIN_API queryInterface(const TUID iid, void** object) override
		{
			if (Steinberg::FUnknownPrivate::iidEqual(iid, IMidiMapping::iid))
			{
				*object = static_cast<IMidiMapping*>(this);
				addRef();
				return Steinberg::kResultOk;
			}
			return Controller::queryInterface(iid, object);
		}
		uint32 PLUGIN_API addRef() override { return Controller::addRef(); }
		uint32 PLUGIN_API release() override { return Controller::release(); }
		tresult PLUGIN_API getMidiControllerAssignment(int32 bus, Steinberg::int16 channel,
			Steinberg::Vst::CtrlNumber controller, ParamID& id) override
		{
			if (bus != 0 || channel != 0 || controller != 74) return Steinberg::kResultFalse;
			id = MidiId;
			return Steinberg::kResultOk;
		}
	};

	class Factory : public Steinberg::IPluginFactory
	{
	public:
		Factory(State& probe, bool separate) : Probe(probe), Separate(separate) {}
		tresult PLUGIN_API queryInterface(const TUID, void** object) override
		{
			*object = nullptr;
			return Steinberg::kNoInterface;
		}
		uint32 PLUGIN_API addRef() override { return ++References; }
		uint32 PLUGIN_API release() override { return --References; }
		tresult PLUGIN_API getFactoryInfo(Steinberg::PFactoryInfo* info) override
		{
			*info = {};
			return Steinberg::kResultOk;
		}
		int32 PLUGIN_API countClasses() override { return 1; }
		tresult PLUGIN_API getClassInfo(int32, Steinberg::PClassInfo* info) override
		{
			*info = Steinberg::PClassInfo(ComponentId, Steinberg::PClassInfo::kManyInstances, kVstAudioEffectClass, "Fixture");
			return Steinberg::kResultOk;
		}
		tresult PLUGIN_API createInstance(Steinberg::FIDString cid, Steinberg::FIDString, void** object) override
		{
			using namespace Steinberg::Vst;
			if (Steinberg::FUnknownPrivate::iidEqual(cid, ComponentId))
				*object = Separate ? static_cast<IComponent*>(new Processor<AudioEffect>(Probe))
				: static_cast<IComponent*>(new Controller<Processor<AudioEffect>>(Probe));
			else if (Separate && Steinberg::FUnknownPrivate::iidEqual(cid, ControllerId))
				*object = static_cast<IEditController*>(new MappedController(Probe));
			else return Steinberg::kNoInterface;
			return Steinberg::kResultOk;
		}
		uint32 References = 1;
	private:
		State& Probe;
		const bool Separate;
	};
};

TEST_F(Vst3SdkLifecycle, WorkerLoadFailureRetainsUiSdkGraphUntilRetirementOrRetry)
{
	for (const bool separate : {false, true})
	for (const bool rejectLayout : {false, true})
	for (const bool retry : {false, true})
	{
		SCOPED_TRACE(::testing::Message() << separate << ' ' << rejectLayout << ' ' << retry);
		State state;
		Factory factory(state, separate);
		auto plugin = std::make_shared<vst::Vst3Plugin>();
		if (!vst::Vst3PluginTestAccess::SupportsVst3(*plugin)) GTEST_SKIP() << "VST3 hosting is disabled";
		ASSERT_TRUE(vst::Vst3PluginTestAccess::PreInit(*plugin, factory));
		state.RejectLayout = rejectLayout;
		state.RejectSetup = !rejectLayout;
		std::thread worker([&] { EXPECT_FALSE(plugin->Load(L"fixture.vst3", 48000, 512, 2)); });
		worker.join();
		EXPECT_EQ(state.Setups, rejectLayout ? 0 : 1);
		EXPECT_EQ(state.Component.Release, 0);
		EXPECT_EQ(state.Controller.Release, 0);
		EXPECT_EQ(state.Component.Terminate, 0);
		EXPECT_EQ(state.Controller.Terminate, 0);
		EXPECT_EQ(state.Controller.HandlersCleared, 0);
		if (retry)
		{
			state.RejectLayout = state.RejectSetup = false;
			std::thread retryWorker([&] { EXPECT_TRUE(plugin->Load(L"fixture.vst3", 48000, 512, 2)); });
			retryWorker.join();
			EXPECT_NE(state.SetupThread, state.Component.UiThread);
		}
		vst::QueueForUiThreadDestroy(std::move(plugin));
		EXPECT_GE(vst::DrainUiThreadDestroyQueue(), 1u);
		EXPECT_EQ(state.Component.Initialize, 1);
		EXPECT_EQ(state.Component.Terminate, 1);
		EXPECT_EQ(state.Component.Connect, separate ? 1 : 0);
		EXPECT_EQ(state.Component.Disconnect, separate ? 1 : 0);
		EXPECT_EQ(state.Component.Release, separate ? 4 : 3);
		EXPECT_EQ(state.Controller.Initialize, separate ? 1 : 0);
		EXPECT_EQ(state.Controller.Terminate, separate ? 1 : 0);
		EXPECT_EQ(state.Controller.Connect, separate ? 1 : 0);
		EXPECT_EQ(state.Controller.Disconnect, separate ? 1 : 0);
		EXPECT_EQ(state.Controller.Release, separate ? (retry ? 4 : 3) : 0);
		EXPECT_EQ(state.Controller.HandlersSet, 1);
		EXPECT_EQ(state.Controller.HandlersCleared, 1);
		EXPECT_EQ(state.Component.WrongThread + state.Controller.WrongThread, 0);
		EXPECT_EQ(factory.References, 1u);
		EXPECT_EQ(state.Active, retry ? 1 : 0);
		EXPECT_EQ(state.Inactive, state.Active);
		EXPECT_EQ(state.Starts, retry ? 1 : 0);
		EXPECT_EQ(state.Stops, state.Starts);
	}
}

TEST_F(Vst3SdkLifecycle, LatencySkipDiscardsMappedPointsAndRestagesAnEditorGestureOnce)
{
	for (const bool busy : {false, true})
	for (const unsigned skipped : {1u, 3u})
	for (const unsigned nextFrames : {128u, 512u})
	{
		SCOPED_TRACE(::testing::Message() << busy << ' ' << skipped << ' ' << nextFrames);
		State state;
		Factory factory(state, true);
		vst::Vst3Plugin plugin;
		if (!vst::Vst3PluginTestAccess::SupportsVst3(plugin)) GTEST_SKIP() << "VST3 hosting is disabled";
		ASSERT_TRUE(vst::Vst3PluginTestAccess::PreInit(plugin, factory));
		ASSERT_TRUE(plugin.Load(L"fixture.vst3", 48000, 512, 2));
		plugin.PollPendingChanges();
		float left[512]{}, right[512]{};
		float* pair[] = {left, right};
		plugin.OnBeginEdit(EditorId);
		plugin.OnControllerEdit(EditorId, 0.5f);
		plugin.OnEndEdit(EditorId);
		plugin.OnRestartComponent(Steinberg::Vst::kLatencyChanged);
		ASSERT_TRUE(plugin.QueueControl(EditorId, 0.75f));
		unsigned start = 0;
		for (unsigned i = 0; i < skipped; ++i, start += 512)
		{
			plugin.BeginMidiBlock(start, 512);
			ASSERT_TRUE(plugin.TrySendMidiEvent({start + 400, 0xb0, 74, 32, 0}, false));
			ASSERT_TRUE(plugin.TrySendMidiEvent(midi::MidiEvent::MakeNoteOn(start + 400, 0, 60, 100), false));
			EXPECT_EQ(plugin.StageControls().Count, 1u);
			if (busy) { ASSERT_TRUE(vst::Vst3PluginTestAccess::HoldExclusiveDuringRender(plugin, pair)); }
			else plugin.ProcessBlockMulti(pair, 2, 512);
			EXPECT_FALSE(plugin.MidiBlockWasProcessed());
		}
		EXPECT_EQ(state.Processes, 0);
		plugin.PollPendingChanges();
		plugin.BeginMidiBlock(start, nextFrames);
		ASSERT_TRUE(plugin.TrySendMidiEvent({start, 0xb0, 74, 127, 0}, false));
		const auto controls = plugin.StageControls();
		ASSERT_EQ(controls.Count, 1u);
		plugin.ProcessBlockMulti(pair, 2, nextFrames);
		ASSERT_TRUE(plugin.MidiBlockWasProcessed());
		plugin.CommitControls(controls);
		EXPECT_EQ(state.Processes, 1);
		// A failed exclusive admission requests MIDI panic at the next block.
		// Only the fresh offset-zero All Notes Off events may reach the SDK.
		ASSERT_EQ(state.EventCount, busy ? 16 : 0);
		if (busy)
		{
			std::bitset<16> channels;
			for (const auto& event : state.Events)
			{
				EXPECT_EQ(event.busIndex, 0);
				EXPECT_EQ(event.sampleOffset, 0);
				ASSERT_EQ(event.type, Steinberg::Vst::Event::kLegacyMIDICCOutEvent);
				EXPECT_EQ(event.midiCCOut.controlNumber, 123u);
				EXPECT_EQ(event.midiCCOut.value, 0);
				ASSERT_GE(event.midiCCOut.channel, 0);
				ASSERT_LT(event.midiCCOut.channel, 16);
				channels.set(event.midiCCOut.channel);
			}
			EXPECT_TRUE(channels.all());
		}
		ASSERT_EQ(state.PointCount, 3);
		EXPECT_EQ(state.Points[0].Id, MidiId);
		EXPECT_EQ(state.Points[0].Offset, 0);
		EXPECT_DOUBLE_EQ(state.Points[0].Value, 1.0);
		EXPECT_EQ(state.Points[1].Id, EditorId);
		EXPECT_DOUBLE_EQ(state.Points[1].Value, 0.5);
		EXPECT_EQ(state.Points[2].Id, EditorId);
		EXPECT_DOUBLE_EQ(state.Points[2].Value, 0.75);
		plugin.BeginMidiBlock(start + nextFrames, nextFrames);
		EXPECT_EQ(plugin.StageControls().Count, 0u);
		plugin.ProcessBlockMulti(pair, 2, nextFrames);
		EXPECT_EQ(state.Processes, 2);
		EXPECT_EQ(state.EventCount, 0);
		EXPECT_EQ(state.PointCount, 0);
	}
}

TEST_F(Vst3SdkLifecycle, ExclusivePollSpanningBeginCannotRevivePriorMidiOffsets)
{
	State state;
	Factory factory(state, true);
	auto plugin = std::make_shared<vst::Vst3Plugin>();
	if (!vst::Vst3PluginTestAccess::SupportsVst3(*plugin)) GTEST_SKIP() << "VST3 hosting is disabled";
	ASSERT_TRUE(vst::Vst3PluginTestAccess::PreInit(*plugin, factory));
	ASSERT_TRUE(plugin->Load(L"fixture.vst3", 48000, 512, 2));
	plugin->PollPendingChanges();
	vst::VstChain chain;
	chain.AddSlot(plugin);
	float left[512]{}, right[512]{}, a[512]{}, b[512]{};
	float* pair[] = {left, right};
	float* scratch[] = {a, b};
	chain.BeginMidiBlock(0, 512);
	ASSERT_TRUE(plugin->TrySendMidiEvent({400, 0xb0, 74, 80, 0}, false));
	ASSERT_TRUE(vst::Vst3PluginTestAccess::HoldExclusiveDuringRender(*plugin, pair));
	ASSERT_TRUE(vst::Vst3PluginTestAccess::SkipBegin(*plugin, chain));
	EXPECT_FALSE(chain.ProcessRack(pair, scratch, 2, 64));
	EXPECT_EQ(state.Processes, 0);
	chain.BeginMidiBlock(576, 64);
	ASSERT_TRUE(plugin->TrySendMidiEvent({576, 0xb0, 74, 127, 0}, false));
	chain.ProcessRack(pair, scratch, 2, 64);
	EXPECT_EQ(state.Processes, 1);
	ASSERT_EQ(state.PointCount, 1);
	EXPECT_EQ(state.Points[0].Offset, 0);
	ASSERT_TRUE(plugin->RackMidiBlockWasProcessed());
	ASSERT_TRUE(vst::Vst3PluginTestAccess::SkipBegin(*plugin, chain));
	EXPECT_FALSE(chain.ProcessRack(pair, scratch, 2, 64));
	EXPECT_FALSE(plugin->RackMidiBlockWasProcessed());
}

TEST_F(Vst3SdkLifecycle, ControllerValueRefreshCanReenterPoll)
{
	State state;
	Factory factory(state, true);
	vst::Vst3Plugin plugin;
	if (!vst::Vst3PluginTestAccess::SupportsVst3(plugin)) GTEST_SKIP() << "VST3 hosting is disabled";
	ASSERT_TRUE(vst::Vst3PluginTestAccess::PreInit(plugin, factory));
	ASSERT_TRUE(plugin.Load(L"fixture.vst3", 48000, 512, 2));
	state.ReenterPoll = &plugin;
	plugin.OnRestartComponent(Steinberg::Vst::kParamValuesChanged);
	plugin.PollPendingChanges();
	plugin.PollPendingChanges();
	EXPECT_EQ(state.NestedPolls, 1);
	EXPECT_EQ(plugin.Observed(EditorId), 0.25f);
}

TEST_F(Vst3SdkLifecycle, EverySparseNativeIdRetainsItsOwnValueAcrossMapRebuild)
{
	State state;
	state.SparseParameters = true;
	Factory factory(state, true);
	vst::Vst3Plugin plugin;
	if (!vst::Vst3PluginTestAccess::SupportsVst3(plugin)) GTEST_SKIP() << "VST3 hosting is disabled";
	ASSERT_TRUE(vst::Vst3PluginTestAccess::PreInit(plugin, factory));
	ASSERT_TRUE(plugin.Load(L"fixture.vst3", 48000, 512, 2));
	for (unsigned rebuild = 0; rebuild < 2; ++rebuild)
	{
		plugin.OnRestartComponent(Steinberg::Vst::kParamTitlesChanged | Steinberg::Vst::kParamValuesChanged);
		plugin.PollPendingChanges();
		const auto reads = state.ValueReads;
		for (unsigned id = 0; id <= 8192; id += 1024)
		{
			ASSERT_TRUE(plugin.Describe(id));
			EXPECT_EQ(plugin.Observed(id), id / 8192.f) << id;
			if (!plugin.Observed(id)) plugin.TryRefreshControlOnUiThread(id);
		}
		plugin.PollPendingChanges();
		EXPECT_EQ(state.ValueReads, reads);
		plugin.OnControllerEdit(8192, 0.25f);
		EXPECT_EQ(plugin.Observed(8192), 0.25f);
		EXPECT_EQ(plugin.Observed(0), 0.f);
		plugin.OnRestartComponent(Steinberg::Vst::kParamTitlesChanged);
		plugin.PollPendingChanges();
		EXPECT_EQ(plugin.Observed(8192), 0.25f);
		EXPECT_EQ(plugin.Observed(0), 0.f);
	}
}
#endif

class Vst3ModuleFiles : public testing::Test
{
protected:
	std::filesystem::path Directory;
	void SetUp() override
	{
		Directory = TestPaths::FixtureDirectory() / (L"Jamma-vst3-module-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
		std::filesystem::create_directories(Directory);
	}
	void TearDown() override { std::error_code error; std::filesystem::remove_all(Directory, error); }
};
TEST_F(Vst3ModuleFiles, Vst3ResolvesUnicodeBundleTrailingSeparatorAndDirectFiles)
{
	const auto bundle = Directory / L"Synth-\u97f3.vst3";
	const auto module = bundle / L"Contents" / L"x86_64-win" / bundle.filename();
	std::filesystem::create_directories(module.parent_path());
	{ std::ofstream file(module); file << "test"; }
	std::error_code error;
	EXPECT_EQ(vst::Vst3PluginTestAccess::Resolve(bundle.wstring(), error), module.wstring()); EXPECT_FALSE(error);
	EXPECT_EQ(vst::Vst3PluginTestAccess::Resolve(bundle.wstring() + L"\\", error), module.wstring()); EXPECT_FALSE(error);
	EXPECT_EQ(vst::Vst3PluginTestAccess::Resolve(module.wstring(), error), module.wstring()); EXPECT_FALSE(error);
	const auto missing = Directory / L"missing.vst3";
	EXPECT_EQ(vst::Vst3PluginTestAccess::Resolve(missing.wstring(), error), missing.wstring());
	const auto malformed = Directory / L"Malformed.vst3";
	std::filesystem::create_directories(malformed);
	EXPECT_EQ(vst::Vst3PluginTestAccess::Resolve(malformed.wstring(), error), (malformed / L"Contents" / L"x86_64-win" / malformed.filename()).wstring());
}
TEST_F(Vst3ModuleFiles, Vst3PreInitAndLoadFallbackReportRequestedResolvedAndNativeFailure)
{
	const auto bundle = Directory / L"Bad.vst3";
	std::filesystem::create_directories(bundle);
	console::LineRing ring;
	{
		console::ConsoleCapture capture(ring);
		vst::Vst3Plugin preinit;
		EXPECT_FALSE(preinit.PreInit(bundle.wstring()));
		vst::Vst3Plugin fallback;
		EXPECT_FALSE(fallback.Load(bundle.wstring(), 48000, 128, 2));
	}
	bool preinit = false, fallback = false;
	while (auto line = ring.Take())
	{
		if (line->find("[ERROR][VST3]") == std::string::npos) continue;
		EXPECT_NE(line->find("requested='"), std::string::npos);
		EXPECT_NE(line->find("resolved='"), std::string::npos);
		EXPECT_NE(line->find("Contents\\x86_64-win\\Bad.vst3"), std::string::npos);
		EXPECT_NE(line->find("windows-error="), std::string::npos);
		preinit |= line->find("stage=PreInit/LoadLibraryW") != std::string::npos;
		fallback |= line->find("stage=Load/LoadLibraryW") != std::string::npos;
	}
	EXPECT_TRUE(preinit); EXPECT_TRUE(fallback);
}

TEST_F(Vst3ModuleFiles, Vst3InvalidInternalModuleFailsRecoverablyAtBothEntryPoints)
{
	const auto bundle = Directory / L"WrongArchitecture.vst3";
	const auto module = bundle / L"Contents" / L"x86_64-win" / bundle.filename();
	std::filesystem::create_directories(module.parent_path());
	{ std::ofstream file(module); file << "not a Windows module"; }
	console::LineRing ring;
	{
		console::ConsoleCapture capture(ring);
		vst::Vst3Plugin plugin;
		EXPECT_FALSE(plugin.PreInit(bundle.wstring()));
		EXPECT_FALSE(plugin.IsLoaded());
		EXPECT_FALSE(plugin.Load(bundle.wstring(), 48000, 128, 2));
		plugin.Unload();
	}
	bool nativeBadImage = false;
	while (auto line = ring.Take()) nativeBadImage |= line->find("windows-error=193") != std::string::npos;
	EXPECT_TRUE(nativeBadImage);
}

TEST_F(Vst3ModuleFiles, PickerIgnoresInitialFolderAndSelectsOnlyDeliberateBundleNavigation)
{
	const auto bundle = Directory / L"Synth.VST3";
	std::filesystem::create_directories(bundle);
	const auto direct = Directory / L"Direct.vst3";
	{ std::ofstream file(direct); file << "test"; }
	auto events = Microsoft::WRL::Make<utils::VstFileDialogEvents>();
	ASSERT_TRUE(events);
	EXPECT_FALSE(events->ShouldSelectBundle(bundle.wstring()));
	EXPECT_EQ(events->OnFolderChanging(nullptr, nullptr), S_OK);
	EXPECT_EQ(events->OnFolderChange(nullptr), S_OK);
	EXPECT_TRUE(events->ShouldSelectBundle(bundle.wstring()));
	EXPECT_TRUE(events->ShouldSelectBundle(bundle.wstring() + L"\\"));
	EXPECT_FALSE(events->ShouldSelectBundle(direct.wstring()));
	EXPECT_FALSE(events->ShouldSelectBundle(Directory.wstring()));
	EXPECT_FALSE(events->ShouldSelectBundle((Directory / L"Missing.vst3").wstring()));
	EXPECT_EQ(events->OnFileOk(nullptr), S_OK); // Direct-file results remain accepted.
	EXPECT_TRUE(events->SelectedBundle().empty());
}
