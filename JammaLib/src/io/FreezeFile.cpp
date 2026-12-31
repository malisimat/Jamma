#include "FreezeFile.h"
#include "../engine/FreezeOperation.h"
#include "../vst/RackState.h"
#include "../utils/StringUtils.h"
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>

namespace io
{
	// Stable slot identity keeps accepted routing and automation reserved.
	// Prepare the original off audio so the first live note and editor can use it.
	class FrozenSlot final : public vst::IVstPlugin
	{
	public:
		JamFile::VstEntry Saved;
		vst::RenderRole Kind{};
		vst::MidiInputCapabilities Input{};
		unsigned int Width = 0, Block = 0;
		int Delay = 0;
		bool Mono = false, Output = false;
		std::string Label;

		~FrozenSlot() override
		{
			if (_owner)
			{
				_owner->_rackSlot.store(nullptr, std::memory_order_release);
				vst::QueueForUiThreadDestroy(std::move(_owner));
			}
		}

		bool Activate(float rate, const FreezeFile::PluginFactory& create)
		{
			if (_owner) return true;
			const auto path = utils::DecodeUtf8(Saved.Path);
			std::error_code ec;
			if (!std::filesystem::exists(path, ec)) return false;
			auto plugin = create ? create(path) : vst::MakePluginForPath(path);
			if (!plugin) return false;
			plugin->SetStateId(StateId());
			if (!plugin->PreInit(path) || !plugin->Load(path, rate, Block ? Block : constants::MaxBlockSize,
				Mono ? 1u : Width, Mono ? vst::HostedLayoutMode::MonoFlexible : vst::HostedLayoutMode::Exact)
				|| vst::RackState::RestoreUnpublishedState(*plugin, Saved.DecodeState(), !Saved.State.empty())
				|| plugin->Role() != Kind || plugin->GetLatencySamples() != Delay
				|| (plugin->HostedChannelCount() && plugin->HostedChannelCount() != Width))
			{
				vst::QueueForUiThreadDestroy(std::move(plugin));
				return false;
			}
			plugin->SetAudioEnabled(AudioEnabled());
			plugin->SetMidiEnabled(MidiEnabled());
			plugin->RefreshControlValues();
			plugin->_rackSlot.store(this, std::memory_order_release);
			_owner = std::move(plugin);
			_ready.store(_owner.get(), std::memory_order_release);
			_NotifyMapChange();
			return true;
		}
		bool PreInit(const std::wstring&) override { return false; }
		bool Load(const std::wstring&, float, unsigned int, unsigned int, vst::HostedLayoutMode) override { return false; }
		void Unload() override { if (auto p = Real()) p->Unload(); }
		bool ReconfigureAudioFormat(float rate, unsigned int block) override
		{
			Block = block;
			return !_owner || _owner->ReconfigureAudioFormat(rate, block);
		}
		void ProcessBlock(float* a, int n) noexcept override
			{ if (auto p = Real()) { p->ProcessBlock(a, n); CopyGeneratedMidi(*p); } }
		void ProcessBlockStereo(float* a, float* b, int n) noexcept override
			{ if (auto p = Real()) { p->ProcessBlockStereo(a, b, n); CopyGeneratedMidi(*p); } }
		void ProcessBlockMulti(float* const* a, int c, int n) noexcept override
			{ if (auto p = Real()) { p->ProcessBlockMulti(a, c, n); CopyGeneratedMidi(*p); } }
		void SetParameter(unsigned int i, float v) noexcept override { if (auto p = Real()) p->SetParameter(i, v); }
		void SetPlaybackParameter(unsigned int i, float v) noexcept override { if (auto p = Real()) p->SetPlaybackParameter(i, v); }
		std::uint64_t EditRevision() const noexcept override
			{ auto p = Real(); return IVstPlugin::EditRevision() + (p ? p->EditRevision() : 0u); }
		float GetParameter(unsigned int i) const noexcept override { auto p = Real(); return p ? p->GetParameter(i) : 0.f; }
		std::string ProgramClass() const override { auto p = Real(); return p ? p->ProgramClass() : std::string{}; }
		std::optional<Control> Describe(std::uint32_t id) const override
			{ auto p = Real(); return p ? p->Describe(id) : std::nullopt; }
		bool ResolveControl(std::uint32_t id, unsigned int& index) const noexcept override
			{ auto p = Real(); return p && p->ResolveControl(id, index); }
		void UpdateHostTime(const vst::HostTimeState& t) noexcept override { if (auto p = Real()) p->UpdateHostTime(t); }
		void BeginMidiBlock(std::uint32_t start, std::uint32_t count) noexcept override
			{ if (auto p = Real()) p->BeginMidiBlock(start, count); }
		void SendMidiEvent(const midi::MidiEvent& e, bool rt) noexcept override { if (auto p = Real()) p->SendMidiEvent(e, rt); }
		bool TrySendMidiEvent(const midi::MidiEvent& e, bool rt) noexcept override
			{ auto p = Real(); return p && p->TrySendMidiEvent(e, rt); }
		void SendMidiPanicImmediately() noexcept override { if (auto p = Real()) p->SendMidiPanicImmediately(); }
		bool MidiBlockWasProcessed() const noexcept override { auto p = Real(); return p && p->MidiBlockWasProcessed(); }
		bool HasMidiOutput() const noexcept override { return Output; }
		void PollPendingChanges() const noexcept override { if (auto p = Real()) p->PollPendingChanges(); }
		bool OpenEditor(HWND w) override { auto p = Real(); return p && p->OpenEditor(w); }
		void CloseEditor() override { if (auto p = Real()) p->CloseEditor(); }
		void IdleEditor() noexcept override { if (auto p = Real()) p->IdleEditor(); }
		utils::Size2d GetEditorSize() const noexcept override { auto p = Real(); return p ? p->GetEditorSize() : utils::Size2d{}; }
		bool IsLoaded() const noexcept override { auto p = Real(); return !p || p->IsLoaded(); }
		const std::string& Name() const noexcept override { auto p = Real(); return p ? p->Name() : Label; }
		void SetBypassed(bool b) noexcept override { if (auto p = Real()) p->SetBypassed(b); }
		bool IsBypassed() const noexcept override { auto p = Real(); return p && p->IsBypassed(); }
		int GetLatencySamples() const noexcept override { auto p = Real(); return p ? p->GetLatencySamples() : Delay; }
		vst::RenderRole Role() const noexcept override { return Kind; }
		vst::MidiInputCapabilities MidiInput() const noexcept override { return Input; }
		unsigned int HostedChannelCount() const noexcept override { return Width; }
		std::vector<std::uint8_t> GetState() const override { auto p = Real(); return p ? p->GetState() : Saved.DecodeState(); }
		bool TrySetState(const std::vector<std::uint8_t>& blob) override { auto p = Real(); return p && p->TrySetState(blob); }
		bool HasPendingEditorEdits() const noexcept override { auto p = Real(); return p && p->HasPendingEditorEdits(); }
		IVstPlugin* Real() const noexcept { return _ready.load(std::memory_order_acquire); }
	private:
		const IVstPlugin* _ControlEndpoint() const noexcept override { return Real(); }
		std::shared_ptr<IVstPlugin> _owner;
		std::atomic<IVstPlugin*> _ready{};
	};
}

