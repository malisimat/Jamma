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
	// The UI owner publishes the real adapter once, before requesting warm-up.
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

		bool Activate(float rate)
		{
			if (_owner) return true;
			const auto path = utils::DecodeUtf8(Saved.Path);
			std::error_code ec;
			if (!std::filesystem::exists(path, ec)) return false;
			auto plugin = vst::MakePluginForPath(path);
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
			_owner = std::move(plugin);
			_ready.store(_owner.get(), std::memory_order_release);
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
	private:
		IVstPlugin* Real() const noexcept { return _ready.load(std::memory_order_acquire); }
		std::shared_ptr<IVstPlugin> _owner;
		std::atomic<IVstPlugin*> _ready{};
	};
}

using namespace io;

bool FreezeFile::Activate(vst::VstChain& chain, float rate)
{
	const auto pass = chain.Freeze().Current();
	if (!pass || pass->Incomplete || (pass->SampleRate && rate != pass->SampleRate)) return false;
	for (auto i = 0u; i < chain.NumPlugins(); ++i)
		if (auto slot = std::dynamic_pointer_cast<FrozenSlot>(chain.GetPlugin(i)); slot && !slot->Activate(rate)) return false;
	return true;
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

std::string FreezeFile::Children(const JamFile::LoopTake& take)
{
	std::ostringstream versions;
	for (const auto& loop : take.Loops)
		versions << std::quoted(loop.Id) << ' ' << loop.Length << ' ' << (Present(loop.VstChain) ? loop.VstChain.front().Frozen : "-");
	for (const auto& stream : take.MidiStreams)
		versions << std::quoted(stream.Id) << ' ' << (stream.Rack && Present(stream.Rack->Entries) ? stream.Rack->Entries.front().Frozen : "-");
	return versions.str();
}

std::string FreezeFile::Children(const JamFile::Station& station)
{
	std::ostringstream versions;
	for (const auto& take : station.LoopTakes)
		versions << std::quoted(take.Id) << ' ' << (Present(take.VstChain) ? take.VstChain.front().Frozen : Children(take));
	return versions.str();
}

bool FreezeFile::Capture(std::vector<Asset>& assets, Entries& entries, const std::shared_ptr<vst::VstChain>& rack,
	const std::string& prefix, const std::string& owner, unsigned int rate, double baseline, const std::string& children)
{
	for (auto& slot : entries) slot.Frozen.clear();
	if (!rack) return true;
	const auto pass = rack->Freeze().Current();
	if (!pass) return true;
	if (pass->Status.load() != vst::RackFreeze::State::Frozen || pass->Missing || pass->Incomplete
		|| entries.empty() || entries.size() != rack->NumPlugins() || owner.empty() || !rate) return false;
	const auto& print = pass->Audio;
	const auto& layout = print.Layout;
	const auto file = prefix + "print" + std::to_string(assets.size()) + ".jamfreeze";
	std::ostringstream out;
	out.imbue(std::locale::classic());
	out << "JAMF32LE 1 " << file << ' ' << std::quoted(owner) << ' ' << rate << ' ' << std::setprecision(17)
		<< baseline << ' ' << layout.Length << ' ' << layout.Channels << ' ' << layout.Offset << ' '
		<< layout.Latency << ' ' << layout.Midi << ' ' << layout.Bus << ' ' << layout.TakeIndex << ' ' << layout.LoopIndex
		<< ' ' << print.Origin << ' ' << print.Reference << ' ' << Checksum(children.data(), children.size()) << ' ' << entries.size();
	for (auto i = 0u; i < entries.size(); ++i)
	{
		const auto plugin = rack->GetPlugin(i);
		if (!plugin || plugin->StateId() != entries[i].Id) return false;
		const auto input = plugin->MidiInput();
		out << ' ' << std::quoted(entries[i].Id) << ' ' << static_cast<int>(plugin->Role()) << ' '
			<< input.Notes << ' ' << input.Controllers << ' ' << input.Known << ' ' << plugin->HasMidiOutput() << ' '
			<< (plugin->HostedChannelCount() ? plugin->HostedChannelCount() : layout.Channels) << ' '
			<< pass->SlotLatency[i] << ' ' << print.SuffixLatency[i];
	}
	entries.front().Frozen = out.str();
	assets.push_back({file, out.str(), pass});
	return true;
}

std::shared_ptr<vst::VstChain> FreezeFile::Read(const Entries& entries, const std::string& owner,
	const std::wstring& directory, const std::string& children)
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
		|| tag != "JAMF32LE" || version != 1 || identity != owner || !pass->SampleRate || !(baseline > 0.0)
		|| count != entries.size() || count > vst::RackState::MaxRackPlugins
		|| !layout.Length || !layout.Channels || layout.Channels > 256 || layout.Latency < 0 || layout.Latency > 262144
		|| audio.Reference > 262144u || !(audio.Origin >= 0.0 && audio.Origin < 1.0)
		|| layout.Length > engine::FreezeOperation::SessionBytes / sizeof(float) / layout.Channels
		|| !file.ends_with(".jamfreeze") || file.size() > 180 || file.find('.') != file.size() - 10u
		|| file.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") != std::string::npos)
		return {};
	pass->Incomplete = dependencies != Checksum(children.data(), children.size());
	auto rack = std::make_shared<vst::VstChain>();
	for (const auto& entry : entries)
	{
		auto slot = std::make_shared<FrozenSlot>();
		int role, suffix;
		if (!(stream >> std::quoted(identity) >> role >> slot->Input.Notes >> slot->Input.Controllers >> slot->Input.Known
			>> slot->Output >> slot->Width >> slot->Delay >> suffix) || identity != entry.Id || role < 1 || role > 2
			|| !slot->Width || slot->Width > 256u || slot->Delay < 0 || slot->Delay > 262144 || suffix < 0 || suffix > 262144)
			return {};
		slot->Kind = static_cast<vst::RenderRole>(role);
		slot->Saved = entry;
		std::error_code pathError;
		if (!std::filesystem::exists(utils::DecodeUtf8(entry.Path), pathError)) pass->MissingPlugin = true;
		slot->Mono = !layout.Bus && !layout.Midi;
		slot->Label = utils::EncodeUtf8(std::filesystem::path(utils::DecodeUtf8(entry.Path)).filename().wstring());
		slot->SetStateId(entry.Id);
		slot->SetAudioEnabled(entry.AudioEnabled);
		slot->SetMidiEnabled(entry.MidiEnabled);
		rack->AddSlot(slot, entry.GroupId);
		pass->SlotLatency.push_back(slot->Delay);
		audio.SuffixLatency.push_back(suffix);
	}
	if (stream.peek() != std::char_traits<char>::eof()) return {};
	const auto path = std::filesystem::path(directory) / utils::DecodeUtf8(file);
	const auto frames = std::size_t{layout.Length} * layout.Channels;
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
	pass->Copied.store(layout.Length);
	rack->Freeze()._pass.store(pass);
	return rack;
}
