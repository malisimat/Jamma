#pragma once

#include "StereoLinks.h"
#include "AudioMixer.h"
#include "../base/PublishedAudioSnapshot.h"

namespace audio
{
	// One publisher per structural bank. Retired render states pin their own bank.
	class RackMix
	{
	public:
		using Routes = std::vector<std::vector<unsigned>>;
		struct View
		{
			std::vector<double> Gains;
			std::shared_ptr<const Routes> Outputs;
			const double* Target(unsigned i) const noexcept
			{
				return i < Gains.size() ? &Gains[i] : nullptr;
			}
		};

		void Publish(std::vector<double> gains, const StereoRows* rows = nullptr)
		{
			if (rows)
			{
				auto routes = std::make_shared<Routes>();
				for (const auto& row : *rows) routes->emplace_back(row.begin(), row.end());
				_outputs = std::move(routes);
			}
			_snapshot.store(std::make_shared<View>(std::move(gains), _outputs));
			if (!_seeded)
			{
				_audio = _snapshot.borrow();
				_seeded = true;
			}
		}

		const View& Read() noexcept
		{
			auto lease = _snapshot.borrow();
			if (lease) _audio = std::move(lease);
			return *_audio.get();
		}
		void Collect() { _snapshot.collect(); }

	private:
		std::shared_ptr<const Routes> _outputs;
		base::PublishedAudioSnapshot<const View> _snapshot;
		base::PublishedAudioSnapshot<const View>::Lease _audio;
		bool _seeded = false;
	};
}
