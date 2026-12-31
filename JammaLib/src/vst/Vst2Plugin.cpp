#include "../utils/StringUtils.h"
///////////////////////////////////////////////////////////
//
// Author 2024 Matt Jones
// Subject to the MIT license, see LICENSE file.
//
///////////////////////////////////////////////////////////

#include "Vst2Plugin.h"
#include "../midi/MidiBlockTiming.h"
#include <algorithm>
#include <cstring>
#include <float.h>
#include <iostream>
#include "../graphics/VstEditorWindow.h"

using namespace vst;

Vst2Plugin::Vst2Plugin() :
#ifdef JAMMA_VST2_ENABLED
	_effect(nullptr),
	_midiEvents(),
	_midiEventBlock{},
	_midiBlockStartSample(0u),
	_midiBlockNumSamples(0u),
#endif
	_moduleHandle(nullptr),
	_sampleRate(44100.0f),
	_blockSize(512u),
	_sampleFramePosition(0),
	_isLoaded(false),
	_isActivated(false),
	_audioThreadId(0),
	_name(),
	_isBypassed(false),
	_editorSize({ 0, 0 }),
	_editorParentHwnd(nullptr),
	_isEditorOpen(false),
	_inputChannelPtrs(),
	_outputChannelPtrs(),
	_inputScratchStorage(),
	_outputScratchStorage(),
	_inputChannels(0),
	_outputChannels(0),
	_requestedChannels(1)
{
}

Vst2Plugin::~Vst2Plugin()
{
	Unload();
}

bool Vst2Plugin::PreInit(const std::wstring& path)
{
#ifdef JAMMA_VST2_ENABLED
	if (_moduleHandle)
		return true; // Already pre-initialised

	_moduleHandle = LoadLibraryW(path.c_str());
	if (!_moduleHandle)
	{
		const auto windowsError = GetLastError();
		std::cerr << "[ERROR][VST2] stage=PreInit/LoadLibraryW requested=\"" << utils::EncodeUtf8(path) << "\" windows-error=" << windowsError << std::endl;
		return false;
	}

	// Instantiate the AEffect and run effOpen HERE, on the UI thread. minihost
	// calls VSTPluginMain()/effOpen and effEditOpen on the same (main) thread.
	// Several plugins (e.g. NI) bind their GUI/idle dispatch to the thread that
	// instantiated the effect; if effOpen runs on the job thread and effEditOpen
	// on the UI thread, the editor paints once then freezes and ignores input.
	// Doing it in PreInit keeps both on the UI thread.
	if (!_InstantiateEffect(path))
	{
		FreeLibrary(_moduleHandle);
		_moduleHandle = nullptr;
		return false;
	}

	return true;
#else
	(void)path;
	return false;
#endif
}

bool Vst2Plugin::_InstantiateEffect(const std::wstring& path)
{
#ifdef JAMMA_VST2_ENABLED
	(void)path;

	if (_effect)
		return true; // Already instantiated

	// This runs on Jamma's UI thread, which also owns the OpenGL render
	// context. Some plugins (e.g. Battery 4) make their own GL context current
	// during VSTPluginMain()/effOpen and never restore ours, which leaves our
	// framebuffer incomplete and the whole app paints white. The scope guard
	// snapshots our GL context now and restores it when this function returns.
	VstGlContextScope glScope;

	// Locate and call the plugin entry-point to obtain the AEffect.
	auto mainProc = reinterpret_cast<AEffect* (*)(audioMasterCallback)>(
		GetProcAddress(_moduleHandle, "VSTPluginMain"));
	if (!mainProc)
		mainProc = reinterpret_cast<AEffect* (*)(audioMasterCallback)>(
			GetProcAddress(_moduleHandle, "main"));

	if (!mainProc)
	{
		const auto windowsError = GetLastError();
		std::cerr << "[ERROR][VST2] requested='" << utils::EncodeUtf8(path)
			<< "' stage=InstantiateEffect/GetProcAddress windows-error=" << windowsError << "; no VST2 entry-point found" << std::endl;
		return false;
	}

	_effect = mainProc(Vst2Plugin::HostCallback);
	return _OpenEffect(path);
#else
	(void)path;
	return false;
#endif
}

