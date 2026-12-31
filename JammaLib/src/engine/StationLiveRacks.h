#pragma once

#include "../vst/RackState.h"

namespace midi { class MidiLoop; }

namespace engine
{
	class Loop;
	class LoopTake;
	class Station;
	class StationLiveRacksTestAccess;

	// Serialized Station owner only. Owns live rack preparation, capture
	// reservations and handoffs, and the successor/return job lifecycle.
	// Station owns routing and publishes the render graph for each transaction.
	class StationLiveRacks
	{
	public:
		struct LiveRackGroup
		{
			io::JamFile::VstRackGroup Configuration;
			std::shared_ptr<vst::VstChain> Chain; // Null while restoring or unavailable.
		};
		const std::vector<LiveRackGroup>& LiveRackGroups(base::SelectDepth depth) const;
		bool RemoveLiveRackGroup(base::SelectDepth depth, const std::string& groupId);
		// Jam export uses the stopped-reader plugin state API on the job owner.
		std::optional<std::vector<io::JamFile::VstRackGroup>> LiveRackEntriesAfterReadersStopped(base::SelectDepth depth,
			const vst::SavedStateLookup* savedState = nullptr) const;
		std::vector<actions::JobAction> TakeRackGroupJobs();
		std::vector<std::shared_ptr<vst::RackGroupLoadResult>> TakeAutomaticRackLoadResults();
		std::vector<std::shared_ptr<vst::IVstPlugin>> TakeRetiredRackEditors()
		{
			return std::exchange(_retiredRackEditors, {});
		}
		bool CanRetryCapturedRacks(const std::shared_ptr<LoopTake>& take) const;
		bool RetryCapturedRacks(const std::shared_ptr<LoopTake>& take);
		bool SetRackTemplate(std::vector<io::JamFile::VstEntry> entries);
		io::JamFile::VstRackMode RackMode() const noexcept { return _rackMode; }
		bool SetRackMode(io::JamFile::VstRackMode mode);
		static base::SelectDepth RackDepthForMode(io::JamFile::VstRackMode mode) noexcept;
		const std::optional<std::vector<io::JamFile::VstEntry>>& RackTemplate() const noexcept { return _rackTemplate; }
		const std::string& RackTemplateDiagnostic() const noexcept { return _rackTemplateDiagnostic; }
		std::shared_ptr<vst::RackGroupLoadResult> InstantiateRackTemplate();
		const std::optional<LiveRackGroup>& ActiveRackTemplate() const noexcept { return _activeRackTemplate; }
		std::uint64_t ActiveRackTemplateRevision() const noexcept { return _activeRackTemplateRevision; }
		bool TemplateChannelReserved(unsigned int zeroBasedChannel) const noexcept;
		bool ActiveRackHasMidiInstrument() const
		{
			return _activeRackTemplate && _activeRackTemplate->Chain && _FirstTemplateInstrument(*_activeRackTemplate->Chain).has_value();
		}
		bool SetActiveRackTemplateChannel(const std::string& groupId, std::uint64_t revision, unsigned int channel);
		std::shared_ptr<vst::RackGroupLoadResult> EditActiveRackTemplate(std::vector<io::JamFile::VstEntry> entries);
		// Window or job owner under the Scene lock.
		bool HasPendingRackWorkForSave() const;
		bool KeepsCaptureOwners(const LoopTake& take, const std::vector<std::shared_ptr<Loop>>& audio,
			const std::vector<std::shared_ptr<midi::MidiLoop>>& streams) const;
		bool CaptureActiveRackAfterReadersStopped(const vst::SavedStateLookup* savedState,
			std::optional<io::JamFile::VstRackGroup>& output) const;
	private:
		friend class Station;
		friend class StationLiveRacksTestAccess;
		explicit StationLiveRacks(Station& station) noexcept : _station(station) {}
		StationLiveRacks(const StationLiveRacks&) = delete;
		StationLiveRacks& operator=(const StationLiveRacks&) = delete;

		void RestoreRackTemplates(std::optional<std::vector<io::JamFile::VstEntry>> rackTemplate,
			std::vector<io::JamFile::VstRackGroup> liveTakeRacks, std::vector<io::JamFile::VstRackGroup> liveLoopRacks,
			io::JamFile::VstRackMode mode = io::JamFile::VstRackMode::SharedStation,
			std::optional<io::JamFile::VstRackGroup> activeRack = {}, bool adoptLegacyRack = true);