using namespace io;

const vst::IVstPlugin* FreezeFile::OriginalPlugin(const vst::IVstPlugin* slot) noexcept
{
	if (const auto frozen = dynamic_cast<const FrozenSlot*>(slot)) return frozen->Real();
	return slot;
}

bool FreezeFile::Activate(vst::VstChain& chain, float rate, const PluginFactory& create)
{
	const auto pass = chain.Freeze().Current();
	if (!pass || !(rate > 0.0f)) return false;
	bool available = true;
	for (auto i = 0u; i < chain.NumPlugins(); ++i)
		if (auto slot = std::dynamic_pointer_cast<FrozenSlot>(chain.GetPlugin(i)); slot && !slot->Activate(rate, create)) available = false;
	return available && (!pass->SampleRate || rate == pass->SampleRate);
}

std::uint32_t FreezeFile::Checksum(const char* bytes, std::size_t size) noexcept
{
	std::uint32_t value = 2166136261u;
	for (auto i = std::size_t{0}; i < size; ++i) value = (value ^ static_cast<unsigned char>(bytes[i])) * 16777619u;
	return value;
}

std::string FreezeFile::Asset::Bytes() const
{
	std::string result = Header + "\n";
	const auto& samples = Selection->Audio.Samples;
	result.append(reinterpret_cast<const char*>(samples.data()), samples.size() * sizeof(float));
	const auto check = Checksum(result.data(), result.size());
	result.append(reinterpret_cast<const char*>(&check), sizeof(check));
	return result;
}

