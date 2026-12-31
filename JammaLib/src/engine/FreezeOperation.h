#pragma once

#include "../vst/RackFreeze.h"
#include "Station.h"
#include <string>
namespace midi { class MidiLoop; }
namespace vst { class IVstPlugin; }

namespace vst { class VstChain; }
namespace engine
{
	class Station;
	class LoopTake;
	class Loop;

	// Structural side only. Resolve the actual accepted lane, never the
	// requested configuration or an editor's index in an older publication.
	class FreezeOperation
	{
	public:
		static std::shared_ptr<vst::VstChain> StationChain(const Station& station);
		static std::shared_ptr<vst::RackFreeze::Pass> PrepareEffects(Station& station,
			vst::VstChain& chain, std::uint64_t id, std::size_t available, std::string& reason);
		static std::shared_ptr<vst::RackFreeze::Pass> PreparePrivate(Station& station,
			vst::VstChain& chain, std::uint64_t id, std::size_t available, std::string& reason);
		struct Scope
		{
			Station* Bus;
			LoopTake* Take = nullptr;
			Loop* Leaf = nullptr;
			const midi::MidiLoop* Stream = nullptr;
			bool operator==(const Scope&) const = default;
		};
		struct Summary
		{
			unsigned int Total = 0u, Frozen = 0u;
			bool Direct = false, Missing = false, MissingPlugin = false;
			std::string Parent;
		};
		enum class Action { Freeze, Unfreeze };
		using Session = std::span<const std::shared_ptr<Station>>;

		static constexpr std::size_t SessionBytes = 512u * 1024u * 1024u;
		static Summary Inspect(Scope scope);
		static void PrepareInputs(Station::AudioState& state);
		static void CheckBeforeSave(const Station& station);
		static void WakeForRecording(Station& station, const LoopTake* source);
		static void WakeForMembership(Station& station, const LoopTake* removed = nullptr);
		static std::size_t Available(Session stations, std::size_t budget = SessionBytes);
		bool Start(Session stations, Scope scope, Action action);
		// Load only the next original, without holding the scene mutex across SDK entry.
		struct Activation
		{
			std::shared_ptr<vst::VstChain> Rack;
			float Rate;
			bool Ready = false;
		};
		std::shared_ptr<Activation> PendingActivation() const { return _activation; }
		void Tick(Session stations);
		void Cancel();
		void Cancel(Scope scope);
		float Fraction(Scope scope) const;
		bool Busy() const { return !_targets.empty(); }
		bool Includes(Scope scope) const;
		const std::string& Status() const { return _status; }
		std::string Progress() const;
		// Only the capture boundaries observed on this tick belong in the log.
		const std::string& CaptureNotice() const { return _captureNotice; }
	private:
		struct Target
		{
			Scope Owner;
			std::shared_ptr<vst::VstChain> Rack;
			std::string Name;
			Action Command = Action::Freeze;

			std::shared_ptr<vst::RackFreeze::Pass> Attempt;

			unsigned int Delay = 0;
			bool Automatic = false;
			bool CaptureAnnounced = false;
			std::uint64_t BeforeRetry = 0;
			std::vector<std::pair<std::weak_ptr<midi::MidiLoop>, std::uint64_t>> ArpInputs;
		};
		static std::vector<Target> Targets(Scope scope, bool descendants = false, bool displayNames = false);

		static std::string Covered(Scope scope);
		void _Finish(std::string failure = {});
		std::vector<Target> _targets;
		std::shared_ptr<Activation> _activation;
		std::string _status, _captureNotice;
		std::uint64_t _id = 0u;
	};
}
