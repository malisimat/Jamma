///////////////////////////////////////////////////////////
//
// Author 2024 Matt Jones
// Subject to the MIT license, see LICENSE file.
//
///////////////////////////////////////////////////////////

#include "Vst3Plugin.h"
#include "ControllerEdits.h"
#include "../midi/MidiQueue.h"
#include "Vst2Plugin.h"
#include "Vst3MidiMapping.h"
#include "Vst3StateBlob.h"
#include "VstGlContextScope.h"
#include "../utils/StringUtils.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cwctype>
#include <iostream>
#include <filesystem>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef JAMMA_VST3_ENABLED
#include "Vst3ProcessBuffers.h"
#include "Vst3SdkObjects.h"
#include "vst3sdk/pluginterfaces/base/ipluginbase.h"
#include "vst3sdk/pluginterfaces/vst/ivstmessage.h"
#include "vst3sdk/pluginterfaces/vst/ivstaudioprocessor.h"
#include "vst3sdk/pluginterfaces/vst/ivsteditcontroller.h"
#include "vst3sdk/pluginterfaces/vst/ivstmidicontrollers.h"
#include "vst3sdk/pluginterfaces/gui/iplugview.h"
#include "vst3sdk/public.sdk/source/vst/hosting/hostclasses.h"
#endif

using namespace vst;

#ifdef JAMMA_VST3_ENABLED
using namespace Steinberg;
using namespace Steinberg::Vst;

using vst3::FixedEventList;
using vst3::FixedParameterChanges;
using vst3::HostComponentHandler;
using vst3::HostPlugFrame;
using vst3::MemoryIBStream;

class Vst3Plugin::Impl
{
public:
	// Pre-init state: populated by PreInit() on the main thread.
	Steinberg::IPtr<Steinberg::IPluginFactory> factory;
	bool moduleInitialized = false; // true if InitDll() was called
	static IPtr<IPluginFactory> GetModuleFactory(const Vst3Plugin& plugin, const char* stage);
	static std::optional<FUID> FindEffectClass(const IPtr<IPluginFactory>& factory, std::string& name, RenderRole& role);

	Steinberg::IPtr<Steinberg::Vst::HostApplication> hostApplication;
	Steinberg::IPtr<Steinberg::Vst::IComponent> component;
	Steinberg::IPtr<Steinberg::Vst::IAudioProcessor> processor;
	Steinberg::IPtr<Steinberg::Vst::IEditController> controller;
	// Combined controllers share the lifetime of their component.
	bool controllerIsSeparateObject = false;

	// Explicit lifecycle state, tracked directly rather than guessed from
	// non-null pointers, so failure-cleanup and normal-unload paths can
	// never call terminate()/setActive(false)/setProcessing(false) on an
	// object that was never successfully initialized/activated.
	bool componentInitialized = false;
	bool controllerInitialized = false;
	bool componentActive = false;
	bool processorProcessing = false;
	Steinberg::IPtr<Steinberg::Vst::IConnectionPoint> componentConnection;
	Steinberg::IPtr<Steinberg::Vst::IConnectionPoint> controllerConnection;
	bool _connectionsDone = false;
	DWORD controllerUiThreadId = 0; // Set before publication; reset with Impl teardown.
	std::atomic<HWND> editorWindow{ nullptr };
	Steinberg::IPtr<Steinberg::IPlugView> plugView;
	std::unique_ptr<HostComponentHandler> componentHandler;
	std::unique_ptr<HostPlugFrame> plugFrame;

	Steinberg::Vst::ProcessData processData;
	Steinberg::Vst::AudioBusBuffers inputBus;
	Steinberg::Vst::AudioBusBuffers outputBus;
	Steinberg::int32 requestedChannels;
	Steinberg::int32 inputChannels;
	Steinberg::int32 outputChannels;
	std::vector<float*> inputChannelPtrs;
	std::vector<float*> outputChannelPtrs;
	std::vector<float> inputScratchStorage;
	std::vector<float> outputScratchStorage;
	std::unique_ptr<FixedEventList> inputEvents;
	std::unique_ptr<FixedEventList> outputEvents;
	std::unique_ptr<FixedParameterChanges> inputParameterChanges;
	Steinberg::Vst::ProcessContext processContext;
	vst::HostTimeState hostTime;
	std::vector<ParamID> hostIndexToParamId;
	std::vector<std::string> controlNames;
	std::vector<std::pair<std::uint32_t, unsigned int>> controlIndices;
	std::unordered_map<std::uint32_t, unsigned int> paramIdToHostIndex;

	void ClearParameterState() noexcept
	{
		controlIndices.clear();
		hostIndexToParamId.clear();
		paramIdToHostIndex.clear();
		if (inputParameterChanges)
			inputParameterChanges->BeginBlock();
	}

	// Plugin SDK calls can pump the editor timer even during unpublished load.
	// Serialize writers with a bounded gate; a nested caller leaves work pending.
	std::atomic_flag controllerRebuildActive = ATOMIC_FLAG_INIT;
	std::atomic_flag controllerPollActive = ATOMIC_FLAG_INIT;
	class ControllerRebuildGuard
	{
	public:
		explicit ControllerRebuildGuard(std::atomic_flag& active) noexcept : _active(active),
			_entered(!active.test_and_set(std::memory_order_acquire)) {}
		~ControllerRebuildGuard() { if (_entered) _active.clear(std::memory_order_release); }
		explicit operator bool() const noexcept { return _entered; }
	private:
		std::atomic_flag& _active;
		bool _entered;
	};

	void InitializeController(const Vst3Plugin& plugin);

	bool ConnectController()
	{
		if (_connectionsDone || !componentConnection || !controllerConnection) return false;
		const auto c2k = componentConnection->connect(controllerConnection);
		const auto k2c = controllerConnection->connect(componentConnection);
		_connectionsDone = c2k == kResultOk && k2c == kResultOk;
		// Leave a failed pair disconnected so editor attachment can safely retry.
		if (!_connectionsDone)
		{
			if (c2k == kResultOk) componentConnection->disconnect(controllerConnection);
			if (k2c == kResultOk) controllerConnection->disconnect(componentConnection);
		}
		std::cout << "[Vst3Plugin] ConnectionPoint connect: c2k=" << c2k
			<< ", k2c=" << k2c << std::endl;
		return _connectionsDone;
	}

	bool BuildParameterMaps(const Vst3Plugin& plugin) noexcept
	{
		ControllerRebuildGuard rebuild(controllerRebuildActive);
		if (!rebuild) return false;
		controlIndices.clear();
		hostIndexToParamId.clear();
		paramIdToHostIndex.clear();
		const auto count = controller ? controller->getParameterCount() : 0;
		if (count <= 0)
		{
			plugin.PrepareControlValues(std::size_t{0});
			return true;
		}

		controlNames.assign(static_cast<size_t>(count), std::string{});
		hostIndexToParamId.resize(static_cast<size_t>(count), static_cast<ParamID>(0));
		std::vector<std::uint32_t> observedIds;
		observedIds.reserve(count);
		for (int32 i = 0; i < count; ++i)
		{
			ParameterInfo info{};
			if (controller->getParameterInfo(i, info) != kResultOk)
				continue;

			if ((info.flags & ParameterInfo::kCanAutomate) &&
				!(info.flags & (ParameterInfo::kIsReadOnly | ParameterInfo::kIsBypass | ParameterInfo::kIsProgramChange)))
			{
				std::wstring name;
				for (auto ch : info.title) { if (!ch) break; name.push_back(static_cast<wchar_t>(ch)); }
				controlNames[i] = utils::EncodeUtf8(name);
				controlIndices.emplace_back(info.id, i);
			}
			hostIndexToParamId[static_cast<size_t>(i)] = info.id;
			paramIdToHostIndex[static_cast<std::uint32_t>(info.id)] = static_cast<unsigned int>(i);
			observedIds.push_back(info.id);
		}
		std::sort(controlIndices.begin(), controlIndices.end());
		plugin.PrepareControlValues(std::move(observedIds));
		return true;
	}

	bool TryGetHostIndexForParamId(ParamID paramId, unsigned int& hostIndex) const noexcept
	{
		auto it = paramIdToHostIndex.find(static_cast<std::uint32_t>(paramId));
		if (it == paramIdToHostIndex.end())
			return false;

		hostIndex = it->second;
		return true;
	}

	bool TryGetParamIdForHostIndex(unsigned int hostIndex, ParamID& paramId) const noexcept
	{
		if (hostIndex >= hostIndexToParamId.size())
			return false;

		paramId = hostIndexToParamId[hostIndex];
		return true;
	}

	// --- Step 3: VST3 MIDI controller mapping -----------------------------
	//
	// midiMapping is queried from the controller once (after creation and
	// after every state restore). midiMappingMailbox publishes a completed
	// Vst3MidiMapping::ParameterTable to the audio thread without ever
	// freeing memory there (see Vst3MidiMapping.h). midiMappingAdoptedSlot is
	// audio-thread-only bookkeeping, touched only from BeginMidiBlock/
	// SendMidiEvent. controllerRebuildActive serializes
	// whichever non-RT thread(s) call RebuildMidiControllerMap() (the editor
	// idle timer via IdleEditor(), and explicit non-RT polls).
	Steinberg::IPtr<Steinberg::Vst::IMidiMapping> midiMapping;
	Vst3MidiMapping::ParameterTableMailbox midiMappingMailbox;
	int midiMappingAdoptedSlot = 0;
	std::atomic<bool> midiMapRebuildRequested{ false };

	// Rebuilds the fixed MIDI-controller-to-parameter table from scratch and
	// publishes it. Not RT-safe; called only from Load(), SetState(), and
	// PollPendingControllerChanges(). Returns false when another rebuild is
	// active or the producer slot was not yet free (previous publish not adopted by
	// the audio thread) — the caller should leave the rebuild-requested flag
	// set so it is retried on the next poll.
	bool RebuildMidiControllerMap() noexcept
	{
		// IMidiMapping requires [UI-thread & Connected]. Job-side load,
		// restore and playback polls must leave the request pending for UI idle.
		if (GetCurrentThreadId() != controllerUiThreadId)
			return false;
		if (!_connectionsDone && componentConnection && controllerConnection)
			return false;
		ControllerRebuildGuard rebuild(controllerRebuildActive);
		if (!rebuild) return false;

		if (!midiMapping || !component)
			return true; // Nothing to build; leave the table empty.

		if (component->getBusCount(kEvent, kInput) <= 0)
			return true; // No input event bus: nothing can ever be mapped.

		auto* writeSlot = midiMappingMailbox.AcquireWriteSlot();
		if (!writeSlot)
			return false;

		*writeSlot = Vst3MidiMapping::MakeEmptyTable();
		for (int16 channel = 0; channel < static_cast<int16>(Vst3MidiMapping::ChannelCount); ++channel)
		{
			for (std::uint32_t ctrl = 0; ctrl < Vst3MidiMapping::ControllerCount; ++ctrl)
			{
				ParamID paramId = 0;
				if (midiMapping->getMidiControllerAssignment(0, channel, static_cast<CtrlNumber>(ctrl), paramId) == kResultTrue)
					(*writeSlot)[static_cast<std::size_t>(channel)][ctrl] = static_cast<std::uint32_t>(paramId);
			}
		}
		midiMappingMailbox.Publish();
		return true;
	}

