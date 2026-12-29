#pragma once

#include "ProgramFx.h"

namespace audio
{
	// One auxiliary sum before each parent mixer. Every child already has
	// its own mixer, material delay and rack. Only the missing parent time
	// remains here, shared across all children routed to the same bus.
	class ChildSend
	{
	public:
		struct Buffer
		{
			struct Channel
			{
				std::vector<float> Samples;
				unsigned Write = 0, Valid = 0, Tail = 0;
				bool Written = false;
			};
			Buffer(unsigned channels, unsigned delay);
			~Buffer();
			float* Input(unsigned bus) noexcept;
			const float* Output(unsigned bus) noexcept;
			std::vector<Channel> Buses;
			unsigned Delay, Reported = 0, Frames = 0;
			std::uint64_t LastBlock = 0, Epoch = 0;
			ProgramFx* Fx = nullptr;
			size_t Bytes = 0;
		};
		// Scene writer only. Failure suspends isolated sends without affecting R.
		void Prepare(size_t channels, unsigned delay, unsigned reported);
		bool Available() const { return _buffer.has_value(); }
		using Lease = base::PublishedAudioSnapshot<Buffer>::Lease;
		Lease Begin(ProgramFx* fx, unsigned frames, unsigned latency) const noexcept;
	private:
		base::PublishedAudioSnapshot<Buffer> _buffer;
		inline static std::atomic<size_t> _bytes{0};
	};

	// Borrowed for just one mixer write. Fades are already in the source
	// samples. The downstream fader curve applies only to the isolated sum.
	struct SendTap
	{
		ProgramFx* Fx;
		ChildSend::Buffer* Parent;
		const float* Children;
		float Master;
		bool Own;
		void Write(unsigned bus, const float* samples, float gain, unsigned frames,
			unsigned offset, const float* fades, float route = 1.f) const noexcept;
	};
}