#ifdef JAMMA_VST2_ENABLED
bool Vst2Plugin::_OpenEffect(const std::wstring& path)
{
	if (!_effect || (_effect->magic != kEffectMagic) || !_effect->dispatcher)
	{
		std::cerr << "[ERROR][VST2] requested='" << utils::EncodeUtf8(path)
			<< "' stage=InstantiateEffect/VSTPluginMain returned null or wrong magic; plugin skipped" << std::endl;
		_effect = nullptr;
		return false;
	}

	// The plugin may call back into HostCallback during this bootstrap sequence.
	// Keep resvd2 null until construction dispatches are finished, then wire it.
	_effect->resvd2 = 0;

	_effect->dispatcher(_effect, effIdentify, 0, 0, nullptr, 0.0f);
	_effect->dispatcher(_effect, effSetSampleRate, 0, 0, nullptr, _sampleRate);
	_effect->dispatcher(_effect, effSetBlockSize, 0,
		static_cast<VstIntPtr>(_blockSize), nullptr, 0.0f);

	// Open the effect. Audio configuration (sample rate, block size, resume)
	// is deferred to Load() once the host format is known.
	_effect->dispatcher(_effect, effOpen, 0, 0, nullptr, 0.0f);

	if (_effect->numInputs < 0 || _effect->numOutputs < 0)
	{
		std::cerr << "[ERROR][VST2] requested='" << utils::EncodeUtf8(path)
			<< "' stage=OpenEffect/audio-compatibility inputs=" << _effect->numInputs
			<< " outputs=" << _effect->numOutputs
			<< "; invalid negative audio channel count; plugin skipped" << std::endl;
		_effect->dispatcher(_effect, effClose, 0, 0, nullptr, 0.0f);
		_effect = nullptr;
		return false;
	}

	char sendEvents[] = "sendVstEvents";
	char sendMidi[] = "sendVstMidiEvent";
	const auto sendsEvents = _effect->dispatcher(_effect, effCanDo, 0, 0, sendEvents, 0.0f);
	const auto sendsMidi = _effect->dispatcher(_effect, effCanDo, 0, 0, sendMidi, 0.0f);
	_midiOutput.store(sendsEvents > 0 || sendsMidi > 0, std::memory_order_relaxed);
	_midiOnly = _effect->numInputs == 0 && _effect->numOutputs == 0 && HasMidiOutput();
	_audioProcessingSupported = _effect->processReplacing && (_effect->numOutputs > 0 || _midiOnly);
	if (!_audioProcessingSupported)
		std::clog << "[VST2] requested='" << utils::EncodeUtf8(path)
			<< "' stage=OpenEffect/audio-compatibility inputs=" << _effect->numInputs
			<< " outputs=" << _effect->numOutputs
			<< " float-replacing=" << (_effect->processReplacing != nullptr)
			<< "; loaded in enforced bypass (unsupported rack audio shape)" << std::endl;

	// Query name after effOpen.
	{
		char effectName[64] = {};
		if (_effect->dispatcher(_effect, effGetEffectName, 0, 0, effectName, 0.0f) != 0)
			_name = effectName;
		if (_name.empty())
		{
			char vendorName[64] = {};
			_effect->dispatcher(_effect, effGetVendorString, 0, 0, vendorName, 0.0f);
			_name = vendorName;
		}
		if (_name.empty())
			_name = "(unknown vst2)";
	}

	if (!_audioProcessingSupported)
	{
		_effect->resvd2 = reinterpret_cast<VstIntPtr>(this);
		return true;
	}

	_preparedInputs = _effect->numInputs;
	_outputChannels = (std::max)(1, static_cast<int32_t>(_effect->numOutputs));
	_inputChannels = (std::max)(_preparedInputs, _outputChannels);

	// Pre-allocate channel pointer arrays and scratch buffers so ProcessBlock
	// never touches the heap.
	_inputScratchStorage.assign(
		static_cast<size_t>(_inputChannels) * constants::MaxBlockSize, 0.0f);
	_outputScratchStorage.assign(
		static_cast<size_t>(_outputChannels) * constants::MaxBlockSize, 0.0f);

	_inputChannelPtrs.resize(static_cast<size_t>(_inputChannels));
	_outputChannelPtrs.resize(static_cast<size_t>(_outputChannels));

	for (int32_t c = 0; c < _inputChannels; ++c)
		_inputChannelPtrs[static_cast<size_t>(c)] =
			_inputScratchStorage.data() + static_cast<size_t>(c) * constants::MaxBlockSize;

	for (int32_t c = 0; c < _outputChannels; ++c)
		_outputChannelPtrs[static_cast<size_t>(c)] =
			_outputScratchStorage.data() + static_cast<size_t>(c) * constants::MaxBlockSize;

	_declaredInputs.store(_preparedInputs, std::memory_order_release);
	// Host-owned callback pointer; plugins retain effect->user for their state.
	_effect->resvd2 = reinterpret_cast<VstIntPtr>(this);
	return true;
}

bool Vst2Plugin::_PublishAudioConfiguration(const AEffect& effect) noexcept
{
	if (!_audioProcessingSupported) return false;
	const auto inputs = effect.numInputs;
	const auto outputs = _midiOnly ? 0 : _outputChannels;
	const bool fits = inputs >= 0 && inputs <= _preparedInputs && effect.numOutputs == outputs;
	// The plug-in owns its SDK fields. Copy delay at lifecycle boundaries
	// and on the notifying thread, so audio admission only reads host state.
	if (fits) _latencySamples.store(_midiOnly ? 0 : (std::max)(-1, static_cast<int>(effect.initialDelay)),
		std::memory_order_release);
	_declaredInputs.store(fits ? inputs : -1, std::memory_order_release);
	return fits;
}
#endif

bool Vst2Plugin::Load(const std::wstring& path,
	float sampleRate,
	unsigned int blockSize,
	unsigned int numChannels,
	HostedLayoutMode /*layoutMode*/)
{
#ifdef JAMMA_VST2_ENABLED
	if (_isLoaded)
		Unload();

	_requestedChannels = static_cast<int32_t>((std::max)(1u, numChannels));
	_sampleRate = sampleRate;
	_blockSize = blockSize;
	_sampleFramePosition.store(0, std::memory_order_relaxed);

	// 1. Load the DLL if PreInit() hasn't done so already.
	if (!_moduleHandle)
	{
		_moduleHandle = LoadLibraryW(path.c_str());
		if (!_moduleHandle)
		{
			const auto windowsError = GetLastError();
			std::cerr << "[ERROR][VST2] stage=Load/LoadLibraryW requested=\"" << utils::EncodeUtf8(path) << "\" windows-error=" << windowsError << std::endl;
			return false;
		}
	}

	// 2. Instantiate + effOpen. PreInit() normally does this on the UI thread so
	//    the editor (effEditOpen on the UI thread) shares the effect's thread.
	//    Only instantiate here as a fallback if PreInit() was skipped — note
	//    this fallback path runs on the job thread, so editor repaint/input may
	//    misbehave for plugins that bind GUI dispatch to the instantiating
	//    thread. PreInit() is the supported path.
	if (!_effect)
	{
		std::cerr << "[Vst2Plugin] Load: no pre-instantiated effect — instantiating on job thread (fallback)" << std::endl;
		if (!_InstantiateEffect(path))
		{
			FreeLibrary(_moduleHandle);
			_moduleHandle = nullptr;
			return false;
		}
	}

	_role = !_midiOnly && (_effect->flags & effFlagsIsSynth) != 0 ? RenderRole::Instrument : RenderRole::Effect;
	if (!_audioProcessingSupported)
	{
		_midiInput = {};
		_isLoaded = true;
		return true;
	}

	// 3. Configure for the host audio format (safe off the editor thread).
	_effect->dispatcher(_effect, effSetSampleRate, 0, 0, nullptr, sampleRate);
	_effect->dispatcher(_effect, effSetBlockSize, 0,
		static_cast<VstIntPtr>(blockSize), nullptr, 0.0f);
	_effect->dispatcher(_effect, effSetProgram, 0, 0, nullptr, 0.0f);
	_effect->dispatcher(_effect, effGetPlugCategory, 0, 0, nullptr, 0.0f);

	{
		static const char kReceiveVstEvents[] = "receiveVstEvents";
		static const char kReceiveVstMidiEvent[] = "receiveVstMidiEvent";
		const auto receivesEvents = _effect->dispatcher(_effect, effCanDo, 0, 0,
			const_cast<char*>(kReceiveVstEvents), 0.0f);
		const auto receivesMidi = _effect->dispatcher(_effect, effCanDo, 0, 0,
			const_cast<char*>(kReceiveVstMidiEvent), 0.0f);
		_role = !_midiOnly && (_effect->flags & effFlagsIsSynth) != 0 ? RenderRole::Instrument : RenderRole::Effect;
		const bool accepts = receivesEvents > 0 || receivesMidi > 0 || _role == RenderRole::Instrument;
		_midiInput = { accepts, accepts, receivesEvents != 0 || receivesMidi != 0 || accepts };
	}

	for (int32_t input = 0; input < _effect->numInputs; ++input)
		_effect->dispatcher(_effect, effConnectInput, input, input < _requestedChannels ? 1 : 0, nullptr, 0.0f);

	for (int32_t output = 0; output < _effect->numOutputs; ++output)
		_effect->dispatcher(_effect, effConnectOutput, output, 1, nullptr, 0.0f);

	VstSpeakerArrangement mono = {};
	mono.type = kSpeakerArrMono;
	mono.numChannels = 1;
	mono.speakers[0].type = kSpeakerM;

	VstSpeakerArrangement stereo = {};
	stereo.type = kSpeakerArrStereo;
	stereo.numChannels = 2;
	stereo.speakers[0].type = kSpeakerL;
	stereo.speakers[1].type = kSpeakerR;

	auto* in = (_effect->numInputs == 1) ? &mono
		: (_effect->numInputs == 2) ? &stereo : nullptr;
	auto* out = (_effect->numOutputs == 1) ? &mono
		: (_effect->numOutputs == 2) ? &stereo : nullptr;
	if (in && out)
		_effect->dispatcher(_effect, effSetSpeakerArrangement, 0,
			reinterpret_cast<VstIntPtr>(in), out, 0.0f);

	if ((_effect->flags & effFlagsCanDoubleReplacing) != 0)
	{
		_effect->dispatcher(_effect, effSetProcessPrecision, 0,
			static_cast<VstIntPtr>(kVstProcessPrecision32), nullptr, 0.0f);
	}

	_controlNames.clear();
	if (_effect->getParameter && _effect->setParameter && _effect->numParams > 0 && _effect->numParams <= 65536)
	{
		_controlNames.resize(_effect->numParams);
		for (int index = 0; index < _effect->numParams; ++index)
		{
			if (!_effect->dispatcher(_effect, effCanBeAutomated, index, 0, nullptr, 0.f)) continue;
			char label[256]{};
			_effect->dispatcher(_effect, effGetParamName, index, 0, label, 0.f);
			label[255] = 0;
			_controlNames[index] = label;
		}
	}
	PrepareControlValues(_controlNames.size());

	// 4. Start the effect (resume).
	_effect->dispatcher(_effect, effMainsChanged, 0, 1, nullptr, 0.0f);
	_effect->dispatcher(_effect, effStartProcess, 0, 0, nullptr, 0.0f);
	_PublishAudioConfiguration(*_effect);
	_isActivated.store(true, std::memory_order_release);

	_isLoaded = true;
	return true;
#else
	(void)path; (void)sampleRate; (void)blockSize; (void)numChannels;
	std::cerr << "[Vst2Plugin] VST2 support not compiled in (define JAMMA_VST2_ENABLED)" << std::endl;
	return false;
#endif
}