	ControllerEdits controllerEditQueue;
	std::atomic<bool> lostEditorPoint{false};
	bool verifiedStereo = false;
	bool editorStaged = false;
	bool mappedMidiStaged = false;

	void DiscardBlockInputs() noexcept
	{
		editorStaged = false;
		mappedMidiStaged = false;
		if (inputEvents) inputEvents->ClearEvents();
		if (inputParameterChanges) inputParameterChanges->BeginBlock();
	}

	void PrepareProcessBlock() noexcept
	{
		if (editorStaged) return;
		editorStaged = true;
		if (!controllerEditQueue.Stage([&](std::uint32_t id, float value) {
			int32 queueIndex = -1, pointIndex = -1;
			auto* queue = inputParameterChanges->addParameterData(static_cast<ParamID>(id), queueIndex);
			if (!queue || queue->addPoint(0, value, pointIndex) != kResultOk) lostEditorPoint.store(true);
		})) lostEditorPoint.store(true);
	}

	// Small fixed set of parameters currently mid-gesture (between
	// beginEdit/endEdit). UI-thread only: the VST3 SDK guarantees
	// beginEdit/performEdit/endEdit all come from a single UI thread, so this
	// needs no synchronization. Advisory bookkeeping only — performEdit
	// (OnControllerEdit) is what actually delivers and publishes values;
	// gestures just give tests/future recording logic an explicit boundary.
	static constexpr std::size_t MaxActiveGestures = 8;
	std::array<ParamID, MaxActiveGestures> activeGestureParamIds{};
	std::size_t activeGestureCount = 0;

	void BeginGesture(ParamID paramId) noexcept
	{
		for (std::size_t i = 0; i < activeGestureCount; ++i)
		{
			if (activeGestureParamIds[i] == paramId)
				return; // Already tracked (e.g. duplicate beginEdit).
		}
		if (activeGestureCount < MaxActiveGestures)
			activeGestureParamIds[activeGestureCount++] = paramId;
	}

	void EndGesture(ParamID paramId) noexcept
	{
		for (std::size_t i = 0; i < activeGestureCount; ++i)
		{
			if (activeGestureParamIds[i] == paramId)
			{
				activeGestureParamIds[i] = activeGestureParamIds[activeGestureCount - 1];
				--activeGestureCount;
				return;
			}
		}
	}

	// Additional restartComponent() request flags (kMidiCCAssignmentChanged
	// is handled above by midiMapRebuildRequested). Consumed on the same
	// non-RT poll path (PollPendingControllerChanges).
	std::atomic<bool> paramTitlesRebuildRequested{ false };
	std::atomic<bool> paramValuesRefreshRequested{ false };

	Impl() :
		factory(nullptr),
		moduleInitialized(false),
		hostApplication(Steinberg::IPtr<Steinberg::Vst::HostApplication>(new Steinberg::Vst::HostApplication(), false)),
		component(nullptr),
		processor(nullptr),
		controller(nullptr),
		componentHandler(std::make_unique<HostComponentHandler>()),
		plugFrame(std::make_unique<HostPlugFrame>()),
		plugView(nullptr),
		_connectionsDone(false),
		processData(),
		inputBus(),
		outputBus(),
		requestedChannels(1),
		inputChannels(1),
		outputChannels(1),
		inputChannelPtrs(),
		outputChannelPtrs(),
		inputScratchStorage(),
		outputScratchStorage(),
		inputEvents(std::make_unique<FixedEventList>()),
		inputParameterChanges(std::make_unique<FixedParameterChanges>()),
		processContext(),
		hostTime(),
		hostIndexToParamId(),
		paramIdToHostIndex()
	{
	}
};
#else
class Vst3Plugin::Impl {};
#endif

Vst3Plugin::Vst3Plugin() :
	_isLoaded(false),
	_isActivated(false),
	_name(),
	_isBypassed(false),
	_editorOpening(false),
	_editorSize({ 0, 0 }),
	_moduleHandle(nullptr),
	_impl(
	#ifdef JAMMA_VST3_ENABLED
		std::make_unique<Impl>()
	#else
		nullptr
	#endif
	)
{
#ifdef JAMMA_VST3_ENABLED
	if (_impl && _impl->componentHandler)
		_impl->componentHandler->SetOwner(this);
#endif
}

Vst3Plugin::~Vst3Plugin()
{
	Unload();
}

RenderRole Vst3Plugin::InferRoleFromAudioBuses(RenderRole reportedRole, int audioInputBuses, int audioOutputChannels) noexcept
{
	if (reportedRole != RenderRole::Unknown || audioOutputChannels <= 0) return reportedRole;
	return audioInputBuses > 0 ? RenderRole::Effect : RenderRole::Instrument;
}

std::wstring Vst3Plugin::ResolveModulePath(const std::wstring& path, std::error_code& error)
{
	std::filesystem::path candidate(path);
	if (!std::filesystem::is_directory(candidate, error)) return path;
	// A trailing separator has an empty filename; preserve the outer path in
	// persistence and normalize only this temporary Windows x64 load target.
	while (candidate.filename().empty() && candidate.parent_path() != candidate)
		candidate = candidate.parent_path();
	return (candidate / L"Contents" / L"x86_64-win" / candidate.filename()).wstring();
}

bool Vst3Plugin::LoadModule(const std::wstring& path, const char* stage)
{
	_requestedModulePath = path;
	std::error_code error;
	_resolvedModulePath = ResolveModulePath(path, error);
	// Missing direct files still go through LoadLibraryW for its native error.
	if (error && error != std::errc::no_such_file_or_directory)
	{
		std::cerr << "[ERROR][VST3] requested='" << utils::EncodeUtf8(path)
			<< "' resolved='" << utils::EncodeUtf8(_resolvedModulePath)
			<< "' stage=" << stage << "/resolve windows-error=" << error.value()
			<< " message=" << error.message() << "; plugin skipped" << std::endl;
		return false;
	}
	_moduleHandle = LoadLibraryW(_resolvedModulePath.c_str());
	if (!_moduleHandle)
	{
		const auto windowsError = GetLastError();
		std::cerr << "[ERROR][VST3] requested='" << utils::EncodeUtf8(path)
			<< "' resolved='" << utils::EncodeUtf8(_resolvedModulePath)
			<< "' stage=" << stage << "/LoadLibraryW windows-error=" << windowsError
			<< " message=" << std::system_category().message(windowsError) << "; plugin skipped" << std::endl;
		return false;
	}

#ifdef JAMMA_VST3_ENABLED
	// Pair this optional module initialization with ExitDll() in ReleaseModule().
	using InitModuleFunc = bool (PLUGIN_API*)();
	if (const auto initDll = reinterpret_cast<InitModuleFunc>(GetProcAddress(_moduleHandle, "InitDll")))
	{
		initDll();
		_impl->moduleInitialized = true;
	}
#endif
	return true;
}

#ifdef JAMMA_VST3_ENABLED
void Vst3Plugin::Impl::InitializeController(const Vst3Plugin& plugin)
{
	IEditController* rawController = nullptr;
	if (component->queryInterface(IEditController::iid, (void**)&rawController) == kResultOk
		&& rawController)
	{
		controller = IPtr<IEditController>(rawController, false);
		// Same object as component: already initialized transitively by
		// component->initialize(), no separate initialize()/terminate().
		controllerInitialized = true;
		std::cout << "[Vst3Plugin] Controller queryInterface: ok" << std::endl;
	}
	else
	{
		TUID controllerCid;
		if (component->getControllerClassId(controllerCid) == kResultOk)
		{
			VstGlContextScope controllerGlScope;
			if (factory->createInstance(controllerCid, IEditController::iid, (void**)&rawController) == kResultOk
				&& rawController)
			{
				controller = IPtr<IEditController>(rawController, false);
				auto initRes = controller->initialize(hostApplication);
				std::cout << "[Vst3Plugin] Separate controller created, initialize=" << initRes << std::endl;

				if (initRes == kResultOk)
				{
					controllerIsSeparateObject = true;
					controllerInitialized = true;
				}
				else
				{
					// Failed initialize: tear down and continue processor-only
					// rather than leaving a half-initialized controller object
					// that would later receive a spurious terminate() (or none
					// at all — either is a lifecycle bug).
					std::cerr << "[ERROR][VST3] requested=\"" << utils::EncodeUtf8(plugin._requestedModulePath) << "\" resolved=\"" << utils::EncodeUtf8(plugin._resolvedModulePath) << "\" [Vst3Plugin] Separate controller initialize() failed; continuing processor-only" << std::endl;
					controller->terminate();
					controller = nullptr;
				}
			}
		}
	}

	if (!controller)
		std::cout << "[Vst3Plugin] No controller available (editor may not open)" << std::endl;
	else
	{
		controller->setComponentHandler(componentHandler.get());
	}

	if (!controllerIsSeparateObject) return;
	IConnectionPoint* processorPoint = nullptr;
	IConnectionPoint* controllerPoint = nullptr;
	if (component->queryInterface(IConnectionPoint::iid, (void**)&processorPoint) == kResultOk)
		componentConnection = IPtr<IConnectionPoint>(processorPoint, false);
	if (controller->queryInterface(IConnectionPoint::iid, (void**)&controllerPoint) == kResultOk)
		controllerConnection = IPtr<IConnectionPoint>(controllerPoint, false);
}

IPtr<IPluginFactory> Vst3Plugin::Impl::GetModuleFactory(const Vst3Plugin& plugin, const char* stage)
{
	using GetFactoryProc = IPluginFactory* (PLUGIN_API*)();
	const auto getFactory = reinterpret_cast<GetFactoryProc>(GetProcAddress(plugin._moduleHandle, "GetPluginFactory"));
	if (!getFactory)
	{
		const auto windowsError = GetLastError();
		std::cerr << "[ERROR][VST3] requested='" << utils::EncodeUtf8(plugin._requestedModulePath)
			<< "' resolved='" << utils::EncodeUtf8(plugin._resolvedModulePath)
			<< "' stage=" << stage << "/GetPluginFactory windows-error=" << windowsError << "; export missing, plugin skipped" << std::endl;
		return {};
	}

	auto* rawFactory = getFactory();
	if (!rawFactory)
	{
		std::cerr << "[ERROR][VST3] requested='" << utils::EncodeUtf8(plugin._requestedModulePath)
			<< "' resolved='" << utils::EncodeUtf8(plugin._resolvedModulePath)
			<< "' stage=" << stage << "/GetPluginFactory; returned null" << std::endl;
		return {};
	}
	return IPtr<IPluginFactory>(rawFactory, false);
}

