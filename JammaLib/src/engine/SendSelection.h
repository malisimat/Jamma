#pragma once

#include <memory>
#include <string>
#include <vector>

namespace base { class GuiElement; }
namespace audio { class SendGain; }
namespace engine
{
	class Station;
	class LoopTake;

	// Scene-owned resolution. An aliasing weak reference keeps MIDI movement
	// independent of hierarchy traversal and cannot prolong a removed source.
	struct SendSource
	{
		std::weak_ptr<Station> Owner;
		std::weak_ptr<LoopTake> Take;
		std::weak_ptr<audio::SendGain> Gain;
		std::string Scope, Id, Label;
		bool operator==(const SendSource& other) const
		{
			return Id == other.Id && Scope == other.Scope && Gain.lock() == other.Gain.lock()
				&& Owner.lock() == other.Owner.lock() && Take.lock() == other.Take.lock();
		}
		static SendSource Whole(const std::shared_ptr<Station>& station);
	};

	struct SendSelection
	{
		std::vector<SendSource> Sources;
		std::string Reason;
		bool Incomplete = false;
		static SendSelection Resolve(const std::vector<std::shared_ptr<Station>>& stations, unsigned depth,
			bool follow, const base::GuiElement* reference = nullptr,
			const audio::SendGain* direct = nullptr);
	};
}
