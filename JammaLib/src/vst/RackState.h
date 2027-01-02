#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "VstChain.h"
#include "RackMove.h"
#include "VstRackSlot.h"
#include "../base/Jammable.h"
#include "../actions/JobAction.h"
#include "../actions/ActionResult.h"
#include "../io/JamFile.h"

namespace vst
{
	struct RackGroupLoadResult
	{
		enum class Status { Pending, Ready, Failed };
		Status State = Status::Pending; // Access serialized by the Scene owner.
		unsigned int Channel = 0u;
		base::SelectDepth Depth = base::DEPTH_STATION;
		std::weak_ptr<IVstPlugin> FirstInstrument;
		std::weak_ptr<IVstPlugin> EditedPlugin;
		std::uint64_t TemplateRevision = 0u;
		std::string Diagnostic;
	};

	struct RackGroupLoad
	{
		using PluginFactory = std::function<std::shared_ptr<IVstPlugin>(const std::wstring&)>;
		struct Format
		{
			float SampleRate;
			unsigned int BlockSize, Channels;
			bool operator==(const Format&) const = default;
		};

		~RackGroupLoad();
		bool PrepareOnUiThread();
		PluginFactory CreatePlugin;
		std::optional<std::size_t> FailedSlot;
		std::string FailureReason;
		bool FormatRejected = false;
		Format TargetFormat{}; // Structural owner snapshots before UI preparation.
		std::shared_ptr<VstChain> PreparedChain; // Published back through the job queue.
		io::JamFile::VstRackGroup Configuration;
		std::vector<std::shared_ptr<IVstPlugin>> Processors;
		// Immutable edit source. Borrow matching processors without reinitializing them.
		std::shared_ptr<VstChain> ReuseChain;
		std::shared_ptr<VstChain> ReturnedChain;
		bool CaptureInitialState = false;
		std::vector<io::JamFile::VstEntry> InitialEntries;
		std::vector<std::shared_ptr<IVstPlugin>> LoadedProcessors;
		std::shared_ptr<VstChain> CaptureChain; // Immutable after dispatch.
		bool CaptureOnly = false;
		std::vector<io::JamFile::VstEntry> CapturedEntries;
		bool CaptureSucceeded = false; // Read after UI completion is queued.
		unsigned int CaptureAttempts = 0u;
		std::shared_ptr<RackGroupLoadResult> Result;
		unsigned int Depth = 0u;
		bool Restoring = false;
		bool Installed = false;
		bool Dispatched = false;
	private:
		std::shared_ptr<VstChain> _PrepareChain(const std::vector<io::JamFile::VstEntry>& entries);
	};