std::optional<FUID> Vst3Plugin::Impl::FindEffectClass(const IPtr<IPluginFactory>& factory, std::string& name, RenderRole& role)
{
	PFactoryInfo factoryInfo;
	factory->getFactoryInfo(&factoryInfo);
	name = factoryInfo.vendor;

	const auto numClasses = factory->countClasses();
	for (int32 i = 0; i < numClasses; ++i)
	{
		PClassInfo classInfo;
		factory->getClassInfo(i, &classInfo);
		if (std::string(classInfo.category) != kVstAudioEffectClass)
			continue;

		const auto componentCid = FUID::fromTUID(classInfo.cid);
		name = classInfo.name;
		IPluginFactory2* rawFactory2 = nullptr;
		if (factory->queryInterface(IPluginFactory2::iid, (void**)&rawFactory2) == kResultOk && rawFactory2)
		{
			IPtr<IPluginFactory2> factory2(rawFactory2, false);
			PClassInfo2 details{};
			if (factory2->getClassInfo2(i, &details) == kResultOk)
			{
				const std::string categories(details.subCategories);
				const bool instrument = categories.find("Instrument") != std::string::npos;
				const bool effect = categories.find("Fx") != std::string::npos;
				role = instrument == effect ? RenderRole::Unknown : instrument ? RenderRole::Instrument : RenderRole::Effect;
			}
		}
		return componentCid;
	}
	return std::nullopt;
}

void Vst3Plugin::ReleaseModule()
{
	// The caller releases the other plugin interfaces before the factory and DLL.
	if (_impl)
		_impl->factory = nullptr;
	if (!_moduleHandle)
		return;

	if (_impl && _impl->moduleInitialized)
	{
		using ExitModuleFunc = bool (PLUGIN_API*)();
		if (const auto exitDll = reinterpret_cast<ExitModuleFunc>(GetProcAddress(_moduleHandle, "ExitDll")))
			exitDll();
		_impl->moduleInitialized = false;
	}
	FreeLibrary(_moduleHandle);
	_moduleHandle = nullptr;
}
#endif

bool Vst3Plugin::PreInit(const std::wstring& path)
{
#ifdef JAMMA_VST3_ENABLED
	if (_moduleHandle)
		return true; // Already pre-initialised (e.g. called twice)

	// PreInit runs on Jamma's UI thread, which also owns the OpenGL render
	// context. InitDll()/GetPluginFactory()/createInstance()/initialize() can
	// all run arbitrary plugin module code, and some VST3 plugins (like some
	// VST2 plugins) make their own GL context current during that bootstrap
	// sequence. One outer scope guard covers the whole sequence below.
	VstGlContextScope glScope;

	std::cout << "[Vst3Plugin] PreInit (main thread): path='"
		<< utils::EncodeUtf8(path) << "'" << std::endl;

	if (!LoadModule(path, "PreInit")) return false;

	if (_impl->moduleInitialized)
		std::cout << "[Vst3Plugin] PreInit: InitDll() called" << std::endl;

	// Call GetPluginFactory() on the UI thread so thread-affine GUI state binds
	// there before attached() runs on the same thread.
	if (const auto factory = Impl::GetModuleFactory(*this, "PreInit"); factory && PreInitFactory(*factory))
		return true;
	ReleaseModule();
	return false;
#else
	(void)path;
	return false;
#endif
}

bool Vst3Plugin::PreInitFactory(Steinberg::IPluginFactory& factory)
{
#ifdef JAMMA_VST3_ENABLED
	_impl->factory = &factory;
	const auto componentCid = Impl::FindEffectClass(_impl->factory, _name, _role);
	if (!componentCid)
	{
		std::cerr << "[ERROR][VST3] requested=\"" << utils::EncodeUtf8(_requestedModulePath) << "\" resolved=\"" << utils::EncodeUtf8(_resolvedModulePath) << "\" [Vst3Plugin] PreInit: no audio effect class found in plugin" << std::endl;
		return false;
	}

	// Create and initialize on the UI thread so later editor attach work does
	// not depend on a job-thread message pump.
	char id[33]{};
	componentCid->toString(id);
	_componentId = id;
	IComponent* rawComponent = nullptr;
	if (_impl->factory->createInstance(*componentCid, IComponent::iid, (void**)&rawComponent) != kResultOk
		|| !rawComponent)
	{
		std::cerr << "[ERROR][VST3] requested=\"" << utils::EncodeUtf8(_requestedModulePath) << "\" resolved=\"" << utils::EncodeUtf8(_resolvedModulePath) << "\" [Vst3Plugin] PreInit: createInstance(IComponent) failed" << std::endl;
		return false;
	}
	_impl->component = IPtr<IComponent>(rawComponent, false);

	if (_impl->component->initialize(_impl->hostApplication) != kResultOk)
	{
		std::cerr << "[ERROR][VST3] requested=\"" << utils::EncodeUtf8(_requestedModulePath) << "\" resolved=\"" << utils::EncodeUtf8(_resolvedModulePath) << "\" [Vst3Plugin] PreInit: IComponent::initialize() failed" << std::endl;
		_impl->component = nullptr;
		return false;
	}
	_impl->componentInitialized = true;
	_impl->controllerUiThreadId = GetCurrentThreadId();
	// Connection can populate or change the parameter list. Do it before worker
	// handoff, parameter discovery and state restore, even with no editor open.
	_impl->InitializeController(*this);
	_impl->ConnectController();

	std::cout << "[Vst3Plugin] PreInit: success — factory, component, and initialize on main thread, plugin=" << _name << std::endl;
	return true;
#else
	(void)factory;
	return false;
#endif
}

