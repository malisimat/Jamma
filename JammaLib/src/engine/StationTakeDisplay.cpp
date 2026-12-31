#include "Station.h"
#include <algorithm>
#include <unordered_map>

using namespace engine;

const Station::Takes& Station::GetLoopTakesInDisplayOrder()
{
	_RefreshTakeDisplay();
	return _displayTakes;
}

void Station::_ArrangeChildren()
{
	_RefreshTakeDisplay(true);
}

bool Station::_RefreshTakeDisplay(bool resize)
{
	const auto generation = LoopTakeRevision();
	if (_displayGeneration == generation)
	{
		if (resize) _LayoutTakes();
		return true;
	}
	const auto snapshot = _LoopTakeSnapshotState();
	if (!snapshot || snapshot->Generation != generation) return false;

	Takes current;
	std::unordered_map<std::string, size_t> byId;
	for (const auto& weak : snapshot->Members)
	{
		auto take = weak.lock();
		if (!take || take->IsCaptureCancelled()) return false;
		byId.emplace(take->Id(), current.size());
		current.push_back(std::move(take));
	}
	Takes next;
	next.reserve(current.size());
	for (const auto& id : _displayIds)
	{
		const auto found = byId.find(id);
		if (found != byId.end() && current[found->second])
			next.push_back(std::move(current[found->second]));
	}
	// Newly recorded siblings always follow the surviving display sequence.
	for (auto& take : current) if (take) next.push_back(std::move(take));
	std::vector<std::string> ids;
	for (const auto& take : next) ids.push_back(take->Id());
	if (snapshot != _LoopTakeSnapshotState() || generation != LoopTakeRevision()) return false;
	_displayGeneration = generation;
	_displayIds = std::move(ids);
	_displayTakes = std::move(next);
	++_displayRevision;
	_LayoutTakes();
	return true;
}

bool Station::ReorderTakes(std::uint64_t membership, std::uint64_t revision, const std::vector<std::string>& ids)
{
	if (!_RefreshTakeDisplay() || membership != _displayGeneration || revision != _displayRevision ||
		ids.size() != _displayIds.size() || ids == _displayIds || IsRemote()) return false;
	std::unordered_map<std::string, std::shared_ptr<LoopTake>> remaining;
	for (const auto& take : _displayTakes)
		if (take->IsCaptureCancelled() || !remaining.emplace(take->Id(), take).second) return false;
	Takes next;
	next.reserve(ids.size());
	for (const auto& id : ids)
	{
		auto take = remaining.extract(id);
		if (take.empty()) return false;
		next.push_back(std::move(take.mapped()));
	}
	// The last stable read is the acceptance point. A subsequent capture
	// reconciles against this order and cannot be overwritten by this move.
	const auto snapshot = _LoopTakeSnapshotState();
	if (!snapshot || snapshot->Generation != membership || membership != LoopTakeRevision()) return false;
	_displayIds = ids;
	_displayTakes = std::move(next);
	++_displayRevision;
	_LayoutTakes();
	return true;
}

void Station::RestoreTakeDisplayOrder(const std::vector<std::string>& ids)
{
	// Called once after all surviving children have been reconstructed.
	if (_RefreshTakeDisplay() && !ids.empty())
		ReorderTakes(_displayGeneration, _displayRevision, ids);
}

std::optional<Station::TakeExport> Station::CopyTakesForExport()
{
	if (!_RefreshTakeDisplay()) return {};
	const auto snapshot = _LoopTakeSnapshotState();
	if (!snapshot || snapshot->Generation != _displayGeneration) return {};
	TakeExport copy{_displayGeneration, {}, _displayIds};
	for (const auto& weak : snapshot->Members)
	{
		auto take = weak.lock();
		if (!take || take->IsCaptureCancelled()) return {};
		copy.Storage.push_back(std::move(take));
	}
	if (snapshot != _LoopTakeSnapshotState() || copy.Generation != LoopTakeRevision()) return {};
	return copy;
}

void Station::_LayoutTakes()
{
	auto numTakes = (unsigned int)_displayTakes.size();

	auto takeHeight = _CalcTakeHeight(_sizeParams.Size.Height, numTakes);
	utils::Size2d takeSize = { _sizeParams.Size.Width - (2 * _Gap.Width), static_cast<unsigned int>((std::max)(1, static_cast<int>(takeHeight) - 2 * static_cast<int>(_Gap.Height))) };

	auto takeCount = 0;
	for (auto& take : _displayTakes)
	{
		take->SetPosition({ 0, (int)(_Gap.Height + (takeCount * takeHeight)) });
		const auto size = take->GetSize();
		if (size.Width != takeSize.Width || size.Height != takeSize.Height) take->SetSize(takeSize);
		take->SetModelPosition({ 0.0f, (float)(takeCount * takeHeight), 0.0f });
		take->SetModelScale(1.0);

		takeCount++;
	}
}
