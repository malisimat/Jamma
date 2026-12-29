///////////////////////////////////////////////////////////
//
// Author 2024 Matt Jones
// Subject to the MIT license, see LICENSE file.
//
///////////////////////////////////////////////////////////

#pragma once

#include <array>
#include <string>
#include <string_view>
#include <vector>
#include <atomic>
#include <memory>
#include <windows.h>
#include "IVstPlugin.h"
#include "ReservedMidiEvents.h"
#include "VstGlContextScope.h"
#include "../../include/Constants.h"

// Include the VST2 SDK headers only when VST2 support is compiled in.
#ifdef JAMMA_VST2_ENABLED
#include "vst2sdk.h"
#endif

namespace vst
{
	// Vst2Plugin hosts a single loaded VST2 effect plugin (.dll).
	//
	// Threading contract:
	//   PreInit / Load / Unload / OpenEditor / CloseEditor – non-RT thread only.
	//   ProcessBlock – audio callback only; no heap allocation, no locks.
	class Vst2Plugin final : public IVstPlugin
	{
	public:
		Vst2Plugin();
		~Vst2Plugin() override;

		Vst2Plugin(const Vst2Plugin&) = delete;
		Vst2Plugin& operator=(const Vst2Plugin&) = delete;

	public:
		// Pre-load the DLL and locate the plugin entry-point on the UI thread
		// before Load() runs on the job thread.
		// Instantiate and open the effect here so plugin UI setup stays on
		// the editor thread; retain unsupported audio shapes in bypass.
		// Returns true on success; false leaves the object in an unloaded state.
		bool PreInit(const std::wstring& path) override;

		// Load and activate the VST2 plugin.
		// sampleRate, blockSize and numChannels are forwarded to the effect.
		// Returns true on success.
		bool Load(const std::wstring& path,
			float sampleRate,
			unsigned int blockSize,
			unsigned int numChannels,
			HostedLayoutMode layoutMode = HostedLayoutMode::Exact) override;

		// Unload the plugin and release all resources.
		// Do NOT call while ProcessBlock may be running.
		void Unload() override;
		bool ReconfigureAudioFormat(float sampleRate, unsigned int blockSize) override;

		// Process numSamples of mono audio in-place.
		// Real-time safe: no heap allocation, no locks.
		void ProcessBlock(float* monoBuf, int32_t numSamples) noexcept override;

		// Process numSamples of stereo audio in-place.
		void ProcessBlockStereo(float* leftBuf, float* rightBuf, int32_t numSamples) noexcept override;

		// Process numSamples of an exact-match multichannel bus in-place.
		void ProcessBlockMulti(float* const* channelBufs, int32_t numChannels, int32_t numSamples) noexcept override;

		// Set / get a hosted parameter by index. Real-time safe (single opcode dispatch).
		void SetParameter(unsigned int index, float value) noexcept override;
		void SetPlaybackParameter(unsigned int index, float value) noexcept override;
		void ApplyParameter(unsigned int index, float value, bool deliberate) noexcept;
		float GetParameter(unsigned int index) const noexcept override;

		void BeginMidiBlock(std::uint32_t blockStartSample,
			std::uint32_t numSamples) noexcept override;
		void SendMidiEvent(const midi::MidiEvent& event,
			bool isRealtime) noexcept override;

		bool TrySendMidiEvent(const midi::MidiEvent& event, bool isRealtime) noexcept override;
		bool MidiBlockWasProcessed() const noexcept override { return _lastMidiBlockProcessed; }

		// Update host transport/tempo context for the next ProcessBlock call.
		// Called once per block on the audio thread before BeginMidiBlock.
		// Real-time safe: plain struct copy, no allocation.
		void UpdateHostTime(const HostTimeState& state) noexcept override;

		// Open the plugin's GUI editor as a child of parentHwnd.
		// Must be called from the main/UI thread only.
		bool OpenEditor(HWND parentHwnd) override;

		// Close the plugin's GUI editor.
		// Must be called from the main/UI thread only.
		void CloseEditor() override;

		// Dispatch effEditIdle to let the plugin update its editor GUI.
		void IdleEditor() noexcept override;

		utils::Size2d GetEditorSize() const noexcept override { return _editorSize; }

		bool IsLoaded() const noexcept override { return _isLoaded; }
		RenderRole Role() const noexcept override { return _role; }
		MidiInputCapabilities MidiInput() const noexcept override { return _midiInput; }
		bool HasMidiOutput() const noexcept override { return _midiOutput.load(std::memory_order_relaxed); }
		std::string ProgramClass() const override;
		void RefreshControlValue(std::uint32_t id) override;
		void RefreshControlValues() override;
		std::optional<Control> Describe(std::uint32_t id) const override;
		bool ResolveControl(std::uint32_t id, unsigned int& index) const noexcept override;
		bool StereoEffect() const noexcept override;
		unsigned int HostedChannelCount() const noexcept override { return _requestedChannels > 0 ? static_cast<unsigned int>(_requestedChannels) : 0u; }
		const std::string& Name() const noexcept override { return _name; }

		void SetBypassed(bool bypass) noexcept override
		{
			_isBypassed.store(bypass, std::memory_order_relaxed);
			if (bypass) for (unsigned k = 0; k < 4; ++k) CancelControl(k);
		}

		bool IsBypassed() const noexcept override
		{
			return !_audioProcessingSupported || _isBypassed.load(std::memory_order_relaxed);
		}