bool FreezeFile::ValidAnchor(const vst::RackFreeze::Format& layout, const JamFile::LoopTake& take)
{
	if (layout.LoopIndex != UINT_MAX)
		return layout.LoopIndex < take.Loops.size() && take.Loops[layout.LoopIndex].Length == layout.Length;
	return std::ranges::any_of(take.MidiStreams, [&](const auto& stream) { return stream.LogicalLength == layout.Length; });
}

std::string FreezeFile::Routes(const std::array<midi::MidiChannelRoute, 16>& routes,
	const std::vector<int>& allowed)
{
	std::ostringstream out;
	for (auto channel : allowed) out << ' ' << channel;
	for (const auto& route : routes)
	{
		out << '|';
		for (const auto& id : route.PluginIds) out << std::quoted(id);
	}
	return out.str();
}

std::string FreezeFile::Children(const JamFile::LoopTake& take, bool legacy)
{
	std::ostringstream versions;
	if (!legacy)
	{
		versions << Routes(take.MidiChannelRoutes, take.AllowedMidiChannels) << ' ' << take.TakePhaseOffsetSamps;
		for (const auto& row : take.AudioRoutes)
		{
			versions << ':';
			for (auto output : row) versions << ' ' << output;
		}
		for (const auto& loop : take.Loops)
			versions << Routes(loop.MidiChannelRoutes, loop.AllowedMidiChannels) << ' ' << loop.PlaybackOffsetSamps;
		for (const auto& stream : take.MidiStreams)
			versions << ' ' << stream.Channel << ' ' << stream.LogicalLength << ' ' << stream.AutomationGlobalSampleOrigin;
	}
	for (const auto& loop : take.Loops)
		versions << std::quoted(loop.Id) << ' ' << loop.Length << ' ' << (Present(loop.VstChain) ? loop.VstChain.front().Frozen : "-");
	for (const auto& stream : take.MidiStreams)
		versions << std::quoted(stream.Id) << ' ' << (stream.Rack && Present(stream.Rack->Entries) ? stream.Rack->Entries.front().Frozen : "-");
	return versions.str();
}

std::string FreezeFile::Children(const JamFile::Station& station, bool legacy)
{
	std::ostringstream versions;
	if (!legacy)
	{
		versions << Routes(station.MidiChannelRoutes, station.AllowedMidiChannels);
		for (const auto& [id, group] : station.SharedTemplateRoutes)
			versions << std::quoted(id) << std::quoted(group);
	}
	for (const auto& take : station.LoopTakes)
		versions << std::quoted(take.Id) << ' ' << (Present(take.VstChain) ? take.VstChain.front().Frozen : Children(take, legacy));
	return versions.str();
}

