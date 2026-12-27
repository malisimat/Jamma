#pragma once
#include <cstdint>

namespace engine
{
	// UI-owned explicit apply requests. Hardware work has a separate admitted
	// revision; completion never consumes submissions made after that revision.
	struct DeviceSelectionSchedule
	{
		std::uint64_t Revision = 0u;
		std::uint64_t AttemptedRevision = 0u;
		void Submitted() noexcept
		{
			++Revision;
		}
		bool Eligible() const noexcept
		{
			return Revision != AttemptedRevision;
		}
		void Attempted(std::uint64_t admittedRevision) noexcept
		{
			AttemptedRevision = admittedRevision;
		}
	};
}