bool Vst3Plugin::Load(const std::wstring& path,
	float sampleRate,
	unsigned int blockSize,
	unsigned int numChannels,
	HostedLayoutMode layoutMode)
{
#ifdef JAMMA_VST3_ENABLED
	// Only do a full unload if we're replacing a previously loaded plugin.
	// If PreInit() ran, _moduleHandle is set but _isLoaded is false — we must
	// NOT unload here or we'd throw away the main-thread pre-initialisation.
	if (_isLoaded)
		Unload();
	if (_impl->controllerUiThreadId == 0)
		_impl->controllerUiThreadId = GetCurrentThreadId();

	std::cout << "[Vst3Plugin] Load request: path='" << utils::EncodeUtf8(path)
		<< "', sampleRate=" << sampleRate
		<< ", blockSize=" << blockSize
		<< ", requestedChannels=" << numChannels
		<< std::endl;

	const auto requestedChannels = static_cast<Steinberg::int32>(std::max(1u, numChannels));
	std::cout << "[Vst3Plugin] Requested host channels=" << requestedChannels << std::endl;
	_impl->requestedChannels = requestedChannels;
	_hostedChannels = static_cast<unsigned int>(requestedChannels);

	// 1. Load the DLL — skip if PreInit() already loaded it on the main thread
	if (!_moduleHandle && !_impl->factory)
	{
		if (!LoadModule(path, "Load")) return false;
	}
	else
	{
		std::cout << "[Vst3Plugin] Load: reusing pre-loaded DLL handle from PreInit()" << std::endl;
	}

	// 2. Get the factory — use cached value from PreInit() when available
	const auto& factory = _impl->factory;
	if (!factory)
	{
		_impl->factory = Impl::GetModuleFactory(*this, "Load");
		if (!factory)
		{
			Unload();
			return false;
		}
	}
	else
	{
		std::cout << "[Vst3Plugin] Load: reusing pre-loaded factory from PreInit()" << std::endl;
	}

	const bool componentWasPreInitialized = _impl->component != nullptr;
	auto cleanupFailedLoad = [&]() {
		// The pre-initialized SDK graph belongs to the UI thread. A managed
		// load failure retires it there, or a retry reuses it before retirement.
		if (!componentWasPreInitialized) ResetLoadedObjects();
		_isLoaded = false;
		_editorSize = { 0, 0 };
		return false;
	};

	// 3. Find the first IAudioProcessor class (skip if PreInit() already found
	//    the component and name)
	if (!_impl->component)
	{
		const auto componentCid = Impl::FindEffectClass(factory, _name, _role);
		if (!componentCid)
		{
			std::cerr << "[ERROR][VST3] requested=\"" << utils::EncodeUtf8(_requestedModulePath) << "\" resolved=\"" << utils::EncodeUtf8(_resolvedModulePath) << "\" [Vst3Plugin] No audio effect class found in plugin" << std::endl;
			return cleanupFailedLoad();
		}

		// 4. Create IComponent only when PreInit() did not already do the UI-thread setup.
		// Doing this here can bind editor-thread state to the job thread and hang attached().
		// This path can run on the job thread when PreInit() was skipped, so
		// guard it too: a job thread normally has no current GL context, so
		// the scope is a harmless no-op there, but it still protects the
		// case where a caller invokes Load() directly from the UI thread.
		VstGlContextScope componentGlScope;
		char id[33]{};
		componentCid->toString(id);
		_componentId = id;
		IComponent* rawComponent = nullptr;
		if (factory->createInstance(*componentCid, IComponent::iid, (void**)&rawComponent) != kResultOk
			|| !rawComponent)
		{
			std::cerr << "[ERROR][VST3] requested=\"" << utils::EncodeUtf8(_requestedModulePath) << "\" resolved=\"" << utils::EncodeUtf8(_resolvedModulePath) << "\" [Vst3Plugin] createInstance(IComponent) failed" << std::endl;
			return cleanupFailedLoad();
		}
		_impl->component = IPtr<IComponent>(rawComponent, false);

		// 5. Initialize the component
		if (_impl->component->initialize(_impl->hostApplication) != kResultOk)
		{
			std::cerr << "[ERROR][VST3] requested=\"" << utils::EncodeUtf8(_requestedModulePath) << "\" resolved=\"" << utils::EncodeUtf8(_resolvedModulePath) << "\" [Vst3Plugin] IComponent::initialize() failed" << std::endl;
			return cleanupFailedLoad();
		}
		_impl->componentInitialized = true;
	}
	else
	{
		std::cout << "[Vst3Plugin] Load: reusing pre-initialized component from PreInit()" << std::endl;
	}

	auto inputBusCount = _impl->component->getBusCount(kAudio, kInput);
	auto outputBusCount = _impl->component->getBusCount(kAudio, kOutput);
	const bool hasEventInput = _impl->component->getBusCount(kEvent, kInput) > 0;
	const bool hasEventOutput = _impl->component->getBusCount(kEvent, kOutput) > 0;
	_midiOnly = inputBusCount == 0 && outputBusCount == 0 && hasEventOutput;
	std::cout << "[Vst3Plugin] Audio buses: inputs=" << inputBusCount
		<< ", outputs=" << outputBusCount << std::endl;
	int32_t inputBusChannels = 0;
	int32_t outputBusChannels = 0;

	if (inputBusCount > 0)
	{
		BusInfo inBus{};
		if (_impl->component->getBusInfo(kAudio, kInput, 0, inBus) == kResultOk)
		{
			inputBusChannels = inBus.channelCount;
			std::cout << "[Vst3Plugin] Input bus 0 channels=" << inBus.channelCount << std::endl;
		}
	}

	if (outputBusCount > 0)
	{
		BusInfo outBus{};
		if (_impl->component->getBusInfo(kAudio, kOutput, 0, outBus) == kResultOk)
		{
			outputBusChannels = outBus.channelCount;
			std::cout << "[Vst3Plugin] Output bus 0 channels=" << outBus.channelCount << std::endl;
		}
	}
	if (_midiOnly) _role = RenderRole::Effect;
	if (_role == RenderRole::Unknown)
	{
		_role = InferRoleFromAudioBuses(_role, inputBusCount, outputBusChannels);
		std::cout << "[Vst3Plugin] missing render role metadata; audio-bus role="
			<< (_role == RenderRole::Effect ? "effect" : _role == RenderRole::Instrument ? "instrument" : "unresolved") << std::endl;
	}

	auto hostedLayout = ResolveHostedBusLayout(layoutMode, numChannels, inputBusChannels, outputBusChannels);
	_impl->inputChannels = _midiOnly ? 0 : hostedLayout.InputChannels;
	_impl->outputChannels = _midiOnly ? 0 : hostedLayout.OutputChannels;
	std::cout << "[Vst3Plugin] Negotiated layout: requested=" << hostedLayout.RequestedChannels
		<< ", input=" << _impl->inputChannels
		<< ", output=" << _impl->outputChannels << std::endl;

	// 6. Query IAudioProcessor
	if (!_impl->processor)
	{
		IAudioProcessor* rawProcessor = nullptr;
		if (_impl->component->queryInterface(IAudioProcessor::iid, (void**)&rawProcessor) != kResultOk
			|| !rawProcessor)
		{
			std::cerr << "[ERROR][VST3] requested=\"" << utils::EncodeUtf8(_requestedModulePath) << "\" resolved=\"" << utils::EncodeUtf8(_resolvedModulePath) << "\" [Vst3Plugin] queryInterface(IAudioProcessor) failed" << std::endl;
			return cleanupFailedLoad();
		}
		_impl->processor = IPtr<IAudioProcessor>(rawProcessor, false);
	}

	_impl->verifiedStereo = inputBusCount == 1 && outputBusCount == 1;
	if (inputBusCount > 0 || outputBusCount > 0)
	{
		SpeakerArrangement inputArrangement = 0;
		SpeakerArrangement outputArrangement = 0;
		const auto hasInputArrangement = (inputBusCount <= 0)
			|| TryGetSpeakerArrangementForChannelCount(_impl->inputChannels, inputArrangement);
		const auto hasOutputArrangement = (outputBusCount <= 0)
			|| TryGetSpeakerArrangementForChannelCount(_impl->outputChannels, outputArrangement);

		if (hasInputArrangement && hasOutputArrangement)
		{
			auto busArrangementRes = _impl->processor->setBusArrangements(
				(inputBusCount > 0) ? &inputArrangement : nullptr,
				(inputBusCount > 0) ? 1 : 0,
				(outputBusCount > 0) ? &outputArrangement : nullptr,
				(outputBusCount > 0) ? 1 : 0);
			std::cout << "[Vst3Plugin] setBusArrangements=" << busArrangementRes << std::endl;
		}
		else
		{
			std::cout << "[Vst3Plugin] Skipping setBusArrangements: unsupported requested channel count"
				<< " input=" << _impl->inputChannels
				<< " output=" << _impl->outputChannels << std::endl;
		}

		if (inputBusCount > 0)
		{
			SpeakerArrangement actualInputArrangement = SpeakerArr::kMono;
			if (_impl->processor->getBusArrangement(kInput, 0, actualInputArrangement) == kResultOk)
				_impl->inputChannels = (std::max)(int32{ 1 }, SpeakerArr::getChannelCount(actualInputArrangement));
			else _impl->verifiedStereo = false;
		}

		if (outputBusCount > 0)
		{
			SpeakerArrangement actualOutputArrangement = SpeakerArr::kMono;
			if (_impl->processor->getBusArrangement(kOutput, 0, actualOutputArrangement) == kResultOk)
				_impl->outputChannels = (std::max)(int32{ 1 }, SpeakerArr::getChannelCount(actualOutputArrangement));
			else _impl->verifiedStereo = false;
		}

		std::cout << "[Vst3Plugin] Active layout after setBusArrangements: input=" << _impl->inputChannels
			<< ", output=" << _impl->outputChannels << std::endl;
	}

	if (!_midiOnly && !IsHostedLayoutCompatible(hostedLayout, _impl->inputChannels, _impl->outputChannels))
	{
		std::cerr << "[ERROR][VST3] requested=\"" << utils::EncodeUtf8(_requestedModulePath) << "\" resolved=\"" << utils::EncodeUtf8(_resolvedModulePath) << "\" [Vst3Plugin] Incompatible negotiated layout: requested=" << hostedLayout.RequestedChannels
			<< ", input=" << _impl->inputChannels
			<< ", output=" << _impl->outputChannels << std::endl;
		return cleanupFailedLoad();
	}

	// 7. Setup processing
	ProcessSetup setup;
	setup.processMode = kRealtime;
	setup.symbolicSampleSize = kSample32;
	setup.maxSamplesPerBlock = static_cast<int32>(blockSize);
	setup.sampleRate = static_cast<SampleRate>(sampleRate);

	if (_impl->processor->setupProcessing(setup) != kResultOk)
	{
		std::cerr << "[ERROR][VST3] requested=\"" << utils::EncodeUtf8(_requestedModulePath) << "\" resolved=\"" << utils::EncodeUtf8(_resolvedModulePath) << "\" [Vst3Plugin] setupProcessing() failed" << std::endl;
		return cleanupFailedLoad();
	}

	// 8. Activate buses, then start processing on the job thread.
	// This is safe because PreInit() already performed the UI-thread setup.
	auto inActivateRes = (inputBusCount > 0) ? _impl->component->activateBus(kAudio, kInput, 0, true) : kResultOk;
	auto outActivateRes = (outputBusCount > 0) ? _impl->component->activateBus(kAudio, kOutput, 0, true) : kResultOk;

	// This host maps its MIDI channel stream to event bus zero.
	const bool eventInputActive = hasEventInput && _impl->component->activateBus(kEvent, kInput, 0, true) == kResultOk;
	_midiOutput = hasEventOutput && _impl->component->activateBus(kEvent, kOutput, 0, true) == kResultOk;
	const auto rollbackActivation = [&] {
		StopProcessing();
		if (inputBusCount > 0 && inActivateRes == kResultOk)
			_impl->component->activateBus(kAudio, kInput, 0, false);
		if (outputBusCount > 0 && outActivateRes == kResultOk)
			_impl->component->activateBus(kAudio, kOutput, 0, false);
		if (eventInputActive) _impl->component->activateBus(kEvent, kInput, 0, false);
		if (_midiOutput) _impl->component->activateBus(kEvent, kOutput, 0, false);
		_midiOutput = false;
		return cleanupFailedLoad();
	};
	if (_midiOnly && !_midiOutput) return rollbackActivation();

	auto activeRes = _impl->component->setActive(true);
	if (activeRes == kResultOk)
		_impl->componentActive = true;

	auto processingRes = static_cast<tresult>(kResultFalse);
	if (_impl->componentActive)
	{
		processingRes = _impl->processor->setProcessing(true);
		// The SDK's default setProcessing implementation returns kNotImplemented.
		// It is a notification; accepting that default still requires setActive
		// and each subsequent process call to succeed.
		if (processingRes == kResultOk || processingRes == kNotImplemented)
			_impl->processorProcessing = true;
	}

	std::cout << "[Vst3Plugin] activateBus/setActive/setProcessing: input=" << inActivateRes
		<< ", output=" << outActivateRes
		<< ", setActive=" << activeRes
		<< ", setProcessing=" << processingRes << std::endl;

	if (_impl->componentActive && _impl->processorProcessing)
	{
		_isActivated.store(true, std::memory_order_release);
	}
	else
	{
		std::cerr << "[ERROR][VST3] requested=\"" << utils::EncodeUtf8(_requestedModulePath) << "\" resolved=\"" << utils::EncodeUtf8(_resolvedModulePath) << "\" [Vst3Plugin] Activation failed (setActive=" << activeRes
			<< ", setProcessing=" << processingRes << "); tearing down" << std::endl;

		return rollbackActivation();
	}

	_midiInput = { hasEventInput, false, true };
	_impl->outputEvents = _midiOutput ? std::make_unique<FixedEventList>() : nullptr;
	// 9. Pre-allocate ProcessData so ProcessBlock() is heap-allocation-free
	_impl->inputScratchStorage.assign(static_cast<size_t>(_impl->inputChannels) * constants::MaxBlockSize, 0.0f);
	_impl->outputScratchStorage.assign(static_cast<size_t>(_impl->outputChannels) * constants::MaxBlockSize, 0.0f);
	_impl->inputChannelPtrs.resize(_impl->inputChannels);
	_impl->outputChannelPtrs.resize(_impl->outputChannels);
	for (Steinberg::int32 c = 0; c < _impl->inputChannels; c++)
		_impl->inputChannelPtrs[c] = _impl->inputScratchStorage.data() + (static_cast<size_t>(c) * constants::MaxBlockSize);
	for (Steinberg::int32 c = 0; c < _impl->outputChannels; c++)
		_impl->outputChannelPtrs[c] = _impl->outputScratchStorage.data() + (static_cast<size_t>(c) * constants::MaxBlockSize);

	_impl->inputBus.numChannels = _impl->inputChannels;
	_impl->inputBus.channelBuffers32 = _impl->inputChannelPtrs.data();
	_impl->inputBus.silenceFlags = 0;

	_impl->outputBus.numChannels = _impl->outputChannels;
	_impl->outputBus.channelBuffers32 = _impl->outputChannelPtrs.data();
	_impl->outputBus.silenceFlags = 0;

	_impl->processData.processMode = kRealtime;
	_impl->processData.symbolicSampleSize = kSample32;
	_impl->processData.numSamples = static_cast<int32>(blockSize);
	_impl->processData.numInputs = (inputBusCount > 0) ? 1 : 0;
	_impl->processData.numOutputs = (outputBusCount > 0) ? 1 : 0;
	_impl->processData.inputs = (inputBusCount > 0) ? &_impl->inputBus : nullptr;
	_impl->processData.outputs = (outputBusCount > 0) ? &_impl->outputBus : nullptr;
	_impl->processData.inputEvents = _impl->inputEvents.get();
	_impl->processData.outputEvents = _impl->outputEvents.get();
	_impl->processData.inputParameterChanges = _impl->inputParameterChanges.get();
	_impl->processData.outputParameterChanges = nullptr;
	_impl->processData.processContext = &_impl->processContext;
	_impl->inputParameterChanges->BeginBlock();

	// Direct loads without UI preinitialization defer connection until editor open.
	if (!_impl->controller && !componentWasPreInitialized)
		_impl->InitializeController(*this);
	if (_impl->controller)
	{
		IMidiMapping* rawMidiMapping = nullptr;
		if (_impl->controller->queryInterface(IMidiMapping::iid, (void**)&rawMidiMapping) == kResultOk
			&& rawMidiMapping)
		{
			_impl->midiMapping = IPtr<IMidiMapping>(rawMidiMapping, false);
			_midiInput.Controllers = true;
			_impl->midiMapRebuildRequested.store(true, std::memory_order_release);
			std::cout << "[Vst3Plugin] IMidiMapping available; mapping refresh requested" << std::endl;
		}
		if (!_impl->BuildParameterMaps(*this))
			_impl->paramTitlesRebuildRequested.store(true, std::memory_order_release);
		else ControlMapChanged();
	}

	_latencySamples.store(_midiOnly ? 0 : static_cast<int>(std::min<std::uint32_t>(
		_impl->processor->getLatencySamples(), static_cast<std::uint32_t>(std::numeric_limits<int>::max()))),
		std::memory_order_release);
	_isLoaded = true;
	std::cout << "[Vst3Plugin] Loaded: " << _name << std::endl;
	return true;

#else
	(void)path; (void)sampleRate; (void)blockSize; (void)numChannels;
	std::cerr << "[ERROR][VST3] requested=\"" << utils::EncodeUtf8(_requestedModulePath) << "\" resolved=\"" << utils::EncodeUtf8(_resolvedModulePath) << "\" [Vst3Plugin] VST3 support not compiled in (define JAMMA_VST3_ENABLED)" << std::endl;
	return false;
#endif
}