bool Vst2Plugin::ReconfigureAudioFormat(float sampleRate, unsigned int blockSize)
{
	if (!_isLoaded || !_effect || !_audioProcessingSupported) return true;
	_effect->dispatcher(_effect, effStopProcess, 0, 0, nullptr, 0.0f);
	_effect->dispatcher(_effect, effMainsChanged, 0, 0, nullptr, 0.0f);
	_sampleRate = sampleRate;
	_blockSize = blockSize;
	_effect->dispatcher(_effect, effSetSampleRate, 0, 0, nullptr, sampleRate);
	_effect->dispatcher(_effect, effSetBlockSize, 0, static_cast<VstIntPtr>(blockSize), nullptr, 0.0f);
	_effect->dispatcher(_effect, effMainsChanged, 0, 1, nullptr, 0.0f);
	_effect->dispatcher(_effect, effStartProcess, 0, 0, nullptr, 0.0f);
	_PublishAudioConfiguration(*_effect);
	return true;
}

void Vst2Plugin::Unload()
{
#ifdef JAMMA_VST2_ENABLED
	CloseEditor();

	if (_isActivated.exchange(false, std::memory_order_acq_rel))
	{
		if (_effect)
		{
			_effect->dispatcher(_effect, effStopProcess, 0, 0, nullptr, 0.0f);
			_effect->dispatcher(_effect, effMainsChanged, 0, 0, nullptr, 0.0f);
		}
	}

	// Null out pointers before clearing storage so any concurrent
	// ProcessBlock (guarded by _isActivated) cannot chase stale pointers.
	_inputChannelPtrs.clear();
	_outputChannelPtrs.clear();
	_inputScratchStorage.clear();
	_outputScratchStorage.clear();

	if (_effect)
	{
		_effect->resvd2 = 0;
		_effect->dispatcher(_effect, effClose, 0, 0, nullptr, 0.0f);
		_effect = nullptr;
	}

	if (_moduleHandle)
	{
		FreeLibrary(_moduleHandle);
		_moduleHandle = nullptr;
	}
#endif
	_controlNames.clear();
	PrepareControlValues(std::size_t{0});

	_isLoaded = false;
	_audioProcessingSupported = true;
	_midiOnly = false;
	_midiOutput.store(false, std::memory_order_relaxed);
	_name.clear();
	_editorSize = { 0, 0 };
	_editorParentHwnd.store(nullptr, std::memory_order_release);
	_isEditorOpen.store(false, std::memory_order_release);
	_inputChannels = 0;
	_outputChannels = 0;
	_preparedInputs = 0;
	_declaredInputs.store(-1, std::memory_order_release);
	_latencySamples.store(0, std::memory_order_release);
}

void Vst2Plugin::ProcessBlock(float* monoBuf, int32_t numSamples) noexcept
{
	float* buffers[] = { monoBuf };
	_ProcessAudioBlock(buffers, 1, numSamples, BlockLayout::Mono);
}

void Vst2Plugin::ProcessBlockStereo(float* leftBuf, float* rightBuf, int32_t numSamples) noexcept
{
	float* buffers[] = { leftBuf, rightBuf };
	_ProcessAudioBlock(buffers, 2, numSamples, BlockLayout::Stereo);
}

bool Vst2Plugin::ResolveControl(std::uint32_t id, unsigned int& index) const noexcept
{
	index = id;
	return id < _controlNames.size() && !_controlNames[id].empty();
}

std::optional<IVstPlugin::Control> Vst2Plugin::Describe(std::uint32_t id) const
{
#ifdef JAMMA_VST2_ENABLED
	PluginCallGuard guard(*this);
	unsigned int index = 0;
	if (guard && _effect && ResolveControl(id, index))
		return Control{id, _controlNames[id], "vst2/" + std::to_string(_effect->uniqueID) + "/" + std::to_string(_effect->numParams)};
#endif
	return {};
}

