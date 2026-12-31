#pragma once
#include "RigCoordinator.h"
#include "TakeRemovalRequest.h"
#include <algorithm>

namespace engine
{
	// Scene serializes all controller access with its off-callback scene mutex.
	// UI owns request/consent; job owns boundary progress; UI commits presentation.
	// Strong pins are released on UI after the audio/input acknowledgements.
	class StationManagement
	{
	public:
		using Inventory = std::vector<std::shared_ptr<Station>>;
		struct Material
		{
			std::shared_ptr<LoopTake> Take;
			std::string Id;
			std::vector<TakeRemovalRequest::Child> Children;
			bool Recording;
			bool operator==(const Material&) const = default;
		};
		using Contents = std::vector<std::vector<Material>>;
		enum class Validation { Ready, Confirm, Stale, FinalStation, RackBusy };
		bool Busy() const noexcept { return Candidate || NeedsConfirmation; }
		void Capture(Inventory targets, std::uint64_t revision)
		{
			Cancel();
			Targets = std::move(targets);
			for (const auto& station : Targets) Ids.push_back(station->Id());
			Revision = revision;
			Scope = CurrentScope();
		}
		Contents CurrentScope() const
		{
			Contents result;
			for (const auto& station : Targets)
			{
				auto& takes = result.emplace_back();
				for (const auto& take : station->GetLoopTakeSnapshot())
					takes.push_back({take, take->Id(), TakeRemovalRequest::Inventory(*take, true),
						take->IsArmed() || take->HasPendingTriggerCapture()});
			}
			return result;
		}
		bool Includes(const std::shared_ptr<Station>& station) const
		{ return std::ranges::find(Targets, station) != Targets.end(); }
		Validation Validate(const Inventory& stations, std::uint64_t revision, bool consent) const
		{
			if (Targets.empty() || Revision != revision) return Validation::Stale;
			for (size_t i = 0; i < Targets.size(); ++i)
				if (Targets[i]->IsRemote() || Targets[i]->MembershipRemoving() || Targets[i]->Id() != Ids[i] ||
					std::ranges::find(stations, Targets[i]) == stations.end()) return Validation::Stale;
			if (LocalCount(stations) <= Targets.size()) return Validation::FinalStation;
			if (std::ranges::any_of(Targets, &Station::HasPendingMembershipRackWork)) return Validation::RackBusy;
			if (Scope != CurrentScope() || (!consent && (Targets.size() > 1 || !Scope.front().empty())))
				return Validation::Confirm;
			return Validation::Ready;
		}
		static size_t LocalCount(const std::vector<std::shared_ptr<Station>>& stations)
		{ return std::count_if(stations.begin(), stations.end(), [](const auto& s) { return s && !s->IsRemote(); }); }
		void Cancel() { Targets.clear(); Ids.clear(); Scope.clear(); Revision = 0u; Reordering = NeedsConfirmation = false; }
		void Finish()
		{
			Candidate.reset();
			Added.reset();
			Cancelled.clear();
			Cancel();
			ReceiverIndex = 0u;
			ReceiverRequested = CancellationStarted = Committed = NeedsConfirmation = Failed = false;
		}
		std::vector<std::shared_ptr<LoopTake>> Cancelled;
		Inventory Targets;
		std::vector<std::string> Ids;
		Contents Scope;
		size_t ReceiverIndex = 0u;
		bool ReceiverRequested = false;
		bool Reordering = false;
		std::uint64_t Revision = 0u;
		RigCoordinator::SnapshotPtr Candidate;
		std::shared_ptr<Station> Added;
		bool CancellationStarted = false;
		bool Committed = false;
		bool Failed = false;
		bool NeedsConfirmation = false;
	};
}
