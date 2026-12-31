#pragma once

#include "RigSnapshot.h"
#include <list>
#include <map>
#include <tuple>
#include <mutex>
#include <string_view>
#include "../actions/TouchAction.h"

namespace engine
{
	// Scene owns this producer-side controller. Trigger only sees prepared
	// records, an admission watermark and its own control-fence mailbox.
	class ManualTriggerRouting
	{
	public:
		struct View
		{
			std::uint64_t RigRevision = 0u;
			std::uint64_t Request = 0u;
			std::vector<std::string> Selected;
		};
		struct PhysicalEdge
		{
			TriggerSource Source;
			unsigned int Value; // Uses the effective MIDI channel for a new press.
			unsigned int State;
			unsigned int PhysicalValue; // Uses the original MIDI channel.
			const std::string& Device;
			std::int64_t TimeUsec;
			std::optional<std::uint32_t> MidiSample;
			std::optional<std::uint8_t> EffectiveStationChannel;
		};

		struct NormalDestination
		{
			std::weak_ptr<Trigger> Instance;
			KeyboardTriggerReceipt Receipt;
		};
		using NormalDispatch = std::function<void(std::vector<NormalDestination>*)>;

		void PublishRig(std::shared_ptr<const RigSnapshot> rig);
		std::shared_ptr<const View> Applied() const noexcept { return _applied.load(std::memory_order_acquire); }
		bool Toggle(std::uint64_t revision, const std::string& id);
		bool CanReorderRig(std::uint64_t revision);
		bool PrepareRigChange(std::uint64_t nextRevision);
		void Pump(const std::function<void(const RigSnapshot&)>& quiescentBoundary = {});
		void RetirePointers();
		void ResetAfterReadersStopped();
		void RetireEndpoint(TriggerSource source, std::optional<std::string_view> device,
			TriggerInputDomain domain, bool reset);
		bool Route(std::uint64_t revision, TriggerInputDomain domain, const PhysicalEdge& edge,
			bool allowPress, bool gateOpen, const NormalDispatch& normal, const NormalDispatch& normalPress = {});
		void ReleaseQuarantinedBeforeReorder(std::uint64_t revision, std::uint64_t eventRevision,
			const PhysicalEdge& edge);
		void RunNormal(std::uint64_t revision, const std::function<void()>& normal);
		actions::ActionResult Direct(const std::shared_ptr<Trigger>& instance, bool activate,
			std::uint64_t revision, const actions::TouchAction& action, bool gateOpen);

	private:
		struct Destination
		{
			std::shared_ptr<Trigger> Instance;
			ManualTriggerGesture Gesture;
			std::optional<actions::TriggerAction::MidiCaptureSource> CaptureMidiSource;
		};
		struct Batch
		{
			explicit Batch(std::size_t size) : Destinations(std::make_unique<Destination[]>(size)), Size(size) {}
			std::unique_ptr<Destination[]> Destinations;
			std::size_t Size;
			bool Released = false;
		};
		struct Hold
		{
			TriggerSource Source;
			std::string Device;
			unsigned int PhysicalValue;
			TriggerControl Control;
			std::uint64_t PressRevision;
			std::vector<TriggerBinding> Releases;
			std::vector<NormalDestination> NormalRecipients;
			Batch* Admitted = nullptr;
			bool Quarantined = false;
		};
		struct PointerHold
		{
			const Trigger* Instance;
			actions::TouchAction::TouchType Source;
			int Index;
			TriggerControl Control;
			Batch* Admitted = nullptr;
			bool Legacy = false;
		};

		static std::int64_t TimeUsec(const base::Action& action);
		static bool _MatchesRelease(const Hold& hold, const TriggerBinding& release, const PhysicalEdge& edge);
		Batch* _Prepare(std::optional<std::int64_t> previousRelease = {}, const PhysicalEdge* press = nullptr);
		bool _Queue(Batch& batch, TriggerControl control, TriggerEdge edge,
			TriggerInputDomain domain, std::int64_t time, std::optional<std::uint32_t> sample);
		void _Fence();
		void _PublishView();
		void _Collect();

		std::mutex _mutex;
		std::shared_ptr<const RigSnapshot> _rig;
		std::atomic<std::shared_ptr<const View>> _applied{std::make_shared<const View>()};
		std::vector<std::string> _requested;
		std::vector<std::size_t> _selected;
		std::list<Hold> _holds;
		using PhysicalControl = std::tuple<TriggerSource, std::string, unsigned int>;
		std::map<PhysicalControl, std::int64_t> _lastReleases;
		std::vector<PointerHold> _pointers;
		std::list<Batch> _batches;
		std::uint64_t _request = 0u;
		std::uint64_t _generation = 0u;
		std::uint64_t _rigChange = 0u;
		std::uint64_t _sequence = 0u;
		std::atomic<std::uint64_t> _committed{0u};
		bool _closing = false;
	};
}
