#pragma once

#include "../vst/RackFreeze.h"
#include <string>

namespace vst { class VstChain; }
namespace engine
{
	class Station;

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
	};
}
