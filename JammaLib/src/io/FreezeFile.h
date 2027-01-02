#pragma once

#include "JamFile.h"
#include "../vst/RackFreeze.h"
#include "../vst/VstChain.h"

namespace io
{
	// The descriptor lives on the first saved slot. It also describes the
	// dormant rack when the separate float asset has been lost.
	class FreezeFile
	{
	public:
		using Entries = std::vector<JamFile::VstEntry>;
		using PluginFactory = std::function<std::shared_ptr<vst::IVstPlugin>(const std::wstring&)>;
		struct Asset
		{
			std::string File, Header;
			std::shared_ptr<const vst::RackFreeze::Pass> Selection;
			std::string Bytes() const;
		};
		static bool Present(const Entries& entries) { return !entries.empty() && !entries.front().Frozen.empty(); }
		static bool Capture(std::vector<Asset>& assets, Entries& entries, const std::shared_ptr<vst::VstChain>& rack,
			const std::string& prefix, const std::string& owner, unsigned int rate, double baseline,
			const std::string& children = {});
		static std::shared_ptr<vst::VstChain> Read(const Entries& entries, const std::string& owner,
			const std::wstring& directory, const std::string& children = {}, float rate = 0.f,
			const std::string& legacyChildren = {});
		static std::string Routes(const std::array<midi::MidiChannelRoute, 16>& routes, const std::vector<int>& allowed);
		static std::string Children(const JamFile::LoopTake& take, bool legacy = false);
		static std::string Children(const JamFile::Station& station, bool legacy = false);
		static bool ValidAnchor(const vst::RackFreeze::Format& layout, const JamFile::LoopTake& take);
		static bool Activate(vst::VstChain& chain, float sampleRate, const PluginFactory& create = {});
		// Borrowed for quiescent export only. Null means a dormant slot has no original.
		static const vst::IVstPlugin* OriginalPlugin(const vst::IVstPlugin* slot) noexcept;
	private:
		static std::uint32_t Checksum(const char* bytes, std::size_t size) noexcept;
	};
}
