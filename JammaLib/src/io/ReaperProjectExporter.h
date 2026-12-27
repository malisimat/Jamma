#pragma once

#include "ProjectExporter.h"

namespace io
{
	class ReaperProjectExporter final : public ProjectExporter
	{
	public:
		using Confirm = std::function<bool(const std::vector<std::string>&)>;
		struct Publication
		{
			std::vector<std::string> Omissions;
			std::function<Result(bool)> Finish;
		};
		// Own the captured project until the window has a dialog decision.
		static Publication Prepare(ProjectSnapshot project, std::filesystem::path parent);
		explicit ReaperProjectExporter(Confirm confirm = {}) : _confirm(std::move(confirm)) {}
		Result Export(const ProjectSnapshot& project, const std::filesystem::path& parent) const override;

	private:
		Confirm _confirm;
	};
}