bool FreezeFile::Capture(std::vector<Asset>& assets, Entries& entries, const std::shared_ptr<vst::VstChain>& rack,
	const std::string& prefix, const std::string& owner, unsigned int rate, double baseline, const std::string& children)
{
	for (auto& slot : entries) slot.Frozen.clear();
	if (!rack) return true;
	const auto pass = rack->Freeze().Current();
	if (!pass || pass->Invalidated.load() || pass->Status.load() != vst::RackFreeze::State::Frozen) return true;
	if (pass->Missing || pass->Incomplete
		|| entries.empty() || entries.size() != rack->NumPlugins() || owner.empty() || !rate) return false;
	const auto& print = pass->Audio;
	const auto& layout = print.Layout;
	const auto file = prefix + "print" + std::to_string(assets.size()) + ".jamfreeze";
	std::ostringstream out;
	out.imbue(std::locale::classic());
	out << (layout.Step == 1.0 ? "JAMF32LE 2 " : "JAMF32LE 3 ") << file << ' ' << std::quoted(owner) << ' ' << rate << ' ' << std::setprecision(17)
		<< baseline << ' ' << layout.Length << ' ' << layout.Channels << ' ' << layout.Offset << ' '
		<< layout.Latency << ' ' << layout.Midi << ' ' << layout.Bus << ' ' << layout.TakeIndex << ' ' << layout.LoopIndex
		<< ' ' << print.Origin << ' ' << print.Reference << ' ' << Checksum(children.data(), children.size()) << ' ' << entries.size() << ' ' << layout.Grouped;
	if (layout.Step != 1.0) out << ' ' << layout.Step;
	for (auto i = 0u; i < entries.size(); ++i)
	{
		const auto plugin = rack->GetPlugin(i);
		if (!plugin || plugin->StateId() != entries[i].Id || rack->SlotGroupId(i) != entries[i].GroupId
			|| i >= pass->SlotLatency.size() || i >= print.SuffixLatency.size()) return false;
		const auto input = plugin->MidiInput();
		out << ' ' << std::quoted(entries[i].Id) << ' ' << static_cast<int>(plugin->Role()) << ' '
			<< input.Notes << ' ' << input.Controllers << ' ' << input.Known << ' ' << plugin->HasMidiOutput() << ' '
			<< (plugin->HostedChannelCount() ? plugin->HostedChannelCount() : layout.Channels) << ' '
			<< pass->SlotLatency[i] << ' ' << print.SuffixLatency[i] << ' ' << std::quoted(entries[i].GroupId)
			<< ' ' << entries[i].AudioEnabled << ' ' << entries[i].MidiEnabled;
	}
	entries.front().Frozen = out.str();
	assets.push_back({file, out.str(), pass});
	return true;
}