bool Vst3Plugin::ReconfigureAudioFormat(float sampleRate, unsigned int blockSize)
{
#ifdef JAMMA_VST3_ENABLED
	if (!_impl || !_impl->processor || !_impl->component) return true;
	using namespace Steinberg;
	using namespace Steinberg::Vst;
	_isActivated.store(false, std::memory_order_release);
	if (_impl->processorProcessing)
	{
		const auto result = _impl->processor->setProcessing(false);
		if (result != kResultOk && result != kNotImplemented) return false;
	}
	_impl->processorProcessing = false;
	if (_impl->componentActive && _impl->component->setActive(false) != kResultOk) return false;
	_impl->componentActive = false;
	ProcessSetup setup{};
	setup.processMode = kRealtime;
	setup.symbolicSampleSize = kSample32;
	setup.maxSamplesPerBlock = static_cast<int32>(blockSize);
	setup.sampleRate = sampleRate;
	if (_impl->processor->setupProcessing(setup) != kResultOk) return false;
	if (_impl->component->setActive(true) != kResultOk) return false;
	_impl->componentActive = true;
	const auto processingResult = _impl->processor->setProcessing(true);
	if (processingResult != kResultOk && processingResult != kNotImplemented) return false;
	_impl->processorProcessing = true;
	// A new sample rate can change delay even without a restart notification.
	// Keep requests arriving during or after the query for the next idle poll.
	_latencyRefreshRequested.exchange(false, std::memory_order_acq_rel);
	_latencySamples.store(_midiOnly ? 0 : static_cast<int>(std::min<std::uint32_t>(
		_impl->processor->getLatencySamples(), static_cast<std::uint32_t>(std::numeric_limits<int>::max()))),
		std::memory_order_release);
	_isActivated.store(true, std::memory_order_release);
#endif
	return true;
}

void Vst3Plugin::Unload()
{
#ifdef JAMMA_VST3_ENABLED
	CloseEditor();
	_editorOpening.store(true, std::memory_order_release);
	std::lock_guard<std::mutex> pollLock(_controllerPollMutex);

	if (_impl)
		ResetLoadedObjects();
	ReleaseModule();
	_editorOpening.store(false, std::memory_order_release);
#endif

	_isLoaded = false;
	_latencySamples.store(0, std::memory_order_release);
	_midiOutput = false;
	_midiOnly = false;
	_name.clear();
	_editorSize = { 0, 0 };
}

void Vst3Plugin::StopProcessing()
{
#ifdef JAMMA_VST3_ENABLED
	_isActivated.store(false, std::memory_order_release);
	if (_impl->processorProcessing) _impl->processor->setProcessing(false);
	if (_impl->componentActive) _impl->component->setActive(false);
	_impl->processorProcessing = false;
	_impl->componentActive = false;
#endif
}

void Vst3Plugin::ResetLoadedObjects()
{
#ifdef JAMMA_VST3_ENABLED
	if (!_impl)
		return;

	StopProcessing();

	if (_impl->_connectionsDone)
	{
		_impl->componentConnection->disconnect(_impl->controllerConnection);
		_impl->controllerConnection->disconnect(_impl->componentConnection);
	}
	_impl->_connectionsDone = false;
	_impl->editorWindow.store(nullptr);
	_impl->controllerUiThreadId = 0;

	if (_impl->controller)
		_impl->controller->setComponentHandler(nullptr);

	_impl->ClearParameterState();
	PrepareControlValues(std::size_t{0});

	_impl->processor = nullptr;

	// Only a separately initialized controller needs its own terminate call.
	if (_impl->controller && _impl->controllerIsSeparateObject && _impl->controllerInitialized)
		_impl->controller->terminate();
	_impl->controller = nullptr;
	_impl->controllerIsSeparateObject = false;
	_impl->controllerInitialized = false;

	_impl->componentConnection = nullptr;
	_impl->controllerConnection = nullptr;

	// Defensive: OpenEditor/CloseEditor already require setFrame(nullptr) and
	// removed() before releasing plugView, and Unload() always runs
	// CloseEditor() before ResetLoadedObjects(). This should already be null,
	// but guard the invariant in case ResetLoadedObjects is ever reached with
	// an editor still attached (e.g. a future failed-load path).
	if (_impl->plugView)
	{
		_impl->plugView->setFrame(nullptr);
		_impl->plugView->removed();
		_impl->plugView = nullptr;
	}

	_impl->midiMapping = nullptr;
	_impl->midiMapRebuildRequested.store(false, std::memory_order_relaxed);
	_impl->midiMappingMailbox.Reset();
	_impl->midiMappingAdoptedSlot = 0;

	_impl->controllerEditQueue.Clear();
	_impl->lostEditorPoint = false;
	_impl->editorStaged = false;
	_impl->activeGestureCount = 0;
	_impl->paramTitlesRebuildRequested.store(false, std::memory_order_relaxed);
	_impl->paramValuesRefreshRequested.store(false, std::memory_order_relaxed);

	if (_impl->component)
	{
		if (_impl->componentInitialized)
			_impl->component->terminate();
		_impl->component = nullptr;
		_impl->componentInitialized = false;
	}

	// Null out bus buffer pointers before clearing the backing storage so that
	// a concurrent ProcessBlock (guarded by _isActivated above) cannot chase
	// stale channelBuffers32 pointers into freed memory.
	_impl->inputBus.channelBuffers32 = nullptr;
	_impl->outputBus.channelBuffers32 = nullptr;
	_impl->inputChannelPtrs.clear();
	_impl->outputChannelPtrs.clear();
	_impl->inputScratchStorage.clear();
	_impl->outputScratchStorage.clear();
	_latencyRefreshRequested.store(false, std::memory_order_relaxed);
#endif
}

void Vst3Plugin::ProcessBlock(float* monoBuf, int32_t numSamples) noexcept
{
	_ProcessMonoOrStereo(monoBuf, nullptr, numSamples, false);
}

void Vst3Plugin::ProcessBlockStereo(float* leftBuf, float* rightBuf, int32_t numSamples) noexcept
{
	_ProcessMonoOrStereo(leftBuf, rightBuf, numSamples, true);
}

void Vst3Plugin::_ProcessMonoOrStereo(float* leftBuf, float* rightBuf, int32_t numSamples, bool stereo) noexcept
{
	_lastMidiBlockProcessed = false;
	PluginCallGuard stateCall(*this, true);
	if (!stateCall) return;
	FlushPendingMidiPanic();
#ifdef JAMMA_VST3_ENABLED
	if (!_impl) return;
	if (_editorOpening.load(std::memory_order_acquire))
	{
		_impl->DiscardBlockInputs();
		return;
	}
	if (!_isLoaded || !_isActivated.load(std::memory_order_acquire) || _isBypassed.load(std::memory_order_relaxed))
		return;

	if (numSamples <= 0 || static_cast<unsigned int>(numSamples) > constants::MaxBlockSize)
		return;

	if (_midiOnly)
	{
		ProcessCurrentBlock(numSamples);
		return;
	}

	if (_impl->inputChannelPtrs.empty() || _impl->outputChannelPtrs.empty())
		return;

	if (stereo && (_impl->inputChannels != 2 || _impl->outputChannels != 2))
	{
		// Process the left input once so a stateful effect only advances one block.
		ProcessBlock(leftBuf, numSamples);
		if (_lastMidiBlockProcessed) std::copy(leftBuf, leftBuf + numSamples, rightBuf);
		return;
	}

	float* buffers[] = { leftBuf, rightBuf };
	if (stereo)
		CopyMultiToInputBuffers(buffers, 2, numSamples, _impl->inputChannelPtrs.data(), _impl->inputChannels);
	else
		CopyMonoToInputBuffers(leftBuf, numSamples, _impl->inputChannels, _impl->inputChannelPtrs.data());

	ProcessCurrentBlock(numSamples);
	if (!_lastMidiBlockProcessed) return;

	if (stereo)
		CopyOutputToMulti(_impl->outputChannelPtrs.data(), _impl->outputChannels, numSamples, buffers, 2);
	else
		FoldOutputToMono(_impl->outputChannelPtrs.data(), _impl->outputChannels, numSamples, leftBuf);
#else
	(void)leftBuf; (void)rightBuf; (void)numSamples; (void)stereo;
#endif
}

bool Vst3Plugin::ResolveControl(std::uint32_t id, unsigned int& index) const noexcept
{
#ifdef JAMMA_VST3_ENABLED
	if (!_impl || _impl->paramTitlesRebuildRequested.load()) return false;
	const auto& map = _impl->controlIndices;
	const auto found = std::lower_bound(map.begin(), map.end(), std::pair{id, 0u});
	if (found == map.end() || found->first != id || (found + 1 != map.end() && (found + 1)->first == id)) return false;
	index = found->second;
	return !_impl->controlNames[index].empty();
#else
	return false;
#endif
}

std::optional<IVstPlugin::Control> Vst3Plugin::Describe(std::uint32_t id) const
{
#ifdef JAMMA_VST3_ENABLED
	PluginCallGuard guard(*this);
	unsigned int index = 0;
	if (guard && ResolveControl(id, index)) return Control{id, _impl->controlNames[index], "vst3/" + _componentId};
#endif
	return {};
}

bool Vst3Plugin::StereoEffect() const noexcept
{
#ifdef JAMMA_VST3_ENABLED
	return Role() == RenderRole::Effect && !_midiOnly && _impl && _impl->verifiedStereo &&
		_impl->inputChannels == 2 && _impl->outputChannels == 2;
#else
	return false;
#endif
}

