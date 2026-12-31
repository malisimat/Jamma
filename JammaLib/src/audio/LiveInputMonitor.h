#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace engine { class Station; }

namespace audio
{
	// Prepared rig data. The accepted rig keeps each target alive during rendering.
	struct LiveInputRoute
	{
		const engine::Station* Target = nullptr;
		unsigned int AdcChannel = 0u;
		unsigned int BusChannel = 0u;

		bool operator==(const LiveInputRoute&) const = default;
	};

	struct ProgramInputActivity
	{
		unsigned int Channel;
		std::span<const unsigned char> ActiveFrames;
	};

	// AudioHost owns both the block scratch and the audio-thread route fades.
	class LiveInputMonitor
	{
	public:
		static constexpr unsigned int MaxInputRoutes = 32u;
		static constexpr unsigned int MaxDacDestinations = 32u;
		static constexpr unsigned int FadeFrames = 64u;

		void Prepare(unsigned int outputChannels, unsigned int frameCapacity);
		bool BeginBlock(const float* input, unsigned int inputChannels, unsigned int frames,
			std::uint64_t rigRevision, std::span<const LiveInputRoute> routes) noexcept;
		bool SelectStation(const engine::Station* station) noexcept;
		bool SelectBus(unsigned int bus, std::uint64_t stationGeneration,
			std::span<const unsigned int> outputs, float masterGain, bool muted) noexcept;
		void MixBus(const float* busGains, float busGain, unsigned int frames, unsigned int offset) noexcept;
		const float* OutputChannel(unsigned int channel) const noexcept;
		// The returned views borrow the current block's routing activity.
		std::span<const ProgramInputActivity> ProgramInputs() const noexcept { return {_programInputs.data(), _programCount}; }
		void EndBlock(float* output, unsigned int outputChannels, unsigned int firstChannel = 0) noexcept;

	private:
		std::array<ProgramInputActivity, MaxInputRoutes * 2u> _programInputs{};
		std::vector<unsigned char> _programActivity;
		unsigned _programCount = 0;
		struct DacRoute
		{
			unsigned int Channel = 0u;
			bool Desired = false;
			float Level = 0.0f;
			float Step = 0.0f;
			unsigned int Remaining = 0u;

			void SetDesired(bool desired) noexcept;
			bool Silent() const noexcept { return !Desired && Remaining == 0u; }
		};

		struct InputRoute
		{
			LiveInputRoute Key;
			std::uint64_t StationGeneration = 0u;
			bool Desired = false;
			bool WasAudible = false;
			bool Seen = false;
			unsigned char* ProgramFrames = nullptr;
			unsigned int DacCount = 0u;
			std::array<DacRoute, MaxDacDestinations * 2u> Dacs;
		};

		void _UpdateInputs(std::span<const LiveInputRoute> routes) noexcept;
		void _UpdateOutputs(InputRoute& input, std::span<const unsigned int> outputs) noexcept;
		float* _TouchOutput(unsigned int channel) noexcept;
		unsigned char* _TouchProgramInput(InputRoute& route) noexcept;

		std::array<InputRoute, MaxInputRoutes * 2u> _routes;
		std::array<InputRoute*, MaxInputRoutes * 2u> _stationRoutes{};
		std::array<InputRoute*, MaxInputRoutes * 2u> _busRoutes{};
		unsigned int _routeCount = 0u;
		unsigned int _stationRouteCount = 0u;
		unsigned int _busRouteCount = 0u;
		std::uint64_t _rigRevision = 0u;
		bool _hasRigRevision = false;

		std::vector<float> _output;
		std::vector<unsigned char> _touched;
		std::vector<unsigned int> _touchedChannels;
		const float* _input = nullptr;
		unsigned int _inputChannels = 0u;
		unsigned int _frameCapacity = 0u;
		unsigned int _frames = 0u;
		float _masterGain = 1.0f;
	};
}
