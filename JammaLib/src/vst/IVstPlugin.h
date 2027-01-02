///////////////////////////////////////////////////////////
//
// Author 2024 Matt Jones
// Subject to the MIT license, see LICENSE file.
//
///////////////////////////////////////////////////////////

#pragma once
namespace io { class FrozenSlot; }
#include <algorithm>
#include <utility>
#include "../midi/PerformanceAutomation.h"

#include <array>
#include <bitset>
#include <bit>
#include <cmath>
#include <string>
#include <cstdint>
#include <functional>
#include <vector>
#include <atomic>
#include <memory>
#include <optional>
#include "../base/PublishedAudioSnapshot.h"
#include <windows.h>
#include "../midi/MidiEvent.h"
#include "../utils/CommonTypes.h"
#include "VstAudioBuffers.h"
#include "../utils/StringUtils.h"

namespace vst
{
	class IVstPlugin;
	using SavedStateLookup = std::function<std::vector<std::uint8_t>(const IVstPlugin&)>;
	enum class RenderRole { Unknown, Effect, Instrument };
	struct MidiInputCapabilities
	{
		bool Notes = false;
		bool Controllers = false;
		bool Known = false;
	};
	// Snapshot of host transport/tempo state passed to each plugin before processing
	// each audio block.  Populated on the audio thread; must be trivially copyable.
	struct HostTimeState
	{
		// Monotonic callback-owned project timeline. Keep this integral until an
		// adapter converts it to its SDK representation; the old uint32 block
		// counter wraps during a long-running live session.
		std::uint64_t samplePos = 0u;
		double sampleRate = 44100.0;
		double tempo      = 120.0;
		int32_t bpi       = 4;
		double ppqPos     = 0.0;
		bool hasPpqPos    = false;
		bool musicalPositionChanged = false;
		bool isPlaying    = false;
	};

	// IVstPlugin is the common interface for all hosted VST plugin types
	// (VST2 via Vst2Plugin, VST3 via Vst3Plugin).
	//
	// Threading contract: identical to Vst3Plugin — see that class for details.
	class IVstPlugin
	{
	public:
		virtual ~IVstPlugin() = default;

		// Identity is non-RT metadata, assigned before publication/import only.
		const std::string& StateId() const noexcept { return _stateId; }
		void SetStateId(const std::string& id) { if (!id.empty()) _stateId = id; }
		std::uint64_t AutomationGeneration() const noexcept { return _ControlState()._stateGeneration.load(std::memory_order_acquire); }
		std::uint64_t ControlGeneration() const noexcept { return _ControlState()._controlGeneration.load(); }
		void ControlMapChanged() const noexcept
		{
			++_controlGeneration;
			_touchSequence.store(0);
			if (_stateAccess.load() & ExclusiveState) _mapChanged = true;
			else _NotifyMapChange();
		}
		bool IsStateOperationActive() const noexcept
		{
			const auto& plugin = _ControlState();
			return (plugin._stateAccess.load(std::memory_order_acquire) & ExclusiveState) != 0
				|| plugin._blobSdkActive.load(std::memory_order_acquire);
		}

		// Audio owner only. Keep the accepted destination reserved while its
		// recorded events are gated, including the final release blocks.
		bool PrintGate = false;
		bool PrintReleasePending = false;

		// UI-thread only. A failed bounded acquisition leaves output/state untouched;
		// the UI pump retries later. Blob calls run while all SDK entry guards are
		// excluded. Editors and blob work share the same UI owner. No audio wait.
		bool TryCaptureLiveState(std::vector<std::uint8_t>& output) const
		{
			std::vector<std::uint8_t> state;
			if (!TryReadStateOnUiThread(state) || state.empty()) return false;
			output = std::move(state);
			return true;
		}
		// A stateless processor can return an empty blob. Save keeps the stored state.
		bool TryReadStateOnUiThread(std::vector<std::uint8_t>& output, bool waitForEditorEdits = false) const
		{
			const auto& plugin = _ControlState();
			ExclusivePluginCallGuard guard(plugin);
			if (!guard || (waitForEditorEdits && plugin.HasPendingEditorEdits())) return false;
			auto blob = plugin.GetState();
			if (waitForEditorEdits && blob.empty() && !plugin.AcceptsEmptyState()) return false;
			output = std::move(blob);
			return true;
		}
		bool TryRestoreLiveState(const std::vector<std::uint8_t>& blob)
		{
			auto& plugin = _MutableControlEndpoint();
			ExclusivePluginCallGuard guard(plugin);
			if (!guard) return false;
			const bool restored = plugin.TrySetState(blob);
			plugin._stateGeneration.fetch_add(1, std::memory_order_release);
			return restored;
		}

