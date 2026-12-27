#pragma once

#include "ProjectExporter.h"

namespace io
{
	class ReaperProjectExporter final : public ProjectExporter
	{
	public:
		using Confirm = std::function<bool(const std::vector<std::string>&)>;
		explicit ReaperProjectExporter(Confirm confirm = {}) : _confirm(std::move(confirm)) {}
		Result Export(const ProjectSnapshot& project, const std::filesystem::path& parent) const override;

	private:
		Confirm _confirm;
	};
}