		std::uint32_t UniqueId() const noexcept
		{
#ifdef JAMMA_VST2_ENABLED
			return _isLoaded && _effect ? static_cast<std::uint32_t>(_effect->uniqueID) : 0;
#else
			return 0;
#endif
		}

		// AEffect::initialDelay is only meaningful once the plugin is loaded;
		// _effect is set up on the non-RT thread during Load() and never
		// reassigned afterwards, so a plain read here is safe from the audio
		// thread (matches the existing GetParameter/IsLoaded pattern).
		int GetLatencySamples() const noexcept override
		{
#ifdef JAMMA_VST2_ENABLED
			return (_isLoaded && _effect && _audioProcessingSupported && !_midiOnly) ? static_cast<int>(_effect->initialDelay) : 0;
#else
			return 0;
#endif
		}

		// Capture or restore the plugin's full state as an opaque byte blob.
		// The blob is self-describing: a 1-byte version, a 1-byte type flag
		// (0 = param array, 1 = VST2 chunk), a 4-byte LE payload size, then
		// the payload.  Returns {} when not loaded or state is unavailable.
		// Not RT-safe; call from a non-RT thread only.
		std::vector<std::uint8_t> GetState() const override;
		void SetState(const std::vector<std::uint8_t>& blob) override;
		bool TrySetState(const std::vector<std::uint8_t>& blob) override;
		void SendMidiPanicImmediately() noexcept override;

		static bool SupportsHostCanDo(const char* canDo) noexcept
		{
			if (!canDo) return false;
			const std::string_view sv(canDo);
			return (sv == "supplyIdle") ||
				   (sv == "sendVstEvents") ||
				   (sv == "sendVstMidiEvent") ||
				   (sv == "sendVstTimeInfo") ||
				   (sv == "receiveVstEvents") ||
				   (sv == "receiveVstMidiEvent") ||
				   (sv == "supportShell") ||
				   (sv == "sizeWindow") ||
				   (sv == "shellCategory");
		}

	private:
		enum class BlockLayout { Mono, Stereo, Multi };
		void _ProcessAudioBlock(float* const* buffers, int32_t channels, int32_t samples, BlockLayout layout) noexcept;

		friend struct Vst2PluginTestAccess;
		// Loader writes before publication; readers only inspect cached values.
		RenderRole _role = RenderRole::Unknown;
		MidiInputCapabilities _midiInput{};
		std::atomic<bool> _midiOutput{false};
		bool _midiOnly = false;
		// PreInit/UI writer before publication; UI/job/audio readers thereafter.
		// Immutable while published, reset only after audio retirement in Unload.
		bool _audioProcessingSupported = true;
#ifdef JAMMA_VST2_ENABLED
			static constexpr size_t MaxMidiEventsPerBlock = 256u;
			struct MidiEventBlock
			{
				VstInt32 numEvents;
				VstIntPtr reserved;
				VstEvent* events[MaxMidiEventsPerBlock + 16u];
			};

		// Host callback dispatched by the plugin back to us.
		static VstIntPtr __cdecl HostCallback(AEffect* effect, VstInt32 opcode,
			VstInt32 index, VstIntPtr value, void* ptr, float opt);
		void DispatchPendingMidiEvents() noexcept;
		void ProcessReplacing(int32_t numSamples) noexcept;
		VstIntPtr CapturePluginMidi(const VstEvents* events) noexcept;
		int32_t _captureMidiSamples = 0;

		// Instantiate the AEffect (VSTPluginMain), run effOpen, query name and
		// channel counts, and pre-allocate scratch buffers. MUST run on the
		// thread that will host the editor (the UI thread) so plugins that bind
		// their GUI/idle machinery to the instantiating thread repaint and take
		// input correctly. Called from PreInit() (UI thread); Load() only calls
		// it as a fallback when PreInit() was skipped.
		bool _InstantiateEffect(const std::wstring& path);
		bool _OpenEffect(const std::wstring& path);

		AEffect* _effect;
			ReservedMidiEvents<VstMidiEvent, MaxMidiEventsPerBlock> _midiEvents;
			MidiEventBlock _midiEventBlock;
			std::uint32_t _midiBlockStartSample;
			std::uint32_t _midiBlockNumSamples;
			VstTimeInfo _timeInfo;
#endif
		float _sampleRate;
		unsigned int _blockSize;
		std::atomic<std::int64_t> _sampleFramePosition;
		HostTimeState _hostTime;

		HMODULE _moduleHandle;
		bool _isLoaded;
		std::atomic<bool> _isActivated;
		// Thread id of the most recent audio-processing call. Used by the host
		// callback to answer audioMasterGetCurrentProcessLevel correctly: the
		// plugin must hear "realtime" only when it queries from the audio thread,
		// and "user" when it queries from the UI/editor thread. Reporting
		// realtime on the UI thread makes many plugins skip editor repaints.
		std::atomic<DWORD> _audioThreadId;
		std::atomic<DWORD> _editorThreadId{0};
		std::vector<std::string> _controlNames;
		std::string _name;
		std::atomic<bool> _isBypassed;
		bool _lastMidiBlockProcessed = false; // Audio callback owner only.
		utils::Size2d _editorSize;
		std::atomic<HWND> _editorParentHwnd;
		std::atomic<bool> _isEditorOpen;

		// Pre-allocated audio buffers — never heap-allocated in ProcessBlock.
		std::vector<float*> _inputChannelPtrs;
		std::vector<float*> _outputChannelPtrs;
		std::vector<float> _inputScratchStorage;
		std::vector<float> _outputScratchStorage;

		int32_t _inputChannels;
		int32_t _outputChannels;
		int32_t _requestedChannels;
	};
}