	public:
		// Bounded atomic operations only; no retries, waits or allocations.
		class PluginCallGuard
		{
		public:
			explicit PluginCallGuard(const IVstPlugin& plugin, bool midiRecovery = false) noexcept
				: _plugin(plugin._ControlEndpoint())
			{
				// A reader entering during activation either guards the published
				// processor or skips this call while the slot is still dormant.
				if (!_plugin) return;
				const auto previous = _plugin->_stateAccess.fetch_add(1u, std::memory_order_acq_rel);
				_entered = !(previous & ExclusiveState)
					&& !_plugin->_blobSdkActive.load(std::memory_order_acquire);
				if (!_entered)
				{
					if (midiRecovery) _plugin->_pendingMidiPanic.store(true, std::memory_order_release);
					_plugin->_stateAccess.fetch_sub(1u, std::memory_order_release);
				}
			}
			~PluginCallGuard() { if (_entered) _plugin->_stateAccess.fetch_sub(1u, std::memory_order_release); }
			PluginCallGuard(const PluginCallGuard&) = delete;
			PluginCallGuard& operator=(const PluginCallGuard&) = delete;
			explicit operator bool() const noexcept { return _entered; }
		private:
			const IVstPlugin* _plugin;
			bool _entered = false;
		};
		// Callback owner only, inside an acquired guard. Recover skipped note-offs
		// before normal MIDI/process delivery. Concrete adapters reserve the panic
		// events in their fixed buffers and bypass VST3 parameter CC mappings.
		void RequestMidiPanic() noexcept { _ControlState()._pendingMidiPanic.store(true, std::memory_order_release); }
		void FlushPendingMidiPanic() noexcept
		{
			// Retain recovery while bypassed; queued events are not processed then.
			auto& plugin = _MutableControlEndpoint();
			if (!plugin.IsLoaded() || plugin.IsBypassed()) return;
			if (plugin._pendingMidiPanic.exchange(false, std::memory_order_acq_rel)) plugin.SendMidiPanicImmediately();
		}
		// Metadata only. Never call the SDK from a topology check.
		struct Control
		{
			std::uint32_t Id = 0;
			std::string Name;
			std::string Class;
			bool operator==(const Control&) const = default;
		};
		// Non-audio callers resolve a durable ID, never a row or an editor pointer.
		virtual std::string ProgramClass() const { return {}; }
		bool TryRefreshControlOnUiThread(std::uint32_t id)
		{
			auto& plugin = _MutableControlEndpoint();
			ExclusivePluginCallGuard guard(plugin);
			unsigned index = 0;
			if (!guard || !plugin.IsLoaded() || !plugin.ResolveControl(id, index)) return false;
			plugin.RefreshControlValue(id);
			return true;
		}
		virtual void RefreshControlValue(std::uint32_t) {}
		virtual void RefreshControlValues() {} // UI only, unpublished or under exclusive state guard.
		virtual std::optional<Control> Describe(std::uint32_t) const { return {}; }
		std::optional<float> Observed(std::uint32_t id) const noexcept
		{
			const auto& plugin = _ControlState();
			const auto values = plugin._controlValues.borrow();
			if (!values.ReadSucceeded()) return {};
			if (values)
				if (const auto cell = values->Find(id))
				{
					const auto entry = cell->load(std::memory_order_relaxed);
					return entry ? std::optional(std::bit_cast<float>(entry & 0x7fffffffu)) : std::nullopt;
				}
			for (auto probe = 0u; probe < 8; ++probe)
			{
				const auto entry = plugin._parameterValues[(id + probe) % plugin._parameterValues.size()].load();
				if (entry && (entry >> 32) == id)
					return std::bit_cast<float>(static_cast<std::uint32_t>(entry) & 0x7fffffffu);
			}
			return {};
		}
		static std::uint64_t NextGesture() noexcept { return ++_gestureCounter; }
		static std::uint64_t LatestGesture() noexcept { return _gestureCounter.load(); }
		void EditorGesture(std::uint32_t id) noexcept
		{
			if (IsStateOperationActive()) return;
			_touchId.store(id);
			_touchGeneration.store(AutomationGeneration());
			_touchSequence.store(NextGesture());
		}
		std::optional<Control> LastGesture() const
		{
			const auto& plugin = _ControlState();
			const auto sequence = _gestureCounter.load();
			if (!sequence || plugin._touchSequence.load() != sequence || plugin._touchGeneration.load() != plugin.AutomationGeneration()) return {};
			const auto result = plugin.Describe(plugin._touchId.load());
			return _gestureCounter.load() == sequence ? result : std::nullopt;
		}
		// Scene is the sole producer. Reuse the native parameter's mailbox
		// across inputs. A full block drops new destinations, never a sibling.
		static constexpr unsigned MaxPendingControls = 64;
		bool QueueControl(std::uint32_t id, float value, std::uint64_t ticket = 0) noexcept
		{
			if (!std::isfinite(value)) return false;
			auto& plugin = _MutableControlEndpoint();
			const auto count = plugin._controlCount.load();
			auto slot = count;
			for (unsigned i = 0; i < count; ++i)
			{
				const auto& candidate = plugin._pendingControls[i];
				if ((candidate.Value.load() >> 32) == id) { slot = i; break; }
				if (slot == count && !candidate.Pending(candidate.Version.load())) slot = i;
			}
			if (slot == MaxPendingControls) return false;
			auto& control = plugin._pendingControls[slot];
			++control.Version;
			control.Value.store((std::uint64_t{id} << 32) |
				std::bit_cast<std::uint32_t>(std::clamp(value, 0.f, 1.f)) | 0x80000000u);
			control.Generation.store(plugin.ControlGeneration());
			control.Ticket.store(ticket);
			++control.Version;
			if (slot == count) plugin._controlCount.store(count + 1);
			// A frozen effect may never run StageControls until its bake is
			// invalidated. Publish the edit after the mailbox is readable.
			plugin.MarkEdited();
			return true;
		}
		void CancelControls() noexcept
		{
			for (auto& control : _MutableControlEndpoint()._pendingControls) control.Cancelled.store(control.Version.load());
		}
		std::optional<float> PendingControl(std::uint32_t id) const noexcept
		{
			const auto& plugin = _ControlState();
			for (const auto& control : plugin._pendingControls)
			{
				const auto word = control.Value.load();
				if (word && (word >> 32) == id && control.Generation.load() == plugin.ControlGeneration() &&
					control.Pending(control.Version.load()))
					return std::bit_cast<float>(static_cast<std::uint32_t>(word) & 0x7fffffffu);
			}
			return {};
		}
		bool ControlsPending() const noexcept
		{
			for (const auto& control : _ControlState()._pendingControls) if (control.Pending(control.Version.load())) return true;
			return false;
		}
		struct ControlBatch
		{
			struct Entry { unsigned Slot; std::uint64_t Version, Ticket; };
			Entry Entries[MaxPendingControls];
			unsigned Count = 0;
		};
		virtual bool AttachingEditor() const noexcept { return false; }
		virtual bool ApplyPerformanceControl(unsigned index, std::uint32_t, float value) noexcept
		{
			SetParameter(index, value);
			return true; // VST2 setParameter is synchronous and has no result code.
		}
		virtual bool ConsumeProgramEditFailure() noexcept { return false; }
		ControlBatch StageControls() noexcept
		{
			auto& plugin = _MutableControlEndpoint();
			ControlBatch batch;
			if (plugin.AttachingEditor()) return batch;
			const auto count = plugin._controlCount.load();
			for (unsigned i = 0; i < count; ++i)
			{
				auto& control = plugin._pendingControls[i];
				const auto version = control.Version.load();
				if ((version & 1) || !control.Pending(version)) continue;
				const auto word = control.Value.load();
				const auto ticket = control.Ticket.load();
				const auto generation = control.Generation.load();
				if (control.Version.load() != version || control.Cancelled.load() == version) continue;
				const auto native = static_cast<std::uint32_t>(word >> 32);
				unsigned int index = 0;
				if (generation == plugin.ControlGeneration() && plugin.ResolveControl(native, index))
				{
					const auto value = std::bit_cast<float>(static_cast<std::uint32_t>(word) & 0x7fffffffu);
					if (!plugin.ApplyPerformanceControl(index, native, value)) continue;
					batch.Entries[batch.Count++] = {i, version, ticket};
				}
				else control.Consumed.store(version);
			}
			return batch;
		}
		// Only a completed process call consumed its input parameter points.
		// An interrupted call retries the most recent version next block.
		void CommitControls(const ControlBatch& batch) noexcept
		{
			auto& plugin = _MutableControlEndpoint();
			for (unsigned i = 0; i < batch.Count; ++i)
			{
				const auto& entry = batch.Entries[i];
				if (entry.Ticket) midi::ControlBlock::Applied(entry.Ticket);
				plugin._pendingControls[entry.Slot].Consumed.store(entry.Version);
			}
		}
		void ApplyControls() noexcept { CommitControls(StageControls()); }
		virtual bool ResolveControl(std::uint32_t id, unsigned int& index) const noexcept { index = id; return true; }
		virtual bool HasPendingEditorEdits() const noexcept { return false; }
	protected:
		virtual bool AcceptsEmptyState() const noexcept { return true; }
		// Prepare one observation cell per native parameter before publishing its
		// descriptor. VST2 IDs are dense, while VST3 IDs need a sorted lookup.
		void PrepareControlValues(std::size_t count) const
		{
			_controlValues.store(count ? std::make_shared<ControlValues>(count) : nullptr);
		}
		void PrepareControlValues(std::vector<std::uint32_t> ids) const
		{
			std::sort(ids.begin(), ids.end());
			ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
			const auto count = ids.size();
			auto next = count ? std::make_shared<ControlValues>(count, std::move(ids)) : nullptr;
			// A title change need not include a value refresh. Preserve
			// stable IDs even when the controller reorders its parameters.
			if (const auto old = _controlValues.load(); old && next)
				for (size_t i = 0; i < count; ++i)
					if (const auto previous = old->Find(next->Ids[i]))
						next->Values[i].store(previous->load(std::memory_order_relaxed), std::memory_order_relaxed);
			_controlValues.store(std::move(next));
		}
		// Raw export/import callers still require audio quiescence. Track their
		// SDK activity independently of live exclusive entry so pumped editor
		// calls defer, and live wrappers can invoke the same raw implementation.
		class BlobSdkCallGuard
		{
		public:
			explicit BlobSdkCallGuard(const IVstPlugin& plugin) noexcept : _active(plugin._blobSdkActive)
			{
				bool expected = false;
				_entered = _active.compare_exchange_strong(expected, true, std::memory_order_acq_rel);
			}
			~BlobSdkCallGuard() { if (_entered) _active.store(false, std::memory_order_release); }
			BlobSdkCallGuard(const BlobSdkCallGuard&) = delete;
			BlobSdkCallGuard& operator=(const BlobSdkCallGuard&) = delete;
			explicit operator bool() const noexcept { return _entered; }
		private:
			std::atomic<bool>& _active;
			bool _entered = false;
		};

