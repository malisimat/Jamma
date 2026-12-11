#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>
#include "../base/PublishedAudioSnapshot.h"

namespace audio
{
	class AudioMixer;

	// One publisher per mixer bank. Playback and the dry monitor consume the same revision.
	class StationOutputRoutes
	{
	public:
		struct View
		{
			struct Bus
			{
				std::vector<unsigned int> Playback;
				std::vector<unsigned int> Monitor;
			};
			std::uint64_t Revision = 0u;
			std::vector<Bus> Buses;
		};

		void Publish(std::span<const std::shared_ptr<AudioMixer>> mixers, std::string_view stationName);
		std::shared_ptr<StationOutputRoutes> BuildForMixerBank(
			std::span<const std::shared_ptr<AudioMixer>> mixers, std::string_view stationName) const;
		void Collect();
		const View* ReadAtAudioBoundary() noexcept;

	private:
		base::PublishedAudioSnapshot<const View> _routes;
		// The Station's audio state pins the bank. Destroy the lease before its publisher.
		base::PublishedAudioSnapshot<const View>::Lease _audioRoutes;
		std::atomic<std::uint64_t> _revision{0u};
		static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
		std::uint64_t _nextRevision = 1u;
	};
}
