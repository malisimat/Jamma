#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <span>
#include <optional>
#include <utility>
#include "../midi/PerformanceAutomation.h"
#include "../io/JamFile.h"
#include "../base/PublishedAudioSnapshot.h"
#include "../vst/VstChain.h"

namespace audio
{
	// The target belongs to the source. Only the DAC reader advances the ramp.
	class SendGain
	{
	public:
		// Scene writer only. A playing lane owns this source even between pulses.
		bool Automated = false;
		bool InUse() const noexcept { return Automated || Value() > 0.f; }
		void Set(float gain) noexcept
		{
			Schedule(gain, 0u, false, 0, false);
		}
		// UI/job calls serialized by Scene. A packed last value recovers a full
		// ring, including an explicit zero, without producer-side dequeue.
		void Schedule(float gain, std::uint32_t sample, bool insert, std::uint64_t ticket = 0, bool manual = true) noexcept;
		float Value() const noexcept
		{
			const auto word = _latest.load();
			const auto readback = _readback.load();
			if ((word >> 32) == (readback >> 32) && (readback & 0x80000000u))
				return std::bit_cast<float>(static_cast<std::uint32_t>(readback) & 0x7fffffffu);
			return std::bit_cast<float>(static_cast<std::uint32_t>(word));
		}
		bool Replay(const midi::PerformanceAutomation::Route* route, float* out, unsigned frames, unsigned ramp,
			std::uint32_t start) noexcept;
		// Scene-owned reset point changes only on load or successful save.
		float SavedValue = 0.f;
		void SeedAfterDrain(float value) noexcept
		{
			SavedValue = value;
			RestartAfterDrain(value);
		}
		void RestartAfterDrain(float value) noexcept
		{
			ClearAfterDrain();
			_applied = value;
			_consumed = _latest = std::bit_cast<std::uint32_t>(value);
		}
		void ClearAfterDrain() noexcept
		{
			_edges.Clear();
			_readback = _consumed = _latest = _overflowTime = 0;
			_resumed = false;
			_hold = 0;
			_applied = 0;
			ResetRamp();
		}
		// Save writer only, after the audio reader and receipt queue drain.
		bool PendingInsertAfterDrain(const midi::PerformanceReceipts& receipts) const
		{
			for (std::size_t i = 0, count = _edges.Size(); i < count; ++i)
				if (const auto ticket = _edges.At(i).Ticket; ticket && receipts.Pinned(ticket)) return true;
			return false;
		}
		auto Drops() const noexcept { return _edges.DroppedCount(); }
		void Render(float* envelope, unsigned int frames, unsigned int ramp, std::uint32_t start) noexcept;
		bool Pending() const noexcept { return _consumed != _latest.load(); }
		void ResetRamp() noexcept { _current = _target = _step = 0.f; _remaining = 0; }
		float Next(float target, unsigned int duration) noexcept;
		void Admit(std::uint64_t epoch, std::uint64_t block) noexcept
		{
			_resumed = _epoch != epoch || _lastBlock + 1 != block;
			_lastBlock = block;
			if (_resumed) { _epoch = epoch; _hold = 0; ResetRamp(); }
		}
		bool Silent() const noexcept { return _current == 0.f && !_remaining; }
	private:
		friend class AudioHostRealtimeTestAccess;
		struct Edge { std::uint64_t Word; std::uint32_t Sample; std::uint64_t Ticket; bool Manual; };
		midi::MidiQueue<64, Edge> _edges;
		// Overflow keeps all 32 sample bits (zero is valid), a manual flag
		// and the low 31 serial bits to match the gain across publication.
		static constexpr std::uint64_t OverflowManual = 1ull << 63;
		static constexpr std::uint64_t OverflowSerial = 0x7fffffff00000000ull;
		std::atomic<std::uint64_t> _latest{0}, _overflowTime{0}, _readback{0};
		unsigned _hold = 0;
		std::uint64_t _consumed = 0;
		float _applied = 0;
		float _current = 0.f, _target = 0.f, _step = 0.f;
		unsigned int _remaining = 0;
		std::uint64_t _epoch = 0, _lastBlock = 0;
		bool _resumed = false;
	};

	class ProgramFx
	{
	public:
		static constexpr unsigned int MaxSlots = 8;
		// One interleaved delay for all synchronous DACs. The click is a
		// separate mono timeline, mixed equally onto all DACs after processing.
		struct Alignment
		{
			Alignment(unsigned delay, unsigned channels, unsigned capacity = 0);
			void SetDelay(unsigned delay, unsigned ramp) noexcept;
			void Process(float* output, unsigned frames) noexcept;
			void DelayClick(float* mono, unsigned frames) noexcept;
			unsigned Channels, Capacity, Delay, Previous, Ramp = 1;
			unsigned DryTransition = 0, ClickTransition = 0;
			std::vector<float> Dry, Click;
			size_t DryHead = 0, ClickHead = 0;
		};
		struct Geometry
		{
			unsigned Channels = 0;
			bool Drained = false;
			unsigned OtherDelay = 0;
		};
		struct Rack
		{
			std::shared_ptr<vst::VstChain> Chain;
			unsigned int Rate = 0, Block = 0, Latency = 0;
			std::shared_ptr<Alignment> Delay;
			std::atomic<bool> Enabled{false};
		};
		// Structural writers and collection serialized by the Scene lock.
		// A chain is sealed before publication. Slot edits build a new chain.
		bool Publish(std::shared_ptr<vst::VstChain> chain, unsigned int rate, unsigned int block, Geometry format);
		bool Publish(std::shared_ptr<vst::VstChain> chain, unsigned int rate, unsigned int block)
		{ return Publish(std::move(chain), rate, block, {}); }
		bool ReconfigureAfterDrain(unsigned rate, unsigned block, unsigned channels, unsigned otherDelay = 0);
		unsigned Latency() const noexcept { return _latency.load(); }
		void DelayClick(float* mono, unsigned frames) noexcept;
		auto Current() const { return _rack.load(); }
		void Collect() { _rack.collect(); }
		void ClearAfterDrain();
		~ProgramFx();
		// Configuration is Scene-owned. SDK state capture and initial load run
		// under the session writer, without a Scene lock or active audio.
		io::JamFile::Performance Configuration;
		std::string ParkedReason;
		void SetSlots(std::vector<io::JamFile::VstEntry> slots);
		bool Capture(io::JamFile::Performance& out) const;
		using PluginFactory = decltype(&vst::MakePluginForPath);
		// Returns a diagnostic for a retained but unavailable rack.
		std::string Restore(io::JamFile::Performance settings, unsigned int rate, unsigned int block, unsigned channels,
			unsigned otherDelay = 0, PluginFactory create = nullptr);
		midi::PerformanceAutomation Automation;
		SendGain Trim, MonitorSend;
		std::atomic<float> InputPeak{0.f}, ReturnPeak{0.f};
		std::atomic<bool> Fault{false};