void Vst3Plugin::ProcessBlockMulti(float* const* channelBufs, int32_t numChannels, int32_t numSamples) noexcept
{
	_lastMidiBlockProcessed = false;
	PluginCallGuard stateCall(*this, true);
	if (!stateCall) return;
	FlushPendingMidiPanic();
#ifdef JAMMA_VST3_ENABLED
	if (!_impl || !channelBufs)
		return;

	if (_editorOpening.load(std::memory_order_acquire))
	{
		// Discard this suppressed block, including mapped controller points.
		_impl->DiscardBlockInputs();
		return;
	}
	if (!_isLoaded || !_isActivated.load(std::memory_order_acquire)
		|| _isBypassed.load(std::memory_order_relaxed))
		return;

	if (_midiOnly)
	{
		if (numSamples > 0 && static_cast<unsigned int>(numSamples) <= constants::MaxBlockSize)
			ProcessCurrentBlock(numSamples);
		return;
	}

	if (_impl->inputChannelPtrs.empty() || _impl->outputChannelPtrs.empty())
		return;

	// Accept numChannels >= requestedChannels: a narrow plugin (e.g. stereo)
	// inserted on a wide bus (e.g. 8-ch Station) should process only its
	// channels and leave the rest of the destination untouched.
	// CopyMultiToInputBuffers reads only up to inputChannels from the source,
	// and CopyOutputToMulti writes only min(outputChannels, numChannels) back,
	// so channels beyond the plugin's width pass through unchanged.
	if ((numChannels <= 0) || (numChannels < _impl->requestedChannels)
		|| (numSamples <= 0) || (static_cast<unsigned int>(numSamples) > constants::MaxBlockSize))
		return;

	CopyMultiToInputBuffers(channelBufs, numChannels, numSamples, _impl->inputChannelPtrs.data(), _impl->inputChannels);
	ProcessCurrentBlock(numSamples);
	if (!_lastMidiBlockProcessed) return; // Keep caller input/silent generator scratch on SDK failure.
	CopyOutputToMulti(_impl->outputChannelPtrs.data(), _impl->outputChannels, numSamples, channelBufs, numChannels);
#else
	(void)channelBufs; (void)numChannels; (void)numSamples;
#endif
}

void Vst3Plugin::ProcessCurrentBlock(int32_t numSamples) noexcept
{
#ifdef JAMMA_VST3_ENABLED
	// A latency restart is temporary, not an unsupported stereo topology.
	// Non-audio polling refreshes the cached delay; preserve edits for retry.
	if (_latencyRefreshRequested.load(std::memory_order_acquire))
	{
		_impl->DiscardBlockInputs();
		return;
	}
	BeginGeneratedMidi();
	auto* events = _impl->outputEvents.get();
	if (events) events->ClearEvents();
	_impl->processData.numSamples = numSamples;
	_impl->PrepareProcessBlock();
	_impl->inputEvents->SortByOffset();
	_impl->inputParameterChanges->SortByOffset();
	_lastMidiBlockProcessed = _impl->processor->process(_impl->processData) == kResultOk &&
		!_latencyRefreshRequested.load(std::memory_order_acquire);
	if (_lastMidiBlockProcessed) _impl->controllerEditQueue.Complete();
	_impl->DiscardBlockInputs();
	if (!_lastMidiBlockProcessed || !events) return;
	if (events->Overflowed()) MarkGeneratedMidiOverflow();
	const auto midiByte = [](int value) { return static_cast<std::uint8_t>(value & 0x7f); };
	const auto normalizedByte = [](float value) {
		return static_cast<std::uint8_t>(std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) * 127.0f + 0.5f : 0.0f);
	};
	for (int32 index = 0; index < events->getEventCount(); ++index)
	{
		Event event{};
		if (events->getEvent(index, event) != kResultOk || event.busIndex != 0
			|| event.sampleOffset < 0 || event.sampleOffset >= numSamples) continue;
		midi::MidiEvent generated{static_cast<std::uint32_t>(event.sampleOffset), 0, 0, 0};
		int channel = -1;
		switch (event.type)
		{
		case Event::kNoteOnEvent:
			channel = event.noteOn.channel;
			generated.status = 0x90;
			generated.data1 = midiByte(event.noteOn.pitch);
			generated.data2 = (std::max)(std::uint8_t{1}, normalizedByte(event.noteOn.velocity));
			break;
		case Event::kNoteOffEvent:
			channel = event.noteOff.channel;
			generated.status = 0x80;
			generated.data1 = midiByte(event.noteOff.pitch);
			generated.data2 = normalizedByte(event.noteOff.velocity);
			break;
		case Event::kPolyPressureEvent:
			channel = event.polyPressure.channel;
			generated.status = 0xA0;
			generated.data1 = midiByte(event.polyPressure.pitch);
			generated.data2 = normalizedByte(event.polyPressure.pressure);
			break;
		case Event::kLegacyMIDICCOutEvent:
		{
			const auto& cc = event.midiCCOut;
			channel = cc.channel;
			if (cc.controlNumber < 128)
			{
				generated.status = 0xB0;
				generated.data1 = cc.controlNumber;
				generated.data2 = midiByte(cc.value);
			}
			else if (cc.controlNumber == kCtrlProgramChange || cc.controlNumber == kAfterTouch || cc.controlNumber == kPitchBend)
			{
				generated.status = cc.controlNumber == kCtrlProgramChange ? 0xC0 : cc.controlNumber == kAfterTouch ? 0xD0 : 0xE0;
				generated.data1 = midiByte(cc.value);
				generated.data2 = generated.status == 0xE0 ? midiByte(cc.value2) : 0;
			}
			break;
		}
		default:
			break;
		}
		if (generated.status != 0 && channel >= 0 && channel < 16)
		{
			generated.status |= static_cast<std::uint8_t>(channel);
			CaptureGeneratedMidi(generated);
		}
	}
#else
	(void)numSamples;
#endif
}

void Vst3Plugin::SetParameter(unsigned int index, float value) noexcept
{
	ApplyParameter(index, value, true);
}

void Vst3Plugin::SetPlaybackParameter(unsigned int index, float value) noexcept
{
	ApplyParameter(index, value, false);
}

bool Vst3Plugin::ConsumeProgramEditFailure() noexcept
{
#ifdef JAMMA_VST3_ENABLED
	return _impl && _impl->lostEditorPoint.exchange(false);
#else
	return false;
#endif
}

bool Vst3Plugin::ApplyPerformanceControl(unsigned index, std::uint32_t, float value) noexcept
{
#ifdef JAMMA_VST3_ENABLED
	if (!_impl || !_impl->inputParameterChanges) return false;
	// Editor and live moves use offset zero. Stage the pending editor batch
	// first so an acknowledged performance point is the final value.
	_impl->PrepareProcessBlock();
#endif
	return ApplyParameter(index, value, true);
}

bool Vst3Plugin::ApplyParameter(unsigned int index, float value, bool deliberate) noexcept
{
	PluginCallGuard stateCall(*this);
	if (!stateCall) return false;
#ifdef JAMMA_VST3_ENABLED
	if (!_impl || !_isLoaded || !_impl->inputParameterChanges)
		return false;

	ParamID paramId = 0;
	if (!_impl->TryGetParamIdForHostIndex(index, paramId))
		return false;

	int32 queueIndex = -1;
	auto* queue = _impl->inputParameterChanges->addParameterData(paramId, queueIndex);
	if (!queue)
		return false;

	const auto normalized = std::clamp<ParamValue>(static_cast<ParamValue>(value), 0.0, 1.0);
	int32 pointIndex = -1;
	if (queue->addPoint(0, normalized, pointIndex) != kResultOk) return false;
	ObserveParameter(paramId, static_cast<float>(normalized), deliberate);
	return true;
#else
	(void)index; (void)value; (void)deliberate;
	return false;
#endif
}

float Vst3Plugin::GetParameter(unsigned int index) const noexcept
{
	PluginCallGuard stateCall(*this);
	if (!stateCall) return 0.0f;
#ifdef JAMMA_VST3_ENABLED
	if (!_impl || !_impl->controller)
		return 0.0f;

	ParamID paramId = 0;
	if (!_impl->TryGetParamIdForHostIndex(index, paramId))
		return 0.0f;

	const auto normalized = _impl->controller->getParamNormalized(paramId);
	return std::clamp(static_cast<float>(normalized), 0.0f, 1.0f);
#else
	(void)index;
	return 0.0f;
#endif
}

void Vst3Plugin::UpdateHostTime(const HostTimeState& state) noexcept
{
	PluginCallGuard stateCall(*this);
	if (!stateCall) return;
#ifdef JAMMA_VST3_ENABLED
	if (!_impl)
		return;

	_impl->hostTime = state;
	_impl->processContext.projectTimeSamples = static_cast<Steinberg::Vst::TSamples>(state.samplePos);
	_impl->processContext.continousTimeSamples = static_cast<Steinberg::Vst::TSamples>(state.samplePos);
	_impl->processContext.tempo = state.tempo;
	_impl->processContext.timeSigNumerator = state.bpi;
	_impl->processContext.timeSigDenominator = 4;
	_impl->processContext.state = Steinberg::Vst::ProcessContext::kContTimeValid
		| Steinberg::Vst::ProcessContext::kTempoValid
		| Steinberg::Vst::ProcessContext::kTimeSigValid;
	if (state.hasPpqPos)
	{
		_impl->processContext.projectTimeMusic = state.ppqPos;
		// VST3 has no per-block transport-locate flag. The updated project-time,
		// tempo, and time-signature fields are delivered atomically in this context.
		_impl->processContext.state |= Steinberg::Vst::ProcessContext::kProjectTimeMusicValid;
	}
	if (state.isPlaying)
		_impl->processContext.state |= Steinberg::Vst::ProcessContext::kPlaying;
	_impl->processContext.sampleRate = state.sampleRate;
#else
	(void)state;
#endif
}

void Vst3Plugin::OnControllerEdit(std::uint32_t paramId, float normalizedValue) noexcept
{
	PluginCallGuard stateCall(*this);
	if (!stateCall) return;
#ifdef JAMMA_VST3_ENABLED
	if (!_impl)
		return;

	const auto clamped = std::clamp(normalizedValue, 0.0f, 1.0f);

	// Always enqueue for the processor, even if this ParamID is unknown to
	// Jamma's host-index map (e.g. a plugin-only meta parameter) — the
	// processor still needs the value on its next process() call.
	if (!_impl->controllerEditQueue.Push(paramId, clamped)) _impl->lostEditorPoint.store(true);
	ObserveParameter(paramId, clamped, true);

	unsigned int hostIndex = 0u;
	if (!_impl->TryGetHostIndexForParamId(static_cast<ParamID>(paramId), hostIndex))
		return; // Unknown to Jamma: enqueued above, nothing to publish.

	// Startup restore can initialize the controller on a different thread from the editor.
	const auto window = _impl->editorWindow.load();
	if (window && !_editorOpening.load() && std::isfinite(normalizedValue) &&
		GetCurrentThreadId() == GetWindowThreadProcessId(window, nullptr))
	{
		const bool singleEdit = _impl->activeGestureCount == 1 && _impl->activeGestureParamIds[0] == paramId;
		// Some editors send performEdit alone. Require a foreground drag in that case.
		const bool dragging = !_impl->activeGestureCount && (GetKeyState(VK_LBUTTON) & 0x8000) &&
			GetForegroundWindow() == GetAncestor(window, GA_ROOT);
		if (singleEdit || dragging) EditorGesture(paramId);
	}
	PublishLastTouchedParameter(this, hostIndex, clamped);
#else
	(void)paramId;
	(void)normalizedValue;
#endif
}

