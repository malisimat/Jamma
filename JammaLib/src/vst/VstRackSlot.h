#pragma once
#include "IVstPlugin.h"

namespace vst
{
	// UI/job metadata only; never queried by the audio callback.
	struct VstRackSlot
	{
		bool Pending = false;
		bool Failed = false;
		std::wstring Path;
		std::string Identity;
		std::string GroupId;
		std::shared_ptr<IVstPlugin> Plugin;
	};
}