		void RetireChains() const;
		void ClearAfterReadersStopped();
		bool Reconfigure(float sampleRate, unsigned int blockSize);
		bool RemoveTake(const std::shared_ptr<LoopTake>& take, bool returnRack);
		bool RoutesAvailable(const std::array<midi::MidiChannelRoute, 16>& current,
			const std::array<midi::MidiChannelRoute, 16>& proposed);
		std::uint16_t _OccupiedRackChannels(const LoopTake* removedTake = nullptr) const;
		Station& _station;
		io::JamFile::VstRackMode _rackMode = io::JamFile::VstRackMode::SharedStation;
		std::optional<std::vector<io::JamFile::VstEntry>> _rackTemplate;
		enum class ActiveRackLoad { Edit, Restore, Successor, Promote, Return };
		std::optional<LiveRackGroup> _activeRackTemplate;
		std::vector<io::JamFile::VstEntry> _initialTemplateEntries;
		std::uint64_t _activeRackTemplateRevision = 1u;
		std::shared_ptr<vst::RackGroupLoad> _activeRackLoad;
		ActiveRackLoad _activeRackLoadKind = ActiveRackLoad::Edit;
		std::optional<base::SelectDepth> _legacyTemplateDepth;
		void _AdoptAvailableLegacyTemplate();
		void _ArmUnassignedTemplate();
		std::shared_ptr<vst::RackGroupLoadResult> _QueueActiveRack(ActiveRackLoad kind,
			io::JamFile::VstRackGroup group, std::shared_ptr<vst::VstChain> source = {});
		void _CompleteActiveRack(const std::shared_ptr<vst::RackGroupLoad>& load);
		bool _PromoteActiveRack(std::optional<LiveRackGroup> replacement);
		static std::optional<std::size_t> _FirstTemplateInstrument(const vst::VstChain& chain);
		std::shared_ptr<vst::RackGroupLoadResult> _QueueLiveRackCopy(base::SelectDepth depth,
			std::vector<io::JamFile::VstEntry> entries, std::shared_ptr<vst::VstChain> source = {},
			unsigned int excludedChannel = 0u);
		std::array<std::vector<LiveRackGroup>, 3> _liveRackGroups;
		std::array<unsigned int, 3> _lastRackGroupChannels{};
		std::vector<std::shared_ptr<vst::RackGroupLoad>> _rackGroupLoads;
		using TransferVisitor = std::function<void(const std::shared_ptr<vst::VstChain>&, bool mono, std::size_t ingress)>;
		void VisitTransferredRacks(const TransferVisitor& visit) const;
		void VisitPendingStreams(const LoopTake& take,
			const std::function<void(const std::shared_ptr<midi::MidiLoop>&)>& visit) const;
		struct TransferredMonitor
		{
			std::shared_ptr<vst::IVstPlugin> Plugin;
			unsigned int Channel;
		};
		std::optional<TransferredMonitor> TransferredMonitorFor(const std::shared_ptr<vst::VstChain>& chain) const;
		void _ReportCaptureAdmissionFailure(const char* diagnostic);

		struct CapturedRack
		{
			std::weak_ptr<LoopTake> Take;
			std::weak_ptr<Loop> AudioLoop;
			std::weak_ptr<midi::MidiLoop> Stream;
			std::weak_ptr<vst::IVstPlugin> Monitor;
			std::weak_ptr<vst::VstChain> Installed;
			std::shared_ptr<vst::VstChain> Source;
			std::shared_ptr<vst::RackGroupLoad> Job;
			std::uint64_t OwnerRevision = 0u;
			std::size_t IngressIndex = 0u;
			base::SelectDepth Depth = base::DEPTH_STATION;
			unsigned int Channel = 0u;
			bool AudioOwner = false;
			bool ActiveTemplate = false;
			bool SharedTemplate = false;
			bool CopyForSharedPlayback = false;
			bool Retry = false;
		};
		std::vector<CapturedRack> _capturedRacks;
		struct TakeRackReturn
		{
			std::weak_ptr<LoopTake> Take;
			std::weak_ptr<vst::VstChain> Chain;
			std::uint64_t TakeRackRevision;
			io::JamFile::VstRackGroup Rack;
			std::vector<io::JamFile::VstEntry> InitialEntries;
			std::vector<io::JamFile::VstEntry> LiveEntries;
			std::weak_ptr<vst::RackGroupLoad> Successor;
			std::string SuccessorGroup;
		};
		std::optional<TakeRackReturn> _takeRackReturn;
		std::uint64_t _returnRackAfterGeneration = 0u;
		bool _ReturnDitchedTakeRack(const std::shared_ptr<LoopTake>& take);
		std::shared_ptr<midi::MidiLoop> _AdmitCapturedRack(const std::shared_ptr<LoopTake>& take, const std::shared_ptr<vst::VstChain>& chain,
			base::SelectDepth routeDepth, unsigned int channel, const std::optional<std::string>& device, bool hasAudio);
		bool _HandOffCapturedRack(CapturedRack& capture, const vst::RackGroupLoad* capturedState = nullptr);
		void _FinalizeAcceptedRackCaptures();
		void _DeferFailedHandoff(CapturedRack& capture);
		void _QueueRestoredMidiStreamRacks(const std::shared_ptr<LoopTake>& take);
		void _CompleteCapturedRack(CapturedRack& capture, const std::shared_ptr<vst::VstChain>& chain,
			const std::shared_ptr<vst::IVstPlugin>& instrument);
		std::vector<std::shared_ptr<vst::RackGroupLoadResult>> _automaticRackLoadResults;
		std::vector<std::shared_ptr<vst::IVstPlugin>> _retiredRackEditors;
		void _ReportAutomaticRackFailure(base::SelectDepth depth, const std::string& diagnostic);
		std::string _rackTemplateDiagnostic;
		void _CompleteRackGroup(const std::shared_ptr<vst::RackGroupLoad>& load);
		void _CancelRackGroupLoads(bool preserveActiveLoad = false);
	};
}