bool Vst2Plugin::StereoEffect() const noexcept
{
#ifdef JAMMA_VST2_ENABLED
	return Role() == RenderRole::Effect && _requestedChannels >= 2 && _outputChannels == 2 &&
		_declaredInputs.load(std::memory_order_acquire) >= 2;
#else
	return false;
#endif
}

void Vst2Plugin::ProcessBlockMulti(float* const* channelBufs, int32_t numChannels, int32_t numSamples) noexcept
{
	_ProcessAudioBlock(channelBufs, numChannels, numSamples, BlockLayout::Multi);
}

void Vst2Plugin::_ProcessAudioBlock(float* const* buffers, int32_t channels,
	int32_t samples, BlockLayout layout) noexcept
{
	_lastMidiBlockProcessed = false;
	PluginCallGuard stateCall(*this, true);
	if (!stateCall) return;
	FlushPendingMidiPanic();
#ifdef JAMMA_VST2_ENABLED
	_audioThreadId.store(GetCurrentThreadId(), std::memory_order_relaxed);

	if (!_isLoaded || !_isActivated.load(std::memory_order_acquire)
		|| IsBypassed() || !_effect || !_effect->processReplacing || !buffers)
		return;

	if (samples <= 0 || static_cast<unsigned int>(samples) > constants::MaxBlockSize)
		return;
	if (layout == BlockLayout::Multi && (channels <= 0 || channels < _requestedChannels))
		return;
	if (_inputChannelPtrs.empty() || _outputChannelPtrs.empty())
		return;
	const auto inputs = _declaredInputs.load(std::memory_order_acquire);
	if (inputs < 0) return;

	if (layout == BlockLayout::Stereo && (_midiOnly || _inputChannels < 2 || _outputChannels != 2))
	{
		// The fallback uses the left input once. A MIDI-only processor leaves both audio channels intact.
		const bool copyToRight = !_midiOnly;
		ProcessBlock(buffers[0], samples);
		if (copyToRight && _lastMidiBlockProcessed)
			std::copy(buffers[0], buffers[0] + samples, buffers[1]);
		return;
	}

	const bool mono = layout == BlockLayout::Mono;
	if (mono)
	{
		// A mono source may feed both main stereo inputs, but auxiliary
		// pins on a stereo effect remain disconnected and silent.
		const auto mainInputs = _outputChannels == 2 ? std::min(2, _inputChannels) : _inputChannels;
		CopyMonoToInputBuffers(buffers[0], samples, mainInputs, _inputChannelPtrs.data());
		for (auto channel = mainInputs; channel < _inputChannels; ++channel)
			std::fill_n(_inputChannelPtrs[channel], samples, 0.f);
	}
	else
		CopyMultiToInputBuffers(buffers, channels, samples, _inputChannelPtrs.data(), _inputChannels);

	for (int32_t channel = 0; channel < _outputChannels; ++channel)
		std::fill_n(_outputChannelPtrs[static_cast<std::size_t>(channel)], samples, 0.0f);

	_clearfp();
	const bool processed = ProcessReplacing(samples, inputs);
	_midiEvents.Clear();
	_midiEventBlock.numEvents = 0;
	_sampleFramePosition.fetch_add(samples, std::memory_order_relaxed);
	if (!processed || _declaredInputs.load(std::memory_order_acquire) != inputs) return;
	_lastMidiBlockProcessed = true;

	if (_midiOnly) return;
	if (mono)
		FoldOutputToMono(_outputChannelPtrs.data(), _outputChannels, samples, buffers[0]);
	else
		CopyOutputToMulti(_outputChannelPtrs.data(), _outputChannels, samples, buffers, channels);
#else
	(void)buffers; (void)channels; (void)samples; (void)layout;
#endif
}

void Vst2Plugin::SetParameter(unsigned int index, float value) noexcept
{
	ApplyParameter(index, value, true);
}

void Vst2Plugin::SetPlaybackParameter(unsigned int index, float value) noexcept
{
	ApplyParameter(index, value, false);
}

void Vst2Plugin::ApplyParameter(unsigned int index, float value, bool deliberate) noexcept
{
	PluginCallGuard stateCall(*this);
	if (!stateCall) return;
#ifdef JAMMA_VST2_ENABLED
	if (_effect && _effect->setParameter)
	{
		ObserveParameter(index, value, deliberate);
		_effect->setParameter(_effect, static_cast<VstInt32>(index), value);
	}
#else
	(void)index; (void)value;
#endif
}

float Vst2Plugin::GetParameter(unsigned int index) const noexcept
{
	PluginCallGuard stateCall(*this);
	if (!stateCall) return 0.0f;
#ifdef JAMMA_VST2_ENABLED
	if (_effect && _effect->getParameter)
		return _effect->getParameter(_effect, static_cast<VstInt32>(index));
#else
	(void)index;
#endif
	return 0.0f;
}

void Vst2Plugin::BeginMidiBlock(std::uint32_t blockStartSample,
	std::uint32_t numSamples) noexcept
{
	_lastMidiBlockProcessed = false;
	PluginCallGuard stateCall(*this, true);
	if (!stateCall) return;
#ifdef JAMMA_VST2_ENABLED
	_midiBlockStartSample = blockStartSample;
	_midiBlockNumSamples = numSamples;
	_midiEvents.Clear();
	_midiEventBlock.numEvents = 0;
	_midiEventBlock.reserved = 0;
#else
	(void)blockStartSample; (void)numSamples;
#endif
	FlushPendingMidiPanic();
}

void Vst2Plugin::UpdateHostTime(const HostTimeState& state) noexcept
{
	PluginCallGuard stateCall(*this);
	if (!stateCall) return;
	_hostTime = state;
}

void Vst2Plugin::SendMidiEvent(const midi::MidiEvent& event,
	bool isRealtime) noexcept
{
	(void)TrySendMidiEvent(event, isRealtime);
}