std::shared_ptr<vst::VstChain> FreezeFile::Read(const Entries& entries, const std::string& owner,
	const std::wstring& directory, const std::string& children, float rate, const std::string& legacyChildren)
{
	if (!Present(entries)) return {};
	const auto& header = entries.front().Frozen;
	if (header.size() > 65536u) return {};
	std::istringstream stream(header);
	stream.imbue(std::locale::classic());
	std::string tag, file, identity;
	unsigned int version, count, dependencies;
	double baseline;
	auto pass = std::make_shared<vst::RackFreeze::Pass>();
	auto& audio = pass->Audio;
	auto& layout = audio.Layout;
	if (!(stream >> tag >> version >> file >> std::quoted(identity) >> pass->SampleRate >> baseline
		>> layout.Length >> layout.Channels >> layout.Offset >> layout.Latency >> layout.Midi >> layout.Bus
		>> layout.TakeIndex >> layout.LoopIndex >> audio.Origin >> audio.Reference >> dependencies >> count)
		|| tag != "JAMF32LE" || (version < 1 || version > 3) || identity != owner || !pass->SampleRate || !(baseline > 0.0)
		|| count != entries.size() || count > vst::RackState::MaxRackPlugins
		|| !layout.Length || !layout.Channels || layout.Channels > 256 || layout.Latency < 0 || layout.Latency > 262144
		|| audio.Reference > 262144u
		|| !file.ends_with(".jamfreeze") || file.size() > 180 || file.find('.') != file.size() - 10u
		|| file.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") != std::string::npos)
		return {};
	const auto& expected = version == 1 ? legacyChildren : children;
	pass->Incomplete = dependencies != Checksum(expected.data(), expected.size());
	if (version >= 2 && !(stream >> layout.Grouped)) return {};
	if (version >= 3 && !(stream >> layout.Step)) return {};
	const auto captured = layout.CaptureFrames();
	if (!captured || captured > engine::FreezeOperation::SessionBytes / sizeof(float) / layout.Channels
		|| !(audio.Origin >= 0.0 && audio.Origin < layout.Length && audio.Origin < layout.Step + 1e-6)) return {};
	layout.Rate = pass->SampleRate;
	pass->FadePosition = (std::max)(1u, layout.Rate / 200u);
	auto rack = std::make_shared<vst::VstChain>();
	for (const auto& entry : entries)
	{
		auto slot = std::make_shared<FrozenSlot>();
		int role, suffix;
		if (!(stream >> std::quoted(identity) >> role >> slot->Input.Notes >> slot->Input.Controllers >> slot->Input.Known
			>> slot->Output >> slot->Width >> slot->Delay >> suffix) || identity != entry.Id || role < 1 || role > 2
			|| !slot->Width || slot->Width > 256u || slot->Delay < 0 || slot->Delay > 262144 || suffix < 0 || suffix > 262144)
			return {};
		if (version >= 2)
		{
			std::string group;
			bool enabled, midiEnabled;
			if (!(stream >> std::quoted(group) >> enabled >> midiEnabled) || group != entry.GroupId
				|| enabled != entry.AudioEnabled || midiEnabled != entry.MidiEnabled) return {};
		}
		slot->Kind = static_cast<vst::RenderRole>(role);
		slot->Saved = entry;
		std::error_code pathError;
		if (!std::filesystem::exists(utils::DecodeUtf8(entry.Path), pathError)) pass->MissingPlugin = true;
		slot->Mono = !layout.Bus && layout.Channels == 1u && (!layout.Midi || slot->Width > 1u);
		slot->Label = utils::EncodeUtf8(std::filesystem::path(utils::DecodeUtf8(entry.Path)).filename().wstring());
		slot->SetStateId(entry.Id);
		slot->SetAudioEnabled(entry.AudioEnabled);
		slot->SetMidiEnabled(entry.MidiEnabled);
		rack->AddSlot(slot, entry.GroupId);
		pass->SlotLatency.push_back(slot->Delay);
		audio.SuffixLatency.push_back(suffix);
	}
	if (stream.peek() != std::char_traits<char>::eof()) return {};
	if (layout.Grouped && !layout.Bus) return {};
	layout.SeparateInput = version >= 2 && layout.Bus && !rack->ProcessesBusInput(layout.Grouped);
	if ((layout.Grouped ? rack->PrintLatency() : rack->GetLatencySamples()) != layout.Latency) return {};
	for (auto i = 0u; i < count; ++i)
		if ((layout.Grouped ? rack->PrintLatency(i) : rack->GetLatencySamplesFrom(i)) != audio.SuffixLatency[i]) return {};
	const auto path = std::filesystem::path(directory) / utils::DecodeUtf8(file);
	const auto frames = std::size_t{captured} * layout.Channels;
	const auto size = header.size() + 1u + frames * sizeof(float);
	std::error_code error;
	const auto attrs = GetFileAttributesW(path.c_str());
	if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_REPARSE_POINT)
		&& std::filesystem::file_size(path, error) == size + sizeof(std::uint32_t))
	{
		std::ifstream input(path, std::ios::binary);
		std::string bytes(size, '\0');
		std::uint32_t check{};
		if (input.read(bytes.data(), size) && input.read(reinterpret_cast<char*>(&check), sizeof(check))
			&& bytes.starts_with(header + "\n") && Checksum(bytes.data(), bytes.size()) == check)
		{
			audio.Samples.resize(frames);
			std::memcpy(audio.Samples.data(), bytes.data() + header.size() + 1u, frames * sizeof(float));
			if (!std::ranges::all_of(audio.Samples, [](float value) { return std::isfinite(value); })) audio.Samples.clear();
		}
	}
	pass->Missing = audio.Samples.empty();
	if (pass->Missing) std::cerr << "Missing or damaged frozen rack: " << owner << " (" << file << ")\n";
	pass->Status.store(vst::RackFreeze::State::Frozen);
	pass->Copied.store(captured);
	rack->Freeze()._pass.store(pass);
	if (rate > 0.0f)
	{
		try { pass->MissingPlugin = !Activate(*rack, rate); }
		catch (...) { pass->MissingPlugin = true; }
		if (pass->MissingPlugin) std::cerr << "Original rack unavailable: " << owner << '\n';
		if (rate != pass->SampleRate) pass->Incomplete = true;
	}
	// A different graph or clock cannot safely consume this backing. Keep
	// the prepared slots available for ordinary playback and edits.
	if (pass->Incomplete)
	{
		std::cerr << "Stale frozen rack: " << owner << '\n';
		pass->Status.store(vst::RackFreeze::State::Live);
	}
	return rack;
}