		// Non-RT housekeeping mutates adapter metadata read by SDK/audio calls.
		// A nested message pump or an active reader must defer it, never wait.
		class ExclusivePluginCallGuard
		{
		public:
			explicit ExclusivePluginCallGuard(const IVstPlugin& plugin) noexcept : _plugin(plugin)
			{
				if (plugin._blobSdkActive.load(std::memory_order_acquire)) return;
				std::uint32_t expected = 0;
				_entered = plugin._stateAccess.compare_exchange_strong(expected, ExclusiveState, std::memory_order_acq_rel);
			}
			~ExclusivePluginCallGuard() { if (_entered) _plugin._ReleaseExclusive(); }
			ExclusivePluginCallGuard(const ExclusivePluginCallGuard&) = delete;
			ExclusivePluginCallGuard& operator=(const ExclusivePluginCallGuard&) = delete;
			explicit operator bool() const noexcept { return _entered; }
		private:
			const IVstPlugin& _plugin;
			bool _entered = false;
		};

		virtual void SendMidiPanicImmediately() noexcept
		{
			for (std::uint8_t channel = 0; channel < 16; ++channel)
				SendMidiEvent({0, static_cast<std::uint8_t>(0xb0u | channel), 123, 0}, true);
		}
	private:
		// Writers: rejected MIDI/processing guards only; editor and parameter
		// readers never request panic. Skipped processing conservatively recovers
		// possibly queued note-offs before the next block clears its events. Reader/reset: callback reentry;
		// scalar atomic, no ownership/destruction crosses the callback.
		mutable std::atomic<bool> _pendingMidiPanic{false};
		// Non-RT raw blob owner writes; SDK/editor guards and close timers read.
		// It marks activity, and does not replace raw callers' audio quiescence.
		mutable std::atomic<bool> _blobSdkActive{false};
		static constexpr std::uint32_t ExclusiveState = 0x80000000u;
		static void _NotifyMapChange() noexcept
		{
			++midi::PerformanceAutomation::MapRevision;
			++midi::PerformanceAutomation::Revision;
		}
		// The exclusive owner invalidates stale readers before release. Only
		// wake dispatch builders once Describe can see the complete new map.
		mutable bool _mapChanged = false;
		void _ReleaseExclusive() const noexcept
		{
			const auto changed = std::exchange(_mapChanged, false);
			_stateAccess.fetch_and(~ExclusiveState, std::memory_order_release);
			if (changed) _NotifyMapChange();
		}
		// A dormant Freeze slot owns its eventual processor for its entire
		// published lifetime. Use the same SDK guard and mailboxes as that
		// processor, while rack ownership and saved identities stay on the slot.
		virtual const IVstPlugin* _ControlEndpoint() const noexcept { return this; }
		const IVstPlugin& _ControlState() const noexcept
		{
			const auto plugin = _ControlEndpoint();
			return plugin ? *plugin : *this;
		}
		IVstPlugin& _MutableControlEndpoint() noexcept { return const_cast<IVstPlugin&>(_ControlState()); }
		std::atomic<IVstPlugin*> _rackSlot{nullptr};
		friend void PublishLastTouchedParameter(IVstPlugin*, unsigned int, float) noexcept;
		// Readers: callback/editor guards. Writer: UI state operation; atomics
		// serialize entry. Lifetime follows the owner snapshot, no RT reclamation.
		mutable std::atomic<std::uint32_t> _stateAccess{0};
		mutable std::atomic<std::uint64_t> _stateGeneration{0};
		std::atomic<bool> _audioEnabled{true};
		std::atomic<bool> _midiEnabled{true};
		std::atomic<std::uint64_t> _editRevision{0};
		// Editor and strip touches share one ordering at their origin.
		inline static std::atomic<std::uint64_t> _gestureCounter{0};
		mutable std::atomic<std::uint64_t> _controlGeneration{0}, _touchSequence{0};
		std::atomic<std::uint64_t> _touchGeneration{0};
		std::atomic<std::uint32_t> _touchId{0};
		struct PendingMovement
		{
			std::atomic<std::uint64_t> Version{0}, Consumed{0}, Cancelled{0}, Value{0}, Ticket{0}, Generation{0};
			bool Pending(std::uint64_t version) const noexcept
			{ return version != Consumed.load() && version != Cancelled.load(); }
		};
		std::atomic<unsigned> _controlCount{0};
		std::array<PendingMovement, MaxPendingControls> _pendingControls{};
		struct ControlValues
		{
			const std::vector<std::uint32_t> Ids;
			std::vector<std::atomic<std::uint32_t>> Values;
			explicit ControlValues(std::size_t count, std::vector<std::uint32_t> ids = {})
				: Ids(std::move(ids)), Values(count) {}
			std::atomic<std::uint32_t>* Find(std::uint32_t id) noexcept
			{
				if (Ids.empty()) return id < Values.size() ? &Values[id] : nullptr;
				const auto found = std::lower_bound(Ids.begin(), Ids.end(), id);
				return found != Ids.end() && *found == id ? &Values[found - Ids.begin()] : nullptr;
			}
		};
		mutable base::PublishedAudioSnapshot<ControlValues> _controlValues;
		// Unlisted SDK notifications still participate in Freeze edit detection.
		std::array<std::atomic<std::uint64_t>, 1024> _parameterValues{};
		std::string _stateId = utils::GetGuid();
	public:


		// Pre-initialise the plugin DLL on the UI thread before Load() runs on
		// the job thread. No-op (returns true) when not needed.
		// Must be called from the Win32 UI (message-pump) thread only.
		virtual bool PreInit(const std::wstring& path) = 0;

		// Load the plugin from path.
		// sampleRate, blockSize and numChannels are forwarded to the plugin.
		// Returns true on success.
		virtual bool Load(const std::wstring& path,
			float sampleRate,
			unsigned int blockSize,
			unsigned int numChannels,
			HostedLayoutMode layoutMode = HostedLayoutMode::Exact) = 0;

		// Unload the plugin and release all resources.
		// Do NOT call while ProcessBlock may be running.
		virtual void Unload() = 0;
		// UI/control owner only with processing, MIDI dispatch and job work excluded.
		// Stops processing, changes geometry, then resumes the existing processor.
		virtual bool ReconfigureAudioFormat(float sampleRate, unsigned int blockSize) { return !IsLoaded(); }

		// Process numSamples of mono audio in-place.  Real-time safe.
		virtual void ProcessBlock(float* monoBuf, int32_t numSamples) noexcept = 0;

		// Process numSamples of stereo audio in-place.  Real-time safe.
		virtual void ProcessBlockStereo(float* leftBuf, float* rightBuf, int32_t numSamples) noexcept = 0;