		explicit ProgramFx(bool serial = false);
		// Host-owned racks share storage admission and one published delay.
		void Link(ProgramFx& master, std::atomic<unsigned>& programDelay) noexcept;
		// During initial negotiation retain rejected graphs until the driver
		// choice is final. Admission remains closed through FinishLoadAfterDrain.
		void FinishLoadAfterDrain(bool accepted);
		void PreparedStartFailed() noexcept;
		bool RetryPairOnUiThread(unsigned rate, unsigned block, unsigned channels, PluginFactory create = nullptr);
		std::string ReconfigurePairAfterDrain(unsigned rate, unsigned block, unsigned channels, bool loading = false);
		bool BeginPair(unsigned channels, unsigned frames, unsigned rate, unsigned block, std::uint32_t start) noexcept;
		// One audio reader. BeginSource reuses the same envelope across all buses.
		bool Begin(unsigned int channels, unsigned int frames, unsigned int rate, unsigned int block, std::uint32_t start = 0, unsigned otherDelay = 0) noexcept;
		bool BeginSource(SendGain& send) noexcept;
		std::uint64_t BlockSerial() const noexcept { return _blockSerial; }
		std::uint64_t SendEpoch() const noexcept { return _sendEpoch; }
		float* ProgramChannel(unsigned bus) noexcept { return bus < 2 ? (bus ? _right : _left).data() : nullptr; }
		float SourceGain(unsigned frame) const noexcept { return _envelope[frame]; }
		void Tap(std::span<const unsigned int> outputs, const float* samples, float scale,
			unsigned int count, unsigned int offset) noexcept;
		void Finish(float* output, const vst::HostTimeState& time) noexcept;
		void FinishMaster(float* output, const vst::HostTimeState& time, const midi::PerformanceAutomation& controls) noexcept;
	private:
		std::optional<unsigned> _Inspect(unsigned channels, unsigned frames, unsigned rate, unsigned block) noexcept;
		bool _HasHistoryFor(unsigned delay) const noexcept;
		void _AdoptDelay(unsigned delay, unsigned rate) noexcept;
		bool _Begin(std::optional<unsigned> reported, unsigned frames, unsigned rate, std::uint32_t start) noexcept;
		void _PrimeReturn(unsigned delay) noexcept;
		bool _Completed(vst::VstChain::ProgramResult result) noexcept;
		static unsigned _HistoryFrames(unsigned channels) noexcept;
		static bool _DelayFits(unsigned latency, unsigned rate, Geometry format) noexcept;
		std::optional<std::pair<unsigned, unsigned>> _rejectedFormat;
		bool _deviceRejected = false;
		std::string _Restore(unsigned rate, unsigned block, unsigned channels, unsigned otherDelay, PluginFactory create);
		struct FormatFailure { ProgramFx* Bus; const char* Reason; };
		FormatFailure _PreparePair(unsigned rate, unsigned block, unsigned channels,
			const std::shared_ptr<Rack>& fx, const std::shared_ptr<Rack>& insert);
		bool _Configure(const std::shared_ptr<Rack>& current, unsigned rate, unsigned block);
		bool _Prepare(std::shared_ptr<vst::VstChain> chain, unsigned rate, unsigned block, Geometry format, std::shared_ptr<Rack>& next, bool pairing = false);
		void _Install(std::shared_ptr<Rack> next, bool drained, bool pairing = false);
		void _SetRackSettings(io::JamFile::Performance& settings, bool enabled) const;
		const bool _serial;
		std::atomic<unsigned> _latency{0};
		ProgramFx* _partner = nullptr;
		std::atomic<unsigned>* _programDelay = nullptr;
		unsigned _alignFrames = 0, _prime = 0, _returnFade = 0;
		base::PublishedAudioSnapshot<Rack> _rack;
		base::PublishedAudioSnapshot<Rack>::Lease _active;
		std::vector<float> _left, _right, _envelope;
		unsigned int _channels = 0, _frames = 0, _ramp = 1;
		std::uint32_t _start = 0;
		bool _enabled = false;
		bool _quarantined = false; // callback only, cleared by a prepared revision
		bool _formatDirty = false; // device writer only
		std::uint64_t _sendEpoch = 1, _blockSerial = 0;
	};
}