void Vst3Plugin::OnBeginEdit(std::uint32_t paramId) noexcept
{
	PluginCallGuard stateCall(*this);
	if (!stateCall) return;
#ifdef JAMMA_VST3_ENABLED
	if (_impl)
		_impl->BeginGesture(static_cast<ParamID>(paramId));
#else
	(void)paramId;
#endif
}

void Vst3Plugin::OnEndEdit(std::uint32_t paramId) noexcept
{
	PluginCallGuard stateCall(*this);
	if (!stateCall) return;
#ifdef JAMMA_VST3_ENABLED
	if (_impl)
		_impl->EndGesture(static_cast<ParamID>(paramId));
#else
	(void)paramId;
#endif
}

void Vst3Plugin::OnRestartComponent(std::int32_t flags) noexcept
{
#ifdef JAMMA_VST3_ENABLED
	if (!_impl)
		return;

	// Only record what changed; the actual non-RT rebuild happens later on
	// IdleEditor() / PollPendingControllerChanges(). This callback may run on
	// whichever thread the plugin chooses to call it from.
	if (flags & kMidiCCAssignmentChanged)
		_impl->midiMapRebuildRequested.store(true, std::memory_order_release);
	if (flags & kParamTitlesChanged)
		_impl->paramTitlesRebuildRequested.store(true, std::memory_order_release);
	if (flags & kParamValuesChanged)
		_impl->paramValuesRefreshRequested.store(true, std::memory_order_release);
	if (flags & kLatencyChanged)
		_latencyRefreshRequested.store(true, std::memory_order_release);
#else
	(void)flags;
#endif
}

void Vst3Plugin::BeginMidiBlock(std::uint32_t blockStartSample,
	std::uint32_t numSamples) noexcept
{
	_lastMidiBlockProcessed = false;
	PluginCallGuard stateCall(*this, true);
	if (!stateCall) return;
#ifdef JAMMA_VST3_ENABLED
	if (!_impl)
		return;

	// A busy rack can skip the adapter altogether after MIDI staging.
	// Program automation can precede BeginMidiBlock and has no mapped MIDI.
	if (_impl->mappedMidiStaged) _impl->DiscardBlockInputs();
	if (_impl->inputEvents)
		_impl->inputEvents->BeginBlock(blockStartSample, numSamples);

	// Real-time safe: bounded atomic loads/stores only, no allocation.
	_impl->midiMappingMailbox.AdoptPending(_impl->midiMappingAdoptedSlot);
#else
	(void)blockStartSample; (void)numSamples;
#endif
	FlushPendingMidiPanic();
}

void Vst3Plugin::SendMidiEvent(const midi::MidiEvent& event,
	bool isRealtime) noexcept
{
	(void)TrySendMidiEvent(event, isRealtime);
}

bool Vst3Plugin::TrySendMidiEvent(const midi::MidiEvent& event,
	bool isRealtime) noexcept
{
	PluginCallGuard stateCall(*this, true);
	if (!stateCall) return false;
	FlushPendingMidiPanic();
#ifdef JAMMA_VST3_ENABLED
	if (!_impl) return false;

	// Try mapped delivery (CC / channel pressure / pitch bend with an
	// IMidiMapping assignment) as an automation parameter point first. Reuses
	// the exact same block-window classification as the legacy event path
	// (FixedEventList::ComputeBlockPlacement) so the two paths cannot drift.
	Vst3MidiMapping::ControllerValue controllerValue;
	if (_impl->inputParameterChanges && _impl->inputEvents
		&& Vst3MidiMapping::TryClassify(event, controllerValue))
	{
		std::uint32_t mappedParamId = Vst3MidiMapping::NoParamId;
		const auto& table = _impl->midiMappingMailbox.Slot(_impl->midiMappingAdoptedSlot);
		if (Vst3MidiMapping::TryLookup(table, event.Channel(), controllerValue.ControllerNumber, mappedParamId))
		{
			const auto placement = FixedEventList::ComputeBlockPlacement(event,
				_impl->inputEvents->BlockStartSample(),
				_impl->inputEvents->BlockNumSamples(),
				isRealtime);
			if (placement.Accepted)
			{
				int32 queueIndex = -1;
				auto* queue = _impl->inputParameterChanges->addParameterData(static_cast<ParamID>(mappedParamId), queueIndex);
				if (queue)
				{
					int32 pointIndex = -1;
					const bool accepted = queue->addPoint(placement.SampleOffset, static_cast<ParamValue>(controllerValue.NormalizedValue), pointIndex) == kResultOk;
					_impl->mappedMidiStaged |= accepted;
					return accepted;
				}
				// If the fixed parameter queue is full, addParameterData()
				// returns null and the point is silently dropped — consistent
				// with the existing fixed-capacity RT policy elsewhere in this
				// file. Either way, a mapping exists, so never also emit a
				// duplicate legacy CC/pressure/bend event below.
			}
			return false;
		}
	}

	// No mapping (or not a CC/pressure/bend message): preserve the existing
	// legacy MIDI event representation.
	return _impl->inputEvents && _impl->inputEvents->AddMidiEvent(event, isRealtime);
#else
	(void)event; (void)isRealtime;
	return false;
#endif
}

bool Vst3Plugin::OpenEditor(HWND parentHwnd)
{
	PluginCallGuard stateCall(*this);
	if (!stateCall) return false;
#ifdef JAMMA_VST3_ENABLED
	std::lock_guard<std::mutex> pollLock(_controllerPollMutex);
	// Pause real-time audio processing while opening the editor. Some VST3
	// plug-ins (e.g. Valhalla VSTGUI-based plug-ins) deadlock inside
	// IPlugView::attached() if process() runs concurrently because their
	// internal initialization grabs locks shared with the audio path.
	_editorOpening.store(true, std::memory_order_release);
	struct ResetOnExit {
		std::atomic<bool>& flag;
		~ResetOnExit() { flag.store(false, std::memory_order_release); }
	} resetOnExit{ _editorOpening };

	if (!_isLoaded || !_impl || !_impl->controller)
	{
		std::cout << "[Vst3Plugin] OpenEditor failed: loaded=" << _isLoaded
			<< ", hasImpl=" << (_impl ? 1 : 0)
			<< ", hasController=" << ((_impl && _impl->controller) ? 1 : 0)
			<< std::endl;
		return false;
	}

	RefreshControlValues();

	// Connect on the main thread before createView().
	// Some plugins require this to expose the editor, and doing it on the job
	// thread can hang attached().
	if (_impl->ConnectController())
	{
		// Published racks rebuild under the exclusive poll guard.
		_impl->paramTitlesRebuildRequested.store(true, std::memory_order_release);
		_impl->paramValuesRefreshRequested.store(true, std::memory_order_release);
	}
	// Build before createView: MIDI mapping does not depend on editor success.
	if (_impl->midiMapping && !_impl->RebuildMidiControllerMap())
		_impl->midiMapRebuildRequested.store(true, std::memory_order_release);

	IPlugView* rawView = nullptr;
	{
		// createView() and attached() may create or switch a GL context
		// (VSTGUI-based VST3 plugins commonly do). Restore ours afterwards.
		VstGlContextScope glScope;
		rawView = _impl->controller->createView(Steinberg::Vst::ViewType::kEditor);
		if (!rawView)
		{
			std::cout << "[Vst3Plugin] OpenEditor failed: createView returned null" << std::endl;
			return false;
		}

		_impl->plugView = IPtr<IPlugView>(rawView, false);

		if (_impl->plugView->isPlatformTypeSupported(kPlatformTypeHWND) != kResultOk)
		{
			std::cout << "[Vst3Plugin] OpenEditor failed: kPlatformTypeHWND not supported" << std::endl;
			_impl->plugView = nullptr;
			return false;
		}

		_impl->plugFrame->SetHostWindow(parentHwnd);
		_impl->plugView->setFrame(_impl->plugFrame.get());

		const auto attachedResult = _impl->plugView->attached(reinterpret_cast<void*>(parentHwnd), kPlatformTypeHWND);
		if (attachedResult != kResultOk)
		{
			std::cout << "[Vst3Plugin] OpenEditor failed: attached(HWND) failed" << std::endl;
			// Do not leave the frame attached to a view we are about to drop.
			_impl->plugView->setFrame(nullptr);
			_impl->plugView = nullptr;
			return false;
		}
	}

	// Query preferred size
	ViewRect rect{};
	if (_impl->plugView->getSize(&rect) == kResultOk)
	{
		_editorSize = {
			static_cast<unsigned int>(rect.getWidth()),
			static_cast<unsigned int>(rect.getHeight())
		};
	}

	_impl->activeGestureCount = 0;
	_impl->editorWindow.store(parentHwnd);
	std::cout << "[Vst3Plugin] OpenEditor success: size=" << _editorSize.Width << "x" << _editorSize.Height << std::endl;

	return true;
#else
	(void)parentHwnd;
	return false;
#endif
}

void Vst3Plugin::CloseEditor()
{
	PluginCallGuard stateCall(*this);
	if (!stateCall) return;
#ifdef JAMMA_VST3_ENABLED
	_editorOpening.store(true, std::memory_order_release);
	struct ResetOnExit {
		std::atomic<bool>& flag;
		~ResetOnExit() { flag.store(false, std::memory_order_release); }
	} resetOnExit{ _editorOpening };
	std::lock_guard<std::mutex> pollLock(_controllerPollMutex);
	if (_impl && _impl->plugView)
	{
		_impl->editorWindow.store(nullptr);
		// removed() may switch the current GL context; restore ours after.
		VstGlContextScope glScope;
		_impl->plugView->setFrame(nullptr);
		_impl->plugView->removed();
		_impl->plugView = nullptr;
	}
	if (_impl && _impl->plugFrame)
		_impl->plugFrame->SetHostWindow(nullptr);
	_editorSize = { 0, 0 };
#endif
}

utils::Size2d Vst3Plugin::GetEditorSize() const noexcept
{
	return _editorSize;
}

void Vst3Plugin::IdleEditor() noexcept
{
#ifdef JAMMA_VST3_ENABLED
	PollPendingControllerChanges();
#endif
}

