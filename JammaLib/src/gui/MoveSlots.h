#pragma once

#include <algorithm>
#include <cmath>
#include <vector>

namespace gui
{
	// Indices always refer to the press snapshot. Positive coordinates run in
	// display order, including beyond either end of the visible list.
	class MoveSlots
	{
	public:
		static std::vector<int> Order(int count, const std::vector<int>& moving, int delta)
		{
			std::vector<int> order(count, -1);
			const int remaining = count - static_cast<int>(moving.size());
			delta = std::clamp(delta, -count, count);
			for (int i = 0; i < static_cast<int>(moving.size()); ++i)
				order[std::clamp(moving[i] + delta, i, remaining + i)] = moving[i];

			auto mover = moving.begin();
			int source = 0;
			for (auto& slot : order)
			{
				if (slot >= 0) continue;
				while (mover != moving.end() && *mover == source) { ++source; ++mover; }
				slot = source++;
			}
			return order;
		}

		MoveSlots(std::vector<float> centres, std::vector<int> moving, int grabbed) :
			_centres(std::move(centres)), _moving(std::move(moving)), _grabbed(grabbed),
			_position(_centres[grabbed])
		{
			const int count = static_cast<int>(_centres.size());
			const int remaining = count - static_cast<int>(_moving.size());
			_firstSlot = static_cast<int>(std::find(_moving.begin(), _moving.end(), grabbed) - _moving.begin());
			_lastSlot = remaining + _firstSlot;
			_min = static_cast<int>(_moving.size()) - 1 - _moving.back();
			_max = remaining - _moving.front();
			_order = Order(count, _moving, 0);
		}
		const auto& Current() const { return _order; }
		int Delta() const { return _delta; }
		bool CanStep(int direction) const { return direction < 0 ? _delta > _min : _delta < _max; }
		float GrabbedPosition() const
		{
			if (_position <= _centres[_firstSlot]) return static_cast<float>(_firstSlot);
			if (_position >= _centres[_lastSlot]) return static_cast<float>(_lastSlot);
			const int next = static_cast<int>(std::upper_bound(_centres.begin(), _centres.end(), _position) - _centres.begin());
			return next - 1 + (_position - _centres[next - 1]) / (_centres[next] - _centres[next - 1]);
		}
		bool Travel(float pixels)
		{
			const auto before = _delta;
			_position = std::clamp(_position + pixels, _Centre(_min), _Centre(_max));
			while (_delta < _max && _position > _Threshold(_delta, 1)) ++_delta;
			while (_delta > _min && _position < _Threshold(_delta, -1)) --_delta;
			if (before == _delta) return false;
			_order = Order(static_cast<int>(_centres.size()), _moving, _delta);
			return true;
		}
		bool Step(int direction)
		{
			return CanStep(direction) && Travel(_Centre(_delta + direction) - _position);
		}
	private:
		float _Centre(int delta) const
		{
			const int slot = _grabbed + delta;
			const int last = static_cast<int>(_centres.size()) - 1;
			if (slot < 0) return _centres.front() + slot * (_centres[1] - _centres[0]);
			if (slot > last) return _centres.back() + (slot - last) * (_centres[last] - _centres[last - 1]);
			return _centres[slot];
		}
		float _Threshold(int delta, int direction) const
		{
			const float a = _Centre(delta), b = _Centre(delta + direction);
			return (a + b) * 0.5f + direction * std::min(3.0f, std::abs(b - a) * 0.1f);
		}
		std::vector<float> _centres;
		std::vector<int> _moving, _order;
		int _grabbed, _min, _max, _firstSlot, _lastSlot, _delta = 0;
		float _position;
	};
}