		// Process numSamples of an exact-match multichannel bus in-place.  Real-time safe.
		virtual void ProcessBlockMulti(float* const* channelBufs, int32_t numChannels, int32_t numSamples) noexcept = 0;

		// Set / get a plugin parameter by index. Real-time safe: a single opcode
		// dispatch into the hosted plugin, no allocation. Used by the audio-thread
		// automation player to drive parameters from recorded control curves.
		virtual void SetParameter(unsigned int index, float value) noexcept = 0;
		virtual float GetParameter(unsigned int index) const noexcept = 0;
		virtual void SetPlaybackParameter(unsigned int index, float value) noexcept { SetParameter(index, value); }
		virtual std::uint64_t EditRevision() const noexcept { return _editRevision.load(std::memory_order_acquire); }
		void MarkEdited() noexcept { _editRevision.fetch_add(1u, std::memory_order_release); }
		// SDK notifications can arrive from processing as well as the editor.
		// Publish the native ID and value together, including unmapped IDs.
		void ObserveParameter(std::uint32_t id, float value, bool deliberate) noexcept
		{
			if (!std::isfinite(value)) return;
			const auto normalized = std::clamp(value, 0.0f, 1.0f);
			const auto encoded = std::bit_cast<std::uint32_t>(normalized) | 0x80000000u;
			const auto values = _controlValues.borrow();
			if (!values.ReadSucceeded()) { if (deliberate) MarkEdited(); return; }
			if (values)
				if (const auto cell = values->Find(id))
				{
					if (cell->exchange(encoded, std::memory_order_relaxed) != encoded && deliberate) MarkEdited();
					return;
				}
			const auto entry = (std::uint64_t{id} << 32) | encoded;
			for (auto probe = 0u; probe < 8u; ++probe)
			{
				auto& cell = _parameterValues[(id + probe) % _parameterValues.size()];
				auto prior = cell.load(std::memory_order_relaxed);
				if (!prior && cell.compare_exchange_strong(prior, entry, std::memory_order_relaxed))
				{
					if (deliberate) MarkEdited();
					return;
				}
				if ((prior >> 32) != id) continue;
				if (cell.exchange(entry, std::memory_order_relaxed) != entry && deliberate) MarkEdited();
				return;
			}
			// A saturated cache must never hide an edit.
			if (deliberate) MarkEdited();
		}

