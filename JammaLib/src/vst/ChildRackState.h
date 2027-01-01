#pragma once

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "../actions/JobAction.h"
#include "../base/PublishedAudioSnapshot.h"
#include "../midi/MidiChannelList.h"
#include "RackMove.h"
#include "VstRackSlot.h"

namespace vst
{
	// Shared slot, job and MIDI routing owner for the serial racks on Loop and LoopTake.
	// The engine owner supplies the hosted format and publishes routing topology.
	class ChildRackState
	{
	public:
		struct Format
		{
			float SampleRate;
			unsigned int BlockSize;
			unsigned int Channels;
			HostedLayoutMode Layout;
		};

		// Startup only, before any callback or editing jobs.
		void RestoreFrozen(const std::vector<io::JamFile::VstEntry>& entries, std::shared_ptr<VstChain> chain)
		{
			_vstSavedEntries = entries;
			_vstChain.store(std::move(chain));
			++_rackRevision;
		}
		std::shared_ptr<VstChain> ActiveChain() const { return _vstChain.load(); }
		base::PublishedAudioSnapshot<VstChain>::Lease BorrowChain() const noexcept { return _vstChain.borrow(); }
		void Collect() { _vstChain.collect(); }
		void RetireChains() const;
		void UnloadAll();
		bool ReconfigureVstFormat(float sampleRate, unsigned int blockSize);
		bool TransferCapturedRack(ChildRackState& target, std::string streamId);
		void ReleaseReturnedRack(const std::shared_ptr<VstChain>& chain);

		std::string LoadVstPlugin(std::wstring path, std::vector<std::uint8_t> initialState);
		bool LoadManagedVstPlugin(std::wstring path, const std::string& identity);
		bool LoadVstPluginSynchronously(io::JamFile::VstEntry saved, Format format, const std::string& ownerId, bool retainUnavailable = true);
		void UnloadVstPlugin(std::size_t index);
		bool UnloadManagedVstPlugin(const std::string& identity);
		bool OnAction(actions::JobAction action, Format format, const std::string& ownerId);
		bool CommitChain();
		bool PendingForProject() const
		{
			std::scoped_lock lock(_slotsMutex);
			return _PendingChangesLocked();
		}
		void AppendPendingJobs(std::vector<actions::JobAction>& jobs, const std::string& ownerId,
			base::ActionReceiver& receiver);

		std::vector<io::JamFile::VstEntry> VstEntries(const SavedStateLookup* savedState) const;
		std::shared_ptr<IVstPlugin> GetVstPlugin(std::size_t index) const;
		VstRackSlot GetVstRackSlot() const;
		std::vector<VstRackSlot> GetVstRackSlots(std::size_t offset = 0u) const;
		bool MoveSlot(const RackMove& move, RackMove::Scope scope, const std::string& ownerId);
		std::uint64_t Revision() const noexcept { return _rackRevision.load(std::memory_order_acquire); }
		using MidiRoutes = std::array<midi::MidiChannelRoute, 16>;
		// The structural owner serializes these reads, including during the graph publish
		// inside InstallCapturedRack. Audio reads the separately published graph.
		const std::vector<int>& AllowedMidiChannels() const noexcept { return _midiRouting.Channels; }
		std::uint16_t AllowedMidiChannelMask() const noexcept { return _midiRouting.Mask; }
		const MidiRoutes& ChannelRoutes() const noexcept { return _midiRouting.Routes; }
		const std::string& CapturedMidiStreamId() const noexcept { return _midiRouting.CapturedStream; }
		// Session restore sets the stream identity before the rack is published.
		void RestoreCapturedMidiStreamId(std::string streamId) { _midiRouting.CapturedStream = std::move(streamId); }
		void SetAllowedMidiChannels(const std::vector<int>& channels);
		bool SetMidiChannelRoutes(MidiRoutes routes, std::uint64_t revision);
		bool RestoreMidiRouting(const std::vector<int>& channels, MidiRoutes routes);
		bool InstallCapturedRack(const io::JamFile::MidiStreamRack& rack, unsigned int channel,
			std::string streamId, const std::shared_ptr<VstChain>& chain, const std::function<bool()>& publish);

	private:
		std::shared_ptr<VstChain> _StagedOrActiveChain() const;
		std::string _QueueLoadLocked(std::wstring path, std::vector<std::uint8_t> initialState,
			std::string identity, const std::string& retrySlot = {});
		bool _PendingChangesLocked() const noexcept;
		std::optional<io::JamFile::VstEntry> _BeginLoad(const actions::JobAction& action);
		bool _Load(actions::JobAction action, Format format, const std::string& ownerId);
		bool _Unload(const actions::JobAction& action);

		base::PublishedAudioSnapshot<VstChain> _vstChain;
		std::shared_ptr<VstChain> _backVstChain;
		std::atomic<bool> _flipVstChain{ false };
		// Published chain leases remain bounded. Job/UI writers use this lock to
		// keep staged chain and on-disk slot metadata aligned.
		mutable std::mutex _slotsMutex;
		std::vector<io::JamFile::VstEntry> _vstSavedEntries;
		struct MidiRouting
		{
			std::vector<int> Channels = midi::AllMidiChannels;
			std::uint16_t Mask = midi::AllMidiChannelMask;
			MidiRoutes Routes{};
			std::string CapturedStream;
		};
		MidiRouting _midiRouting;
		std::vector<std::string> _pendingDeletedVstRouteIds;
		std::vector<actions::JobAction> _pendingVstLoads;
		std::vector<actions::JobAction> _pendingVstUnloads;
		struct Request
		{
			actions::JobAction::JobType Type;
			std::string Identity;
			std::string RetrySlot; // The old slot ID can differ from the queued replacement ID.
			bool Started = false;

			bool Matches(const actions::JobAction& action) const noexcept
			{
				return !Started && Type == action.JobActionType && Identity == action.VstIdentity
					&& action.VstManaged == !RetrySlot.empty();
			}
		};
		std::unordered_map<std::string, Request> _requests;
		std::atomic<std::uint64_t> _rackRevision{ 1u };
	};
}