void Vst3Plugin::PollPendingControllerChanges() const noexcept
{
#ifdef JAMMA_VST3_ENABLED
	// Controller SDK calls can reenter editor idle.
	if (!_impl || _editorOpening.load(std::memory_order_acquire)) return;
	Impl::ControllerRebuildGuard poll(_impl->controllerPollActive);
	if (!poll) return;
	std::lock_guard<std::mutex> pollLock(_controllerPollMutex);
	{
		PluginCallGuard probe(*this);
		if (!probe) return;
		if (!_latencyRefreshRequested.load(std::memory_order_acquire)
			&& !_impl->midiMapRebuildRequested.load(std::memory_order_acquire)
			&& !_impl->paramTitlesRebuildRequested.load(std::memory_order_acquire)
			&& !_impl->paramValuesRefreshRequested.load(std::memory_order_acquire)) return;
	}
	// Release the reader before trying exclusive entry. A failed acquisition
	// leaves all request flags intact for the next idle; empty polls skip this.
	ExclusivePluginCallGuard stateCall(*this);
	if (!stateCall) return;

	if (_latencyRefreshRequested.exchange(false, std::memory_order_acq_rel) && _impl->processor)
		_latencySamples.store(_midiOnly ? 0 : static_cast<int>(std::min<std::uint32_t>(
			_impl->processor->getLatencySamples(), static_cast<std::uint32_t>(std::numeric_limits<int>::max()))),
			std::memory_order_release);

	if (_impl->midiMapRebuildRequested.exchange(false, std::memory_order_acq_rel))
	{
		// A nested rebuild or a mailbox publish not yet adopted by the audio thread
		// leave the flag set so the next poll retries.
		if (!_impl->RebuildMidiControllerMap())
			_impl->midiMapRebuildRequested.store(true, std::memory_order_release);
	}

	if (_impl->paramTitlesRebuildRequested.exchange(false, std::memory_order_acq_rel))
	{
		// Parameter list/titles changed (e.g. after a program change):
		// rebuild the host-index <-> ParamID maps used by SetParameter/
		// GetParameter/OnControllerEdit.
		if (!_impl->BuildParameterMaps(*this))
			_impl->paramTitlesRebuildRequested.store(true, std::memory_order_release);
		else ControlMapChanged();
	}

	if (_impl->paramValuesRefreshRequested.exchange(false, std::memory_order_acq_rel))
	{
		const_cast<Vst3Plugin*>(this)->RefreshControlValues();
	}
#endif
}

// ---------------------------------------------------------------------------
// State save / restore  (non-RT, job/UI thread only)
// ---------------------------------------------------------------------------
//
// Blob layout: see Vst3StateBlob.h. Restore order follows the VST3 SDK's own
// preset-file container (public.sdk/source/vst/vstpresetfile.cpp):
//   1. IComponent::setState receives the component bytes.
//   2. IEditController::setComponentState receives the SAME component bytes
//      (rewound into a fresh stream — IBStream position is not reset by #1).
//   3. IEditController::setState receives the optional controller-only bytes.
// Callers (Loop/LoopTake/Station via JamFile load) already call SetState only
// on a plugin instance not yet published into its live audio chain, so no
// process() callback can observe the plugin mid-restore. That invariant is a
// precondition here, matching Load/Unload; no lock or deactivate/reactivate
// cycle is added.
// ---------------------------------------------------------------------------

bool Vst3Plugin::HasPendingEditorEdits() const noexcept
{
#ifdef JAMMA_VST3_ENABLED
	return _impl && !IsBypassed() && !_impl->controllerEditQueue.Empty();
#else
	return false;
#endif
}

std::vector<std::uint8_t> Vst3Plugin::GetState() const
{
	BlobSdkCallGuard blobCall(*this);
	if (!blobCall) return {};
#ifdef JAMMA_VST3_ENABLED
	if (!_isLoaded || !_impl || !_impl->component)
		return {};

	MemoryIBStream componentStream;
	const auto stateResult = _impl->component->getState(&componentStream);
	if (stateResult != kResultOk)
	{
		std::cerr << "[ERROR][VST3] requested='" << utils::EncodeUtf8(_requestedModulePath)
			<< "' resolved='" << utils::EncodeUtf8(_resolvedModulePath)
			<< "' stage=GetState/IComponent::getState sdk-result=" << stateResult << "; plugin state unavailable" << std::endl;
		return {};
	}

	std::vector<std::uint8_t> controllerState;
	if (_impl->controller)
	{
		MemoryIBStream controllerStream;
		// kNotImplemented (or any other failure) means "no controller blob",
		// not a fatal error — the component state above is still valid.
		if (_impl->controller->getState(&controllerStream) == kResultOk)
			controllerState = controllerStream.Data();
	}

	return Vst3StateBlob::Frame(componentStream.Data(), controllerState);
#else
	return {};
#endif
}

void Vst3Plugin::SetState(const std::vector<std::uint8_t>& blob)
{
	TrySetState(blob);
}

bool Vst3Plugin::TrySetState(const std::vector<std::uint8_t>& blob)
{
	BlobSdkCallGuard blobCall(*this);
	if (!blobCall) return false;
#ifdef JAMMA_VST3_ENABLED
	if (blob.empty() || !_isLoaded || !_impl || !_impl->component)
		return false;

	// Exclusive live restore (or unpublished startup): producers and consumer
	// cannot touch this queue here. Discard editor edits predating the blob.
	_impl->controllerEditQueue.Clear();
	_impl->lostEditorPoint = false;
	_impl->editorStaged = false;
	if (_impl->inputParameterChanges) _impl->inputParameterChanges->BeginBlock();
	Vst3StateBlob::ParsedState parsed;
	if (!Vst3StateBlob::TryParse(blob, parsed))
	{
		std::cerr << "[ERROR][VST3] requested=\"" << utils::EncodeUtf8(_requestedModulePath) << "\" resolved=\"" << utils::EncodeUtf8(_resolvedModulePath) << "\" [Vst3Plugin] SetState: malformed or unrecognised state blob" << std::endl;
		return false;
	}

	MemoryIBStream componentStream(parsed.ComponentState.data(), parsed.ComponentState.size());
	if (_impl->component->setState(&componentStream) != kResultOk)
	{
		std::cerr << "[ERROR][VST3] requested=\"" << utils::EncodeUtf8(_requestedModulePath) << "\" resolved=\"" << utils::EncodeUtf8(_resolvedModulePath) << "\" [Vst3Plugin] SetState: IComponent::setState failed" << std::endl;
		return false; // Do not touch the controller with an unrestored component.
	}

	_latencyRefreshRequested.store(true, std::memory_order_release);
	if (!_impl->controller && !parsed.ControllerState.empty()) return false;
	bool restored = true;
	if (_impl->controller)
	{
		MemoryIBStream componentStreamForController(parsed.ComponentState.data(), parsed.ComponentState.size());
		// The controller may decline the optional mirror of component-owned state.
		if (_impl->controller->setComponentState(&componentStreamForController) != kResultOk)
			std::cerr << "[ERROR][VST3] requested=\"" << utils::EncodeUtf8(_requestedModulePath) << "\" resolved=\"" << utils::EncodeUtf8(_resolvedModulePath) << "\" [Vst3Plugin] SetState: IEditController::setComponentState failed" << std::endl;

		if (!parsed.ControllerState.empty())
		{
			MemoryIBStream controllerStream(parsed.ControllerState.data(), parsed.ControllerState.size());
			if (_impl->controller->setState(&controllerStream) != kResultOk)
			{
				restored = false;
				std::cerr << "[ERROR][VST3] requested=\"" << utils::EncodeUtf8(_requestedModulePath) << "\" resolved=\"" << utils::EncodeUtf8(_resolvedModulePath) << "\" [Vst3Plugin] SetState: IEditController::setState failed" << std::endl;
			}
		}

		// Restored programs may change parameter IDs or MIDI-CC assignments.
		// Ask the UI owner to read the restored values after rebuilding.
		_impl->paramValuesRefreshRequested.store(true, std::memory_order_release);
		if (!_impl->BuildParameterMaps(*this))
			_impl->paramTitlesRebuildRequested.store(true, std::memory_order_release);
		else ControlMapChanged();
		if (_impl->midiMapping)
		{
			if (!_impl->RebuildMidiControllerMap())
				_impl->midiMapRebuildRequested.store(true, std::memory_order_release);
		}
	}
	return restored;
#else
	(void)blob;
	return false;
#endif
}

std::mutex& vst::Vst3Plugin::_UiDestroyQueueMutex() noexcept
{
	static std::mutex m;
	return m;
}

std::vector<std::shared_ptr<vst::IVstPlugin>>& vst::Vst3Plugin::_UiDestroyQueue()
{
	static std::vector<std::shared_ptr<vst::IVstPlugin>> q;
	return q;
}

void vst::QueueForUiThreadDestroy(std::shared_ptr<vst::IVstPlugin> plugin)
{
	if (!plugin)
		return;

	std::lock_guard<std::mutex> lock(Vst3Plugin::_UiDestroyQueueMutex());
	auto& queue = Vst3Plugin::_UiDestroyQueue();
	if (std::find(queue.begin(), queue.end(), plugin) == queue.end()) queue.push_back(std::move(plugin));
}

std::size_t vst::DrainUiThreadDestroyQueue() noexcept
{
	std::vector<std::shared_ptr<vst::IVstPlugin>> drained;
	{
		std::lock_guard<std::mutex> lock(Vst3Plugin::_UiDestroyQueueMutex());
		auto& queued = Vst3Plugin::_UiDestroyQueue();
		// Audio leases, release recovery and native editors may still pin a
		// removed processor. Keep the queue's reference until it is the last one,
		// so its SDK destructor always runs here on the window thread.
		for (auto entry = queued.begin(); entry != queued.end();)
			if (entry->use_count() == 1u)
			{
				drained.push_back(std::move(*entry));
				entry = queued.erase(entry);
			}
			else ++entry;
	}
	const std::size_t count = drained.size();
	// drained destructs here on the UI thread, running ~Vst3Plugin → Unload →
	// IComponent::terminate() and FreeLibrary on the correct thread.
	return count;
}

std::shared_ptr<vst::IVstPlugin> vst::MakePluginForPath(const std::wstring& path)
{
	// Determine type from file extension: .dll -> VST2, anything else -> VST3.
	const auto dotPos = path.rfind(L'.');
	if (dotPos != std::wstring::npos)
	{
		std::wstring ext = path.substr(dotPos);
		// Lowercase comparison
		for (auto& c : ext) c = static_cast<wchar_t>(std::towlower(c));
		if (ext == L".dll")
			return std::make_shared<vst::Vst2Plugin>();
	}
	return std::make_shared<vst::Vst3Plugin>();
}

void Vst3Plugin::SendMidiPanicImmediately() noexcept
{
#ifdef JAMMA_VST3_ENABLED
	if (!_impl || !_impl->inputEvents) return;
	const auto start = _impl->inputEvents->BlockStartSample();
	const auto count = _impl->inputEvents->BlockNumSamples();
	if (count == 0u) { RequestMidiPanic(); return; }
	for (std::uint8_t channel = 0; channel < 16; ++channel)
		_impl->inputEvents->AddMidiEvent({start, static_cast<std::uint8_t>(0xb0u | channel), 123, 0}, true, true);
#endif
}

void Vst3Plugin::RefreshControlValues()
{
#ifdef JAMMA_VST3_ENABLED
	if (!_impl || !_impl->controller) return;
	for (const auto id : _impl->hostIndexToParamId)
		ObserveParameter(id, static_cast<float>(_impl->controller->getParamNormalized(id)), false);
#endif
}

std::string Vst3Plugin::ProgramClass() const
{
	return "vst3/" + _componentId;
}

void Vst3Plugin::RefreshControlValue(std::uint32_t id)
{
#ifdef JAMMA_VST3_ENABLED
	if (_impl && _impl->controller) ObserveParameter(id, static_cast<float>(_impl->controller->getParamNormalized(id)), false);
#endif
}