		// Called once per block before ProcessBlock to supply host transport/tempo
		// context.  Real-time safe.  Default is a no-op (e.g. VST3 uses its own
		// mechanism).
		virtual void UpdateHostTime(const HostTimeState& /*state*/) noexcept {}

		// Start a new audio block for sample-accurate MIDI delivery. Real-time safe.
		virtual void BeginMidiBlock(std::uint32_t blockStartSample,
			std::uint32_t numSamples) noexcept = 0;

		// Queue a MIDI event for the current block. event.sampleOffset is an
		// absolute sample position. Real-time safe.
		virtual void SendMidiEvent(const midi::MidiEvent& event,
			bool isRealtime) noexcept = 0;

		// False means the fixed input queue rejected this event.
		virtual bool TrySendMidiEvent(const midi::MidiEvent& event, bool isRealtime) noexcept
		{
			SendMidiEvent(event, isRealtime);
			return true;
		}
		// Direct owners use this after acquiring the SDK call guard. Generated
		// link recovery must respect accepted direct notes and hold pedals.
		bool TrySendDirectMidiEvent(const midi::MidiEvent& event, bool isRealtime) noexcept;
		// Queried by the route owner after ProcessBlockMulti.
		virtual bool MidiBlockWasProcessed() const noexcept { return true; }
		bool RackMidiBlockWasProcessed() const noexcept { return !_missedMidiBlock && MidiBlockWasProcessed(); }
		virtual bool HasMidiOutput() const noexcept { return false; }