bool Vst2Plugin::TrySendMidiEvent(const midi::MidiEvent& event,
	bool isRealtime) noexcept
{
	PluginCallGuard stateCall(*this, true);
	if (!stateCall) return false;
	FlushPendingMidiPanic();
#ifdef JAMMA_VST2_ENABLED
	if (!_audioProcessingSupported || 0u == _midiBlockNumSamples) return false;
	const auto position = midi::ClassifyMidiSampleInBlock(event.sampleOffset,
		_midiBlockStartSample, _midiBlockNumSamples);
	const bool inWindow = position == midi::MidiBlockSamplePosition::Due;
	if (!inWindow && !isRealtime) return false;
	// Keep capacity for releases without evicting an already accepted attack.
	constexpr auto ReservedReleases = 64u;
	if (_midiEvents.NormalCount() >= MaxMidiEventsPerBlock
		|| (!event.IsNoteOff() && _midiEvents.NormalCount() >= MaxMidiEventsPerBlock - ReservedReleases))
		return false;

	VstMidiEvent midiEvent{};
	midiEvent.type = kVstMidiType;
	midiEvent.byteSize = sizeof(VstMidiEvent);
	{
		const auto sampleDelta = static_cast<int64_t>(midi::MidiSampleDelta(event.sampleOffset,
			_midiBlockStartSample));
		const auto maxDelta = (_midiBlockNumSamples > 0u)
			? static_cast<int64_t>(_midiBlockNumSamples - 1u)
			: 0;
		auto clampedDelta = sampleDelta;
		if (clampedDelta < 0)
			clampedDelta = 0;
		if (clampedDelta > maxDelta)
			clampedDelta = maxDelta;
		midiEvent.deltaFrames = static_cast<VstInt32>(clampedDelta);
	}
	midiEvent.flags = 0;
	midiEvent.midiData[0] = static_cast<char>(event.status);
	midiEvent.midiData[1] = static_cast<char>(event.data1);
	midiEvent.midiData[2] = static_cast<char>(event.data2);
	midiEvent.midiData[3] = 0;

	if (!_midiEvents.Append(midiEvent)) return false;
	_midiEventBlock.numEvents = static_cast<VstInt32>(_midiEvents.Count());
	return true;
#else
	(void)event; (void)isRealtime;
	return false;
#endif
}

#ifdef JAMMA_VST2_ENABLED
bool Vst2Plugin::ProcessReplacing(int32_t numSamples, int32_t inputs) noexcept
{
	BeginGeneratedMidi();
	_captureMidiSamples = numSamples;
	DispatchPendingMidiEvents();
	// effProcessEvents may synchronously notify a new pin layout.
	if (_declaredInputs.load(std::memory_order_acquire) != inputs)
	{
		_captureMidiSamples = 0;
		return false;
	}
	_effect->processReplacing(_effect,
		_midiOnly ? nullptr : _inputChannelPtrs.data(),
		_midiOnly ? nullptr : _outputChannelPtrs.data(), numSamples);
	_captureMidiSamples = 0;
	return true;
}

VstIntPtr Vst2Plugin::CapturePluginMidi(const VstEvents* events) noexcept
{
	// VST2 callbacks may also originate from the UI or a plugin worker.
	if (!events || GetCurrentThreadId() != _audioThreadId.load(std::memory_order_relaxed)
		|| _captureMidiSamples <= 0) return 0;
	const auto count = (std::min)(events->numEvents, static_cast<VstInt32>(MaxMidiEventsPerBlock));
	const auto* eventPointers = reinterpret_cast<VstEvent* const*>(
		reinterpret_cast<const char*>(events) + offsetof(VstEvents, events));
	bool captured = false;
	for (VstInt32 index = 0; index < count; ++index)
	{
		const auto* event = eventPointers[index];
		if (!event || event->type != kVstMidiType || event->byteSize < 24
			|| event->deltaFrames < 0 || event->deltaFrames >= _captureMidiSamples) continue;
		const auto& raw = *reinterpret_cast<const VstMidiEvent*>(event);
		const auto status = static_cast<std::uint8_t>(raw.midiData[0]);
		if (status < 0x80 || status >= 0xF0) continue;
		captured |= CaptureGeneratedMidi({static_cast<std::uint32_t>(raw.deltaFrames), status,
			static_cast<std::uint8_t>(raw.midiData[1] & 0x7f),
			static_cast<std::uint8_t>(raw.midiData[2] & 0x7f)});
	}
	if (events->numEvents > count) MarkGeneratedMidiOverflow();
	if (captured) _midiOutput.store(true, std::memory_order_relaxed);
	return captured ? 1 : 0;
}

void Vst2Plugin::DispatchPendingMidiEvents() noexcept
{
	if (!_audioProcessingSupported || _midiEvents.Count() == 0u || !_effect)
		return;

	_midiEvents.SortByOffset([](const VstMidiEvent& event) { return event.deltaFrames; });
	_midiEventBlock.numEvents = static_cast<VstInt32>(_midiEvents.Count());
	for (size_t i = 0; i < _midiEvents.Count(); ++i)
		_midiEventBlock.events[i] = reinterpret_cast<VstEvent*>(&_midiEvents.At(i));
	_effect->dispatcher(_effect, effProcessEvents, 0, 0, &_midiEventBlock, 0.0f);
}
#endif

bool Vst2Plugin::OpenEditor(HWND parentHwnd)
{
	PluginCallGuard stateCall(*this);
	if (!stateCall) return false;
#ifdef JAMMA_VST2_ENABLED
	if (!_isLoaded || !_effect)
		return false;

	if (!(_effect->flags & effFlagsHasEditor))
	{
		std::cerr << "[Vst2Plugin] OpenEditor: plugin has no editor" << std::endl;
		return false;
	}

	if (_isEditorOpen.load(std::memory_order_acquire))
		return true;

	RefreshControlValues();

	// Restore our GL render context after the plugin builds its editor — some
	// plugins make their own context current during effEditOpen.
	VstGlContextScope glScope;

	_effect->dispatcher(_effect, effEditOpen, 0, 0,
		reinterpret_cast<void*>(parentHwnd), 0.0f);
	_editorParentHwnd.store(parentHwnd, std::memory_order_release);
	_editorThreadId.store(GetCurrentThreadId());
	_isEditorOpen.store(true, std::memory_order_release);

	ERect* eRect = nullptr;
	_effect->dispatcher(_effect, effEditGetRect, 0, 0, &eRect, 0.0f);
	if (eRect)
	{
		const auto w = static_cast<int>(eRect->right) - static_cast<int>(eRect->left);
		const auto h = static_cast<int>(eRect->bottom) - static_cast<int>(eRect->top);
		_editorSize = {
			static_cast<unsigned int>((std::max)(0, w)),
			static_cast<unsigned int>((std::max)(0, h))
		};
	}

	return true;
#else
	(void)parentHwnd;
	return false;
#endif
}