	// Non-audio rack metadata, queued identities and chain staging. The caller
	// publishes prepared audio topology and owns routing consequences/UI lifetime.
	class RackState
	{
	public:
		static constexpr std::size_t MaxRackPlugins = io::JamFile::MaxActiveRackPlugins;
		static constexpr std::size_t MaxRackDestinations = 64u;
		// Copied under the caller's serialized structural operation; never retained.
		struct Format
		{
			float SampleRate;
			unsigned int BlockSize, Channels;
			std::uint64_t MaxChildLatency;
		};
		// Startup only, before any callback or editing jobs.
		void RestoreFrozen(const std::vector<io::JamFile::VstEntry>& entries, std::shared_ptr<VstChain> chain)
		{
			_vstSavedEntries = entries;
			_vstChain.store(std::move(chain));
			++_rackRevision;
		}
		std::shared_ptr<VstChain> ActiveChain() const noexcept { return _vstChain.load(std::memory_order_acquire); }
		const std::shared_ptr<VstChain>& StagedChain() const noexcept { return _backVstChain; }
		bool CommitChain();
		bool MoveSlot(const RackMove& move, const std::string& ownerId);
		std::pair<std::vector<actions::JobAction>, std::vector<actions::JobAction>> TakePendingJobs();
		bool LoadVstPlugin(std::wstring path, std::vector<std::uint8_t> initialState, std::size_t retiredDestinations);
		VstRackSlot GetVstRackSlot() const;
		std::vector<VstRackSlot> GetVstRackSlots(std::size_t offset = 0u, std::size_t count = MaxRackPlugins) const;
		bool LoadManagedVstSlot(std::wstring path, const std::string& retryIdentity, bool discardOnFailure, std::size_t retiredDestinations);
		bool TakeFailedInteractiveVstLoad(const std::string& identity);
		bool UnloadManagedVstPlugin(const std::string& identity);
		void UnloadVstPlugin(std::size_t index);
		std::shared_ptr<IVstPlugin> GetVstPlugin(std::size_t index) const;
		std::size_t RackSlotCount() const;
		std::string RackDiagnostic() const;
		std::optional<std::vector<int>> SetMidiChannelRoutes(std::array<midi::MidiChannelRoute,16> routes,
			std::uint64_t revision, const std::vector<int>& allowedMidiChannels);
		// Focused validation shared by Station, Take and audio-Loop routing owners.
		static std::optional<std::vector<int>> ValidateChannelRoutes(
			std::array<midi::MidiChannelRoute,16>& routes,
			const std::array<midi::MidiChannelRoute,16>& prior,
			const std::vector<VstRackSlot>& slots, const std::vector<int>& allowed,
			std::string& diagnostic);
		bool ClearChannelRoutes(std::uint16_t removedMask);
		const std::array<midi::MidiChannelRoute,16>& ChannelRoutes() const { return _midiChannelRoutes; }
		std::uint64_t Revision() const noexcept { return _rackRevision.load(); }
		bool PendingForProject() const
		{
			std::scoped_lock lock(_slotsMutex);
			return !_requests.empty() || _vstJobsPending.load() || _flipVstChain.load();
		}
		bool Inactive() const noexcept { return _rackInactive; }
		bool LatencySuspended() const noexcept { return _rackLatencySuspended; }
		static bool LatencyFeasible(const VstChain& chain, std::uint64_t maxChildLatency) noexcept;
		bool UpdateLatencyFeasibility(bool feasible, bool canResume);
		bool RemoveInactiveRackSlot(std::size_t ordinal, std::uint64_t revision);
		bool ClearInactiveRackRoutes(std::uint64_t revision);
		bool RecoverRack(std::uint64_t revision, std::size_t retiredDestinations);
		bool LoadVstPluginSynchronously(io::JamFile::VstEntry saved, const Format& format,
			const std::string& ownerName, const std::function<void()>& chainReady, bool retainUnavailable = true);
		// A nonempty serialized state can fail to decode. Only unpublished processors
		// use this path. nullptr means there was no failure.
		static const char* RestoreUnpublishedState(IVstPlugin& plugin,
			const std::vector<std::uint8_t>& state, bool stateExpected);
		std::vector<io::JamFile::VstEntry> VstEntries(const SavedStateLookup* savedState = nullptr) const;
		// The caller snapshots the entries and chain together, then releases its
		// metadata lock before invoking plugin state APIs.
		static std::vector<io::JamFile::VstEntry> SaveEntries(const VstChain* chain,
			std::vector<io::JamFile::VstEntry> entries, const SavedStateLookup* savedState);
		enum class StateCapture { UiThread, ReadersStopped, RackCopy };
		static bool CaptureEntries(const VstChain& chain, std::vector<io::JamFile::VstEntry>& entries,
			StateCapture capture = StateCapture::UiThread, const SavedStateLookup* savedState = nullptr);
		static std::optional<unsigned int> NextGroupChannel(unsigned int last, std::uint16_t occupied) noexcept;
		using GroupPublication = std::function<bool(const std::shared_ptr<VstChain>&, const std::array<midi::MidiChannelRoute, 16>&)>;
		bool StageGroup(const io::JamFile::VstRackGroup& group, const std::shared_ptr<VstChain>& chain,
			std::size_t retiredDestinations, const GroupPublication& publish = {});
		static void AssignGroupIdentities(std::vector<io::JamFile::VstEntry>& entries);
		actions::ActionResult OnAction(actions::JobAction action, const Format& format, const std::string& ownerName,
			std::size_t retiredDestinations);
		void RestoreSaved(const std::vector<io::JamFile::VstEntry>& entries, std::array<midi::MidiChannelRoute,16> routes, bool inactive);
		static void RetireChain(std::shared_ptr<VstChain> chain);
		void RetireChainsOnUiThread() const;
        void ClearAfterReadersStopped();
        void ResetAfterReadersStopped();
        bool StageCompatibleJob(actions::JobAction& action);

    private:
        struct Request { std::string Id,Slot; actions::JobAction::JobType Type; };
        std::vector<Request> _requests; // Structural owner, exact outstanding work only.
        void _StageRequestLocked(actions::JobAction& action);
        bool _OwnsRequestLocked(const actions::JobAction& action) const;
        void _FinishRequestLocked(const actions::JobAction& action);
		// VST insert chain applied after all LoopTakes are mixed down,
		// just before each channel is sent to the output AudioMixer.
		// Published atomically for lock-free audio-thread reads.
		std::atomic<std::shared_ptr<vst::VstChain>> _vstChain;
		std::shared_ptr<vst::VstChain> _backVstChain;
		std::atomic<bool> _flipVstChain{ false };

		// Pending load/unload requests staged by LoadVstPlugin / UnloadVstPlugin.
		// Read only on the job thread (from OnAction(JobAction)).
		// Each entry carries the plugin path and an optional VST2 initial-state blob.
		std::vector<actions::JobAction> _pendingVstLoads;
		std::vector<actions::JobAction> _pendingVstUnloads;
		// Access is guarded by _slotsMutex in both directions.
		mutable std::mutex _slotsMutex;
		std::vector<io::JamFile::VstEntry> _vstSavedEntries;
		// Job-side removals are applied to live cables by CommitChanges before
		// publishing the matching replacement chain and MIDI destinations.
		std::vector<std::string> _pendingDeletedVstRouteIds; // _slotsMutex.
		// Serialized structural owner writes; UI/export reads under Scene's owner
		// lock. Audio sees only prepared lists/policy in its immutable snapshot.
		std::array<midi::MidiChannelRoute, 16> _midiChannelRoutes{};
		std::atomic<std::uint64_t> _rackRevision{1u}; // UI/job metadata publication; audio never reads.
		std::vector<std::string> _pendingRackIds; // _slotsMutex; completion clears by identity.
		std::vector<std::string> _failedInteractiveVstLoads; // Bounded UI notices, _slotsMutex.
		bool _rackInactive = false; // Reconstruction/structural owner; raw saved entries remain exportable.
		bool _rackLatencySuspended = false; // Structural owner; callback sees prepared empty delivery.
		std::string _rackDiagnostic; // Structural owner/UI under existing Scene lock.
		// UI stages requests, job completes them. Audio never reads this counter.
		std::atomic<unsigned int> _vstJobsPending{ 0u };
	};
}