	protected:
		// Generated timestamps are relative to the current process call.
		void BeginGeneratedMidi() noexcept { _generatedCount = 0; _generatedOverflow = false; }
		void CopyGeneratedMidi(const IVstPlugin& source) noexcept
		{
			_generatedCount = source._generatedCount;
			_generatedOverflow = source._generatedOverflow;
			std::copy_n(source._generatedMidi.begin(), _generatedCount, _generatedMidi.begin());
		}
		void MarkGeneratedMidiOverflow() noexcept { _generatedOverflow = true; }
		bool CaptureGeneratedMidi(const midi::MidiEvent& event) noexcept
		{
			if (_generatedCount == _generatedMidi.size())
			{
				_generatedOverflow = true;
				return false;
			}
			_generatedMidi[_generatedCount++] = event;
			return true;
		}

	private:
		friend class VstChain;
		friend class io::FrozenSlot;
		static constexpr std::size_t GeneratedMidiCapacity = 256;
		static constexpr std::array<std::uint8_t, 3> HoldControllers{64, 66, 69};
		std::array<midi::MidiEvent, GeneratedMidiCapacity> _generatedMidi{};
		std::size_t _generatedCount = 0;
		bool _generatedOverflow = false;

		// Owned by the callback and retained with this receiver across rack publications.
		std::size_t _generatedMidiSources = 0;
		bool _generatedRouteReady = false;
		bool _missedMidiBlock = false; // Audio owner, paired with VstChain::BeginMidiBlock.
		struct HeldMidi
		{
			std::bitset<16 * 128> Notes;
			std::array<std::bitset<16>, HoldControllers.size()> Pedals;
			void Track(const midi::MidiEvent& event) noexcept;
		};
		HeldMidi _generatedHeld;
		HeldMidi _directHeld;
		bool _releaseGeneratedMidi = false;
		bool ReleaseGeneratedMidi(std::uint32_t blockStart) noexcept;
	public:

		// Non-RT host pump, also used when the editor is closed.
		virtual void PollPendingChanges() const noexcept {}

		// Open the plugin's GUI editor as a child of parentHwnd.
		// Must be called from the main/UI thread only.
		virtual bool OpenEditor(HWND parentHwnd) = 0;

		// Close the plugin's GUI editor.
		// Must be called from the main/UI thread only.
		virtual void CloseEditor() = 0;

		// Called periodically by the host's idle timer to let the plugin
		// update its editor GUI (VST2: dispatches effEditIdle; VST3: no-op).
		// Must be called from the main/UI thread only.
		virtual void IdleEditor() noexcept {}

		// Returns the size the editor requested, or {0,0} if no editor.
		virtual utils::Size2d GetEditorSize() const noexcept = 0;

		virtual bool IsLoaded() const noexcept = 0;
		virtual const std::string& Name() const noexcept = 0;

		virtual void SetBypassed(bool bypass) noexcept = 0;
		virtual bool IsBypassed() const noexcept = 0;
		bool AudioEnabled() const noexcept { return _audioEnabled.load(std::memory_order_relaxed); }
		bool MidiEnabled() const noexcept { return _midiEnabled.load(std::memory_order_relaxed); }
		void SetAudioEnabled(bool enabled) noexcept { _audioEnabled.store(enabled, std::memory_order_relaxed); }
		void SetMidiEnabled(bool enabled) noexcept { _midiEnabled.store(enabled, std::memory_order_relaxed); }