void Vst2Plugin::CloseEditor()
{
	PluginCallGuard stateCall(*this);
	if (!stateCall) return;
#ifdef JAMMA_VST2_ENABLED
	if (_effect
		&& (_effect->flags & effFlagsHasEditor)
		&& _isEditorOpen.exchange(false, std::memory_order_acq_rel))
	{
		VstGlContextScope glScope;
		_effect->dispatcher(_effect, effEditClose, 0, 0, nullptr, 0.0f);
	}
#endif
	_editorSize = { 0, 0 };
	_editorParentHwnd.store(nullptr, std::memory_order_release);
}

void Vst2Plugin::IdleEditor() noexcept
{
	PluginCallGuard stateCall(*this);
	if (!stateCall) return;
#ifdef JAMMA_VST2_ENABLED
	if (_effect
		&& (_effect->flags & effFlagsHasEditor)
		&& _isEditorOpen.load(std::memory_order_acquire))
	{
		// effEditIdle fires from the UI/render thread; restore our GL context
		// afterwards so the next frame's framebuffer stays complete.
		VstGlContextScope glScope;
		_effect->dispatcher(_effect, effEditIdle, 0, 0, nullptr, 0.0f);
	}
#endif
}

#ifdef JAMMA_VST2_ENABLED
VstIntPtr __cdecl Vst2Plugin::HostCallback(AEffect* effect,
	VstInt32 opcode, VstInt32 index, VstIntPtr value, void* ptr, float opt)
{
	auto* self = (effect && effect->resvd2)
		? reinterpret_cast<Vst2Plugin*>(effect->resvd2)
		: nullptr;

	// During VSTPluginMain and construction-time dispatches, resvd2 is not wired
	// yet. Return stable bootstrap answers until the host instance is available.
	if (!self)
	{
		switch (opcode)
		{
		case audioMasterVersion:
			return kVstVersion;
		case audioMasterGetSampleRate:
			return 44100;
		case audioMasterGetBlockSize:
			return 512;
		case audioMasterGetAutomationState:
			return kVstAutomationRead;
		case audioMasterCanDo:
			if (ptr && SupportsHostCanDo(static_cast<const char*>(ptr)))
				return 1;
			return 0;
		case audioMasterGetVendorString:
			if (ptr)
				vst_strncpy(static_cast<char*>(ptr), "Jamma", kVstMaxVendorStrLen);
			return 1;
		case audioMasterGetProductString:
			if (ptr)
				vst_strncpy(static_cast<char*>(ptr), "Jamma", kVstMaxProductStrLen);
			return 1;
		case audioMasterGetVendorVersion:
			return 1000;
		default:
			return 0;
		}
	}

	switch (opcode)
	{
	case audioMasterVersion:
		return kVstVersion;
	case audioMasterGetSampleRate:
		return static_cast<VstIntPtr>(self->_sampleRate);
	case audioMasterGetBlockSize:
		return static_cast<VstIntPtr>(self->_blockSize);
	case audioMasterGetAutomationState:
		return kVstAutomationRead;
	case audioMasterProcessEvents:
		return self->CapturePluginMidi(static_cast<const VstEvents*>(ptr));
	case audioMasterGetTime:
		if (self)
		{
			auto& ti = self->_timeInfo;
			ti = {};
			ti.samplePos  = static_cast<double>(self->_hostTime.samplePos);
			ti.sampleRate = self->_hostTime.sampleRate;
			ti.tempo      = self->_hostTime.tempo;
			ti.timeSigNumerator   = self->_hostTime.bpi;
			ti.timeSigDenominator = 4;
			ti.flags = kVstTempoValid | kVstTimeSigValid;
			if (self->_hostTime.hasPpqPos)
			{
				ti.ppqPos = self->_hostTime.ppqPos;
				ti.flags |= kVstPpqPosValid;
			}
			if (self->_hostTime.isPlaying)
				ti.flags |= kVstTransportPlaying;
			if (self->_hostTime.musicalPositionChanged)
				ti.flags |= kVstTransportChanged;
			return reinterpret_cast<VstIntPtr>(&ti);
		}
		return 0;
	case audioMasterGetCurrentProcessLevel:
		// Report realtime ONLY when the plugin queries from the audio thread.
		// On the UI/editor thread we must report "user", otherwise many plugins
		// assume an audio-callback context and refuse to repaint their editor.
		{
			const DWORD audioTid = self->_audioThreadId.load(std::memory_order_relaxed);
			if (audioTid != 0 && GetCurrentThreadId() == audioTid)
				return kVstProcessLevelRealtime;
			return kVstProcessLevelUser;
		}
	case audioMasterGetVendorString:
		if (ptr)
			vst_strncpy(static_cast<char*>(ptr), "Jamma", kVstMaxVendorStrLen);
		return 1;
	case audioMasterGetProductString:
		if (ptr)
			vst_strncpy(static_cast<char*>(ptr), "Jamma", kVstMaxProductStrLen);
		return 1;
	case audioMasterGetVendorVersion:
		return 1000;
	case audioMasterCanDo:
		if (ptr)
		{
			const auto canDo = static_cast<const char*>(ptr);
			if (SupportsHostCanDo(canDo))
				return 1;
		}
		return 0;
	case audioMasterGetDirectory:
		if (self->_moduleHandle)
		{
			static thread_local char moduleDir[MAX_PATH] = {};
			const auto len = GetModuleFileNameA(self->_moduleHandle, moduleDir, MAX_PATH);
			if (len > 0 && len < MAX_PATH)
			{
				for (auto i = len; i > 0; --i)
				{
					if (moduleDir[i - 1] == '\\' || moduleDir[i - 1] == '/')
					{
						moduleDir[i - 1] = '\0';
						break;
					}
				}
				return reinterpret_cast<VstIntPtr>(moduleDir);
			}
		}
		return 0;
	case audioMasterAutomate:
		// Parameter automation notification: record the most recently touched
		// parameter so the UI thread can wire it to a MIDI automation lane and the
		// MIDI pump can record live editor-driven automation. Publish the triple
		// first, then bump Sequence (release) so consumers see a coherent event.
		// Do not feed the value back through setParameter here: the plugin already
		// changed its own parameter state before calling audioMasterAutomate.
		self->ObserveParameter(static_cast<unsigned int>(index), opt, true);
		if (self->_isEditorOpen.load() && GetCurrentThreadId() == self->_editorThreadId.load() &&
			GetCurrentThreadId() != self->_audioThreadId.load() && index >= 0 && std::isfinite(opt))
		{
			const auto window = self->_editorParentHwnd.load();
			if (window && IsWindowVisible(window) && GetForegroundWindow() == GetAncestor(window, GA_ROOT))
			{
				self->EditorGesture(static_cast<unsigned int>(index));
				PublishLastTouchedParameter(self, static_cast<unsigned int>(index), opt);
			}
		}
		return 0;
	case audioMasterBeginEdit:
	case audioMasterEndEdit:
		// Bracket a parameter gesture. Acknowledge only — the actual value flows
		// through audioMasterAutomate; publishing here (with no value supplied)
		// would clobber the real automation value with a spurious one.
		return 1;
	case audioMasterIOChanged:
		// Latency may change with an editor stage or lookahead setting. The
		// program racks adopt it at the next audio boundary. Audio-pin growth
		// still needs a new prepared instance; never resize scratch here.
		return effect && self->_PublishAudioConfiguration(*effect) ? 1 : 0;
	case audioMasterUpdateDisplay:
		if (self->_isEditorOpen.load(std::memory_order_acquire))
		{
			const HWND parentHwnd = self->_editorParentHwnd.load(std::memory_order_acquire);
			if (parentHwnd && IsWindow(parentHwnd))
			{
				PostMessage(parentHwnd, graphics::VstEditorWindow::MessageVst2Idle, 0, 0);
				return 1;
			}
		}
		return 0;
	case audioMasterSizeWindow:
		if (self->_isEditorOpen.load(std::memory_order_acquire))
		{
			const HWND parentHwnd = self->_editorParentHwnd.load(std::memory_order_acquire);
			if (parentHwnd && IsWindow(parentHwnd))
			{
				const auto requestedWidth = static_cast<WPARAM>((std::max)(0, static_cast<int>(index)));
				const auto requestedHeight = static_cast<LPARAM>((std::max)(0, static_cast<int>(value)));
				const auto postResult = PostMessage(parentHwnd,
					graphics::VstEditorWindow::MessageVst2SizeWindow,
					requestedWidth,
					requestedHeight);
				return postResult ? 1 : 0;
			}
		}
		return 0;
	case audioMasterIdle:
		// Called by some older plugins requesting idle processing.
		if (self->_isEditorOpen.load(std::memory_order_acquire))
		{
			const HWND parentHwnd = self->_editorParentHwnd.load(std::memory_order_acquire);
			if (parentHwnd && IsWindow(parentHwnd))
			{
				PostMessage(parentHwnd, graphics::VstEditorWindow::MessageVst2Idle, 0, 0);
				return 0;
			}
		}
		return 0;
	default:
		break;
	}

	return 0;
}
#endif

// ---------------------------------------------------------------------------
// State save / restore  (non-RT, job/UI thread only)
// ---------------------------------------------------------------------------
//
// Blob layout:
//   Byte 0   : format version (0x01)
//   Byte 1   : type flag — 0 = param array, 1 = opaque VST2 chunk
//   Bytes 2-5: payload size  (uint32, little-endian)
//   Bytes 6+ : payload
//
// For the param path every parameter is stored as a little-endian float32.
// For the chunk path the raw bytes returned by effGetChunk are stored as-is.
// ---------------------------------------------------------------------------

std::vector<std::uint8_t> Vst2Plugin::GetState() const
{
	BlobSdkCallGuard blobCall(*this);
	if (!blobCall) return {};
#ifdef JAMMA_VST2_ENABLED
	if (!_isLoaded || !_effect)
		return {};

	// --- Determine which path to use ----------------------------------
	const bool supportsChunks = (_effect->flags & effFlagsProgramChunks) != 0;

	std::vector<std::uint8_t> payload;
	std::uint8_t typeFlag = 0;

	if (supportsChunks)
	{
		// Path 1: opaque chunk (bank-level, index = 0)
		void* chunkPtr = nullptr;
		const auto chunkSize = _effect->dispatcher(
			_effect, effGetChunk, /*bank=*/0, 0, &chunkPtr, 0.0f);

		if (chunkSize > 0 && chunkPtr)
		{
			typeFlag = 1;
			const auto* bytes = static_cast<const std::uint8_t*>(chunkPtr);
			payload.assign(bytes, bytes + static_cast<size_t>(chunkSize));
		}
		else
		{
			// Plugin reported chunk support but returned nothing — bail out.
			return {};
		}
	}
	else
	{
		// Path 2: parameter array
		const int numParams = _effect->numParams;
		if (numParams <= 0)
			return {};

		typeFlag = 0;
		payload.resize(static_cast<size_t>(numParams) * 4u);

		for (int i = 0; i < numParams; ++i)
		{
			const float v = _effect->getParameter(_effect, i);
			std::uint8_t bytes[4];
			std::memcpy(bytes, &v, 4);
			payload[static_cast<size_t>(i) * 4u + 0] = bytes[0];
			payload[static_cast<size_t>(i) * 4u + 1] = bytes[1];
			payload[static_cast<size_t>(i) * 4u + 2] = bytes[2];
			payload[static_cast<size_t>(i) * 4u + 3] = bytes[3];
		}
	}

	// --- Pack blob --------------------------------------------------------
	const auto payloadSize = static_cast<std::uint32_t>(payload.size());
	std::vector<std::uint8_t> blob;
	blob.reserve(6 + payload.size());
	blob.push_back(0x01);                                     // version
	blob.push_back(typeFlag);                                 // type
	blob.push_back(static_cast<std::uint8_t>(payloadSize & 0xFF));
	blob.push_back(static_cast<std::uint8_t>((payloadSize >> 8)  & 0xFF));
	blob.push_back(static_cast<std::uint8_t>((payloadSize >> 16) & 0xFF));
	blob.push_back(static_cast<std::uint8_t>((payloadSize >> 24) & 0xFF));
	blob.insert(blob.end(), payload.begin(), payload.end());

	return blob;
#else
	return {};
#endif
}

void Vst2Plugin::SetState(const std::vector<std::uint8_t>& blob)
{
	TrySetState(blob);
}