		// Advertised inherent processing latency in samples. VST2 reads
		// AEffect::initialDelay; VST3 reads a cached processor latency refreshed
		// off the callback after notifications. Real-time safe, with no dispatch.
		// Recorded rendering compensates path differences outside source cursors;
		// direct monitoring and NINJAM export retain their own timing domains.
		virtual int GetLatencySamples() const noexcept { return 0; }
		// Cached during adapter discovery, immutable while the instance is published.
		virtual RenderRole Role() const noexcept { return RenderRole::Unknown; }
		virtual MidiInputCapabilities MidiInput() const noexcept { return {}; }
		// Cached hosted layout established during Load; no SDK discovery.
		virtual bool StereoEffect() const noexcept { return Role() == RenderRole::Effect && HostedChannelCount() == 2; }
		virtual unsigned int HostedChannelCount() const noexcept { return 0u; }

		// Capture the full plugin state as an opaque byte blob.
		// VST2: uses effGetChunk (bank-level, index=0) when the plugin supports
		//        program chunks; otherwise serialises all parameters as float32.
		// Returns an empty vector when the plugin is not loaded or has no state.
		// Not RT-safe — call from a non-RT (job/UI) thread only.
		virtual std::vector<std::uint8_t> GetState() const { return {}; }

		// Restore plugin state from a blob previously returned by GetState().
		// No-op when the blob is empty or the plugin is not loaded.
		// Not RT-safe — call from a non-RT (job/UI) thread only.
		virtual void SetState(const std::vector<std::uint8_t>& /*blob*/) {}
		// Unpublished group preparation can reject the entire candidate on a bad blob.
		virtual bool TrySetState(const std::vector<std::uint8_t>& blob) { SetState(blob); return true; }
	};

	// Records the most recently host-automated plugin parameter so the UI thread
	// can wire it to a MIDI automation lane ("MIDI learn" target half), and so the
	// non-RT MIDI pump can record live editor-driven automation while automation
	// record mode is held.
	//
	// Threading: written on the audio/UI thread inside Vst2Plugin's
	// audioMasterAutomate host callback when the user touches a parameter in a
	// plugin editor; read on the non-audio (UI/action/job) thread when the user
	// presses the wire key or when the MIDI pump consumes editor-origin events.
	// Each field is independently atomic; readers must tolerate a brief torn
	// triple, which is acceptable because wiring only happens after the user
	// deliberately stops touching the control. Sequence is bumped (release) after
	// the triple is stored so a consumer that acquire-loads Sequence observes a
	// coherent Plugin/ParameterIndex/Value and can detect fresh events by change.
	struct LastTouchedParameter
	{
		std::atomic<IVstPlugin*>   Plugin{ nullptr };
		std::atomic<unsigned int>  ParameterIndex{ 0u };
		std::atomic<float>         Value{ 0.0f };
		std::atomic<std::uint64_t> Sequence{ 0u };
	};
	extern LastTouchedParameter _lastTouchedParam;

	// Publish a host automation touch event into the shared registry.
	// Writers store the triple first, then release-bump Sequence so readers can
	// acquire-load Sequence and observe coherent Plugin/ParameterIndex/Value.
	void PublishLastTouchedParameter(IVstPlugin* plugin,
		unsigned int parameterIndex,
		float value) noexcept;

	// Factory: creates the correct plugin type based on file extension.
	// Extension ".dll"  -> Vst2Plugin (VST2)
	// Any other extension (e.g. ".vst3") -> Vst3Plugin (VST3)
	std::shared_ptr<IVstPlugin> MakePluginForPath(const std::wstring& path);
	// Queue a plugin for destruction on the UI thread.
	// VST3 plugins must be destroyed on the UI (message-pump) thread to avoid
	// crashing the host.  Vst2Plugin may also be queued here for uniformity.
	// Safe to call from any thread.
	void QueueForUiThreadDestroy(std::shared_ptr<IVstPlugin> plugin);

	// Release queued plugins once their audio/editor/recovery pins have ended.
	// Must be called from the UI thread; retained entries are retried by the pump.
	// Returns the number of plugins released.
	std::size_t DrainUiThreadDestroyQueue() noexcept;
}