bool Vst2Plugin::TrySetState(const std::vector<std::uint8_t>& blob)
{
	BlobSdkCallGuard blobCall(*this);
	if (!blobCall) return false;
#ifdef JAMMA_VST2_ENABLED
	if (!_isLoaded || !_effect)
		return false;

	const std::vector<std::uint8_t>* stateBlob = &blob;

	if (stateBlob->size() < 6)
	{
		std::cerr << "[ERROR][VST2] stage=SetState/header id='" << StateId() << "' name='" << _name
			<< "' bytes=" << stateBlob->size() << "; state header truncated" << std::endl;
		return false;
	}

	auto readBe32 = [](const std::uint8_t* bytes) -> std::uint32_t
	{
		return (static_cast<std::uint32_t>(bytes[0]) << 24)
			| (static_cast<std::uint32_t>(bytes[1]) << 16)
			| (static_cast<std::uint32_t>(bytes[2]) << 8)
			| static_cast<std::uint32_t>(bytes[3]);
	};

	auto readLe32 = [](const std::uint8_t* bytes) -> std::uint32_t
	{
		return static_cast<std::uint32_t>(bytes[0])
			| (static_cast<std::uint32_t>(bytes[1]) << 8)
			| (static_cast<std::uint32_t>(bytes[2]) << 16)
			| (static_cast<std::uint32_t>(bytes[3]) << 24);
	};

	auto matchesMagic = [](const std::uint8_t* bytes, const char* magic) noexcept
	{
		return bytes[0] == static_cast<std::uint8_t>(magic[0])
			&& bytes[1] == static_cast<std::uint8_t>(magic[1])
			&& bytes[2] == static_cast<std::uint8_t>(magic[2])
			&& bytes[3] == static_cast<std::uint8_t>(magic[3]);
	};

	if (stateBlob->size() >= 160u && matchesMagic(stateBlob->data(), "CcnK"))
	{
		const auto* fxMagic = stateBlob->data() + 8u;
		const bool isBankChunk = matchesMagic(fxMagic, "FBCh");
		const bool isPresetChunk = matchesMagic(fxMagic, "FPCh");
		if (isBankChunk || isPresetChunk)
		{
			const auto chunkSizeOffset = isBankChunk ? 156u : 56u;
			const auto chunkOffset = chunkSizeOffset + 4u;
			const auto chunkSize = readBe32(stateBlob->data() + chunkSizeOffset);
			if (chunkSize > 0u && stateBlob->size() >= chunkOffset + static_cast<size_t>(chunkSize))
			{
				_effect->dispatcher(_effect, effSetChunk, isPresetChunk ? 1 : 0,
					static_cast<VstIntPtr>(chunkSize),
					const_cast<std::uint8_t*>(stateBlob->data() + chunkOffset),
					0.0f);

				if (!isPresetChunk)
				{
					const auto programCount = (std::max)(0, static_cast<int>(_effect->numPrograms));
					for (int programIndex = 0; programIndex < programCount; ++programIndex)
					{
						char indexedProgramName[kVstMaxProgNameLen + 1] = {};
						_effect->dispatcher(_effect, effGetProgramNameIndexed, programIndex, -1,
							indexedProgramName, 0.0f);
					}
				}

				char programName[kVstMaxProgNameLen + 1] = {};
				_effect->dispatcher(_effect, effGetProgramNameIndexed, 0, -1, programName, 0.0f);
				_PublishAudioConfiguration(*_effect);
				return true;
			}
		}
	}

	// Unpack header
	const std::uint8_t version = (*stateBlob)[0];
	const std::uint8_t typeFlag = (*stateBlob)[1];
	const std::uint32_t payloadSize = readLe32(stateBlob->data() + 2u);

	if (version != 0x01 || typeFlag > 1u || (typeFlag == 0u && payloadSize % sizeof(float) != 0u))
	{
		std::cerr << "[ERROR][VST2] stage=SetState/version id='" << StateId() << "' name='" << _name
			<< "' unknown blob version=" << (int)version << std::endl;
		return false;
	}

	if (stateBlob->size() < 6 + static_cast<size_t>(payloadSize))
	{
		std::cerr << "[ERROR][VST2] stage=SetState/payload id='" << StateId() << "' name='" << _name
			<< "' bytes=" << stateBlob->size() << " expected-payload=" << payloadSize << "; blob truncated" << std::endl;
		return false;
	}

	const std::uint8_t* payload = stateBlob->data() + 6;

	if (typeFlag == 1)
	{
		// Chunk path
		_effect->dispatcher(_effect, effSetChunk, /*bank=*/0,
			static_cast<VstIntPtr>(payloadSize),
			const_cast<void*>(static_cast<const void*>(payload)),
			0.0f);

		const auto programCount = (std::max)(0, static_cast<int>(_effect->numPrograms));
		for (int programIndex = 0; programIndex < programCount; ++programIndex)
		{
			char indexedProgramName[kVstMaxProgNameLen + 1] = {};
			_effect->dispatcher(_effect, effGetProgramNameIndexed, programIndex, -1,
				indexedProgramName, 0.0f);
		}

		char programName[kVstMaxProgNameLen + 1] = {};
		_effect->dispatcher(_effect, effGetProgramNameIndexed, 0, -1, programName, 0.0f);
	}
	else
	{
		// Param path
		const int numParams = _effect->numParams;
		const auto paramCount = static_cast<int>(payloadSize / 4);
		for (int i = 0; i < (std::min)(numParams, paramCount); ++i)
		{
			float v = 0.0f;
			std::memcpy(&v, payload + static_cast<size_t>(i) * 4u, 4);
			_effect->setParameter(_effect, i, v);
		}
	}
	_PublishAudioConfiguration(*_effect);
	return true;
#else
	(void)blob;
	return false;
#endif
}


void Vst2Plugin::SendMidiPanicImmediately() noexcept
{
#ifdef JAMMA_VST2_ENABLED
	if (!_audioProcessingSupported) return;
	if (_midiBlockNumSamples == 0u) { RequestMidiPanic(); return; }
	for (std::uint8_t channel = 0; channel < 16; ++channel)
	{
		VstMidiEvent event{};
		event.type = kVstMidiType;
		event.byteSize = sizeof(VstMidiEvent);
		event.midiData[0] = static_cast<char>(0xb0u | channel);
		event.midiData[1] = 123;
		_midiEvents.Append(event, true);
	}
#endif
}

void Vst2Plugin::RefreshControlValues()
{
#ifdef JAMMA_VST2_ENABLED
	if (!_effect) return;
	if (_effect->getParameter)
		for (auto i = 0; i < _effect->numParams; ++i)
			ObserveParameter(i, _effect->getParameter(_effect, i), false);
#endif
}

std::string Vst2Plugin::ProgramClass() const
{
#ifdef JAMMA_VST2_ENABLED
	if (_effect) return "vst2/" + std::to_string(_effect->uniqueID) + "/" + std::to_string(_effect->numParams);
#endif
	return {};
}

void Vst2Plugin::RefreshControlValue(std::uint32_t id)
{
#ifdef JAMMA_VST2_ENABLED
	if (_effect && _effect->getParameter) ObserveParameter(id, _effect->getParameter(_effect, id), false);
#endif
}
