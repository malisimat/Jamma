#include "ReaperProjectExporter.h"
#include "ReaperTimeline.h"
#include "FloatWaveWriter.h"
#include "../midi/MidiChannelList.h"
#include "../utils/StringUtils.h"
#include "../vst/Vst3StateBlob.h"
#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <locale>
#include <memory>
#include <set>
#include <sstream>

using namespace io;
namespace fs = std::filesystem;

class ReaperBundle
{
	using Channel = ProjectSnapshot::Channel;
	using Leaf = ProjectSnapshot::Leaf;
	using Bytes = std::vector<std::uint8_t>;
	struct Track
	{
		const Channel* Owner;
		int Depth;
		unsigned int Colour;
		const Leaf* Source = nullptr;
		std::ostringstream Receives;
		bool Parent = false;

		bool StereoSource() const { return Source && !Source->RightSamples.empty(); }
	};

	const ProjectSnapshot& _project;
	ReaperTimeline _time;
	std::vector<Track> _tracks;
	std::vector<std::string> _warnings;
	std::vector<std::string> _omissions;
	std::ostringstream _text;
	std::vector<std::pair<std::string, const Leaf*>> _media;
	Channel _output;
	bool _needsMidiFilter = false;

	static std::string Text(std::string value)
	{
		for (auto& c : value)
			if (static_cast<unsigned char>(c) < 32) c = ' ';
			else if (c == '"') c = '\'';
		return '"' + value + '"';
	}

	static double Gain(double gain)
	{
		return std::isfinite(gain) && gain >= 0 ? gain : 1.0;
	}

	static unsigned int Width(const Channel& owner)
	{
		return (std::clamp(owner.Width, 2u, 128u) + 1u) & ~1u;
	}

	void Connect(std::size_t source, std::size_t parent, bool midi)
	{
		auto& track = _tracks[source];
		const auto& owner = *track.Owner;
		auto& receive = _tracks[parent].Receives;
		receive.imbue(std::locale::classic());
		receive << std::setprecision(17);
		// AUXRECV is stored on the destination. 1024 selects one mono
		// channel and 31 suppresses duplicate MIDI on parallel audio sends.
		// Two mono sends would apply the left balance gain to both sides in REAPER.
		const auto monoFlag = track.StereoSource() ? 0u : 1024u;
		std::set<std::pair<unsigned, unsigned>> sent;
		std::set<unsigned> routed;
		for (const auto& send : owner.Sends)
			if (send.Source < Width(owner) && send.Destination < Width(*_tracks[parent].Owner))
				routed.insert(send.Source);
		for (const auto& send : owner.Sends)
		{
			const bool valid = send.Source < Width(owner) && send.Destination < Width(*_tracks[parent].Owner);
			const auto src = send.Source < Width(owner) ? send.Source : 0u;
			const auto dst = valid ? send.Destination + monoFlag : 0u;
			if (!valid && routed.contains(src))
			{
				_warnings.push_back(owner.Name + " keeps its existing parent send for channel "
					+ std::to_string(src + 1) + " without duplicating it for an unavailable destination");
				continue;
			}
			if (!sent.emplace(src, dst).second) continue;
			if (!valid || Gain(send.Gain) != send.Gain)
				_warnings.push_back(owner.Name + " channel " + std::to_string(send.Source + 1)
					+ (valid ? " uses parent channel " + std::to_string(send.Destination + 1) : " uses parent stereo")
					+ " at gain " + std::to_string(Gain(send.Gain)));
			receive << "AUXRECV " << source << " 0 " << Gain(send.Gain) << " 0 0 0 0 "
				<< monoFlag + src << ' ' << dst << " -1:U 31 -1 ''\n";
		}
		if (Gain(owner.Gain) != owner.Gain) _warnings.push_back(owner.Name + " uses unity for its unavailable level");
		if (sent.empty())
		{
			track.Parent = true;
			if (!midi) _warnings.push_back(owner.Name + " uses the ordinary parent stereo send at unity");
		}
		else if (midi)
			receive << "AUXRECV " << source << " 0 1 0 0 0 0 -1 0 -1:U 0 -1 ''\n";
	}

	void Layout()
	{
		static constexpr unsigned int colours[] = {0xD5A15D, 0x85BE72, 0x6E85E0, 0xC878BE, 0x71C3DC, 0xC4B07A};
		_output.Name = "Stereo output";
		_tracks.push_back({&_output, 0, 0});
		_tracks.front().Parent = true;
		unsigned int ordinal = 0;
		for (const auto& station : _project.Stations)
		{
			const unsigned colour = colours[ordinal % std::size(colours)] | 0x1000000;
			const auto s = _tracks.size();
			for (const auto& take : station.Takes)
			{
				auto sources = ReaperTimeline::Sources(take);
				if (sources.empty()) continue;
				if (_tracks.size() == s)
				{
					_tracks.push_back({&station, 1, colour});
					Connect(s, 0, false);
					++ordinal;
				}
				const auto t = _tracks.size();
				_tracks.push_back({&take, 1, colour});
				const bool midi = std::ranges::any_of(sources, &Leaf::Midi);
				Connect(t, s, midi);
				for (const auto& leaf : sources)
				{
					_tracks.push_back({&leaf, 0, colour, &leaf});
					Connect(_tracks.size() - 1, t, leaf.Midi);
				}
				_tracks.back().Depth = -1;
			}
			if (_tracks.size() > s) _tracks.back().Depth = -2;
		}
	}

	static void Word(Bytes& bytes, std::uint32_t value)
	{
		for (int shift = 0; shift < 32; shift += 8) bytes.push_back(static_cast<std::uint8_t>(value >> shift));
	}

	void Blob(const Bytes& bytes)
	{
		const auto encoded = utils::Base64Encode(bytes);
		for (std::size_t offset = 0; offset < encoded.size(); offset += 128)
			_text << encoded.substr(offset, 128) << '\n';
	}

	// Keep one copy of the running bus. Each parallel branch receives the
	// same MIDI but starts with silence, as in VstChain::ProcessRack.
	void StartBranch(unsigned width, const std::string& name, bool& mixing)
	{
		if (!mixing)
		{
			_text << "BYPASS 0 0 0\n<CONTAINER Container \"Bus\"\nCONTAINER_CFG "
				<< width << ' ' << width << ' ' << width << " 0\n>\nWAK 0 0\n";
			mixing = true;
		}
		_text << "BYPASS 0 0 0\n<CONTAINER Container " << Text(name) << "\nCONTAINER_CFG "
			<< width << " 0 " << width << " 0\n";
	}

	void EndBranch()
	{
		_text << ">\nWAK 0 0\nPARALLEL 1\n";
	}

	bool Effect(const ProjectSnapshot::Effect& fx, unsigned width, bool& mixing)
	{
		const bool vst3 = !fx.ClassId.empty();
		if (!fx.UniqueId || fx.Module.empty() || fx.State.size() < 7 || fx.State[0] != 1) return false;
		const bool parameters = !vst3 && fx.State[1] == 0;
		Bytes state;
		if (vst3)
		{
			vst::Vst3StateBlob::ParsedState parsed;
			if (fx.ClassId.size() != 32 || fx.ClassId.find_first_not_of("0123456789ABCDEF") != std::string::npos
				|| !vst::Vst3StateBlob::TryParse(fx.State, parsed) || parsed.ComponentState.empty()
				|| !parsed.ControllerState.empty()) return false;
			Word(state, static_cast<std::uint32_t>(parsed.ComponentState.size()));
			Word(state, 1);
			state.insert(state.end(), parsed.ComponentState.begin(), parsed.ComponentState.end());
			Word(state, 0);
			Word(state, 0);
		}
		else
		{
			std::uint32_t size;
			std::memcpy(&size, fx.State.data() + 2, sizeof(size));
			if (size != fx.State.size() - 6 || fx.State[1] > 1) return false;
			if (parameters)
			{
				// REAPER prefixes VST2 float parameters with two marker words.
				if (size % sizeof(float)) return false;
				Word(state, 0xdeadbeef);
				Word(state, 0xdeadf00d);
			}
			state.insert(state.end(), fx.State.begin() + 6, fx.State.end());
		}

		if (fx.Instrument)
		{
			StartBranch(width, fx.Name, mixing);
			if (fx.MidiChannels != midi::AllMidiChannelMask)
			{
				_needsMidiFilter = true;
				_text << "BYPASS 0 0 0\n<JS JammaChannels.jsfx \"\"\n" << fx.MidiChannels << "\n>\nWAK 0 0\n";
			}
		}
		else mixing = false;

		_text << "BYPASS " << fx.Bypass << " 0 0\n<VST " << Text(std::string(vst3 ? "VST3" : "VST")
			+ (fx.Instrument ? "i: " : ": ") + fx.Name) << ' ' << Text(fx.Module) << " 0 \"\" " << fx.UniqueId;
		if (vst3) _text << '{' << fx.ClassId << '}';
		_text << " \"\"\n";
		Bytes header;
		Word(header, fx.UniqueId);
		Word(header, parameters ? 0xfeed5eef : 0xfeed5eee);
		for (int bus = 0; bus < 2; ++bus)
		{
			const unsigned pins = fx.Instrument ? (bus == 0 ? 0u : (std::min)(fx.OutputChannels, 64u)) : 2u;
			Word(header, pins);
			for (unsigned i = 0; i < pins; ++i)
			{
				const auto mask = std::uint64_t{1} << i;
				Word(header, static_cast<std::uint32_t>(mask));
				Word(header, static_cast<std::uint32_t>(mask >> 32));
			}
		}
		Word(header, static_cast<std::uint32_t>(state.size()));
		Word(header, parameters ? 0 : 1);
		Word(header, vst3 ? 65535 : 0x100000);
		Blob(header);
		Blob(state);
		_text << (vst3 ? "AAAAAAAA" : "AAAQAAAA") << "\n>\nWAK 0 0\n";
		if (fx.Instrument) EndBranch();
		return true;
	}

	void Effects(const Channel& owner)
	{
		const auto width = Width(owner);
		const auto chain = [&](const std::string& group, bool mixing) {
			for (const auto& fx : owner.Effects)
				if (fx.GroupId == group && !Effect(fx, width, mixing))
					_omissions.push_back(owner.Name + " cannot restore " + fx.Name
						+ (fx.Instrument ? " (instrument required for sound)" : " (dry path)"));
		};
		// Station groups render independently before the ordinary rack.
		bool mixing = false;
		std::set<std::string> groups;
		for (const auto& fx : owner.Effects)
		{
			if (fx.GroupId.empty() || !groups.insert(fx.GroupId).second) continue;
			StartBranch(width, fx.Name + " rack", mixing);
			chain(fx.GroupId, false);
			EndBranch();
		}
		chain({}, mixing);
	}

	void Midi(const Leaf& leaf, const ReaperTimeline::Item& item)
	{
		_text << "<SOURCE MIDI\nHASDATA 1 " << item.Ppq << " QN\n";
		int last = 0;
		const auto emit = [&](int tick, midi::MidiEvent ev)
		{
			if (tick < last || tick > item.Ticks || ev.status < 0x80 || ev.status >= 0xf0
				|| ev.data1 > 127 || ev.data2 > 127)
				throw std::runtime_error(leaf.Name + " has invalid or unordered MIDI events");
			_text << "E " << tick - last << std::hex << std::setfill('0') << ' ' << std::setw(2) << unsigned(ev.status)
				<< ' ' << std::setw(2) << unsigned(ev.data1);
			if (ev.MessageType() != 0xc0 && ev.MessageType() != 0xd0) _text << ' ' << std::setw(2) << unsigned(ev.data2);
			_text << std::dec << '\n';
			last = tick;
		};

		for (const auto& ev : leaf.Events)
		{
			if (ev.sampleOffset > leaf.Length) throw std::runtime_error(leaf.Name + " contains MIDI outside the loop");
			const auto tick = static_cast<int>(std::round(double(ev.sampleOffset) * item.Ticks / leaf.Length));
			emit(tick, ev);
		}
		_text << "E " << item.Ticks - last << " b0 7b 00\nCHASE_CC_TAKEOFFS 1\nIGNTEMPO 0 120 4 4\n>\n";
	}

	void Item(const Leaf& leaf, std::size_t index)
	{
		const auto& item = _time.Items.at(index);
		_text << "<ITEM\nPOSITION 0\nLENGTH " << _time.End << "\nLOOP 1\nBEAT 0\n"
			"FADEIN 1 0 0 1 0 0 0\nFADEOUT 1 0 0 1 0 0 0\nNAME " << Text(leaf.Name)
			<< "\nSOFFS " << item.Offset;
		if (leaf.Midi) _text << ' ' << item.Offset * _time.Tempo / 60;
		_text << "\nPLAYRATE " << item.Rate << " 0 0 -1 0 0.0025\n";
		if (leaf.Midi) Midi(leaf, item);
		else
		{
			const auto path = "Media/Loop-" + std::to_string(index + 1) + ".wav";
			_media.emplace_back(path, &leaf);
			_text << "<SOURCE WAVE\nFILE " << Text(path) << "\n>\n";
		}
		_text << ">\n";
	}

public:
	explicit ReaperBundle(const ProjectSnapshot& project)
		: _project(project), _time(ReaperTimeline::Calculate(project)), _warnings(project.Warnings), _omissions(project.Omissions)
	{
		Layout();
		_text.imbue(std::locale::classic());
		_text << std::setprecision(17) << "<REAPER_PROJECT 0.1 \"7.86/win64\"\nTIMELOCKMODE 0\n"
			"PANLAW 1\nSAMPLERATE " << project.SampleRate << " 1 0\nTEMPO " << _time.Tempo << ' '
			<< (project.Beats <= 255 ? project.Beats : 4) << " 4 0\nPLAYRATE " << project.Rate << " 0 0.25 4\n";
		if (project.Beats > 255) _warnings.emplace_back("Using 4/4 with the original beat spacing");
		if (!_time.Cycle || _time.Approximate)
			_warnings.emplace_back("Loops are aligned at the Jamma transport and may drift apart over time");
		_text << "CURSOR " << _time.Transport << "\nMARKER 1 " << _time.Transport << " \"Jamma transport\" 0 0 1 B 0\n";
		std::size_t index = 0;
		for (const auto& track : _tracks)
		{
			const auto& owner = *track.Owner;
			const bool stereo = track.StereoSource();
			_text << "<TRACK\nNAME " << Text(owner.Name) << "\nPEAKCOL " << track.Colour
				<< "\nVOLPAN " << Gain(owner.Gain) << ' ' << (stereo ? track.Source->Balance : 0) << " -1 -1 1\n";
			if (stereo) _text << "PANMODE 0\n";
			_text << "MUTESOLO " << owner.Muted << " 0 0\nISBUS "
				<< (track.Depth > 0 ? 1 : track.Depth < 0 ? 2 : 0) << ' ' << track.Depth
				<< "\nNCHAN " << Width(owner) << "\nMAINSEND " << track.Parent << " 0\n" << track.Receives.str();
			if (!owner.Effects.empty())
			{
				_text << "<FXCHAIN\nSHOW 0\n";
				Effects(owner);
				_text << ">\n";
			}
			if (track.Source) Item(*track.Source, index++);
			_text << ">\n";
		}
		_text << ">\n";
		if (!_text) throw std::runtime_error("Cannot encode REAPER project");
	}

	const auto& Omissions() const { return _omissions; }
	ProjectExporter::Result Publish(const fs::path& parent, bool accepted) const;

	void Write(const fs::path& stage, const fs::path& filename) const
	{
		const auto directory = stage / L"Media";
		if (!fs::create_directory(directory)) throw std::runtime_error("Cannot create Media directory");
		for (const auto& [relative, source] : _media)
		{
			const auto destination = stage / relative;
			const auto wave = FloatWaveWriter::WriteFileSamples(destination, _project.SampleRate,
				source->Samples, source->RightSamples);
			if (!wave.Error.empty()) throw std::runtime_error(relative + " " + wave.Error);
			if (destination.parent_path() != directory || !fs::is_regular_file(destination))
				throw std::runtime_error("Unresolved media reference " + relative);
		}
		std::ofstream file;
		file.exceptions(std::ios::badbit | std::ios::failbit);
		if (_needsMidiFilter)
		{
			// REAPER resolves project-local JSFX beside the RPP, even after relocation.
			fs::create_directory(stage / L"Effects");
			file.open(stage / L"Effects/JammaChannels.jsfx", std::ios::binary);
			file << "desc:Jamma MIDI channels\n"
				"slider1:65535<0,65535,1>Channel mask\nin_pin:none\nout_pin:none\n"
				"@block\nwhile (midirecv(offset, status, data)) (\n"
				"  (slider1 & (1 << (status & 15))) ? midisend(offset, status, data);\n);\n";
			file.close();
		}
		file.open(stage / filename, std::ios::binary);
		file << _text.view();
		file.close();
	}

	static std::wstring Stem(std::wstring name)
	{
		if (name.size() > 80) name.resize(80);
		if (!name.empty() && IS_HIGH_SURROGATE(name.back())) name.pop_back();
		for (auto& c : name)
			if (c < 32 || std::wstring_view(L"<>:\"/\\|?*").find(c) != std::wstring_view::npos) c = L'_';
		while (!name.empty() && (name.back() == L'.' || name.back() == L' ')) name.pop_back();
		if (name.empty()) return L"Untitled";
		auto base = name.substr(0, name.find(L'.'));
		while (!base.empty() && base.back() == L' ') base.pop_back();
		for (auto& c : base) if (c >= L'a' && c <= L'z') c -= 32;
		if (base == L"CON" || base == L"PRN" || base == L"AUX" || base == L"NUL" ||
			(base.size() == 4 && (base.starts_with(L"COM") || base.starts_with(L"LPT")))) name.insert(0, 1, L'_');
		return name;
	}
};

ReaperProjectExporter::Publication ReaperProjectExporter::Prepare(ProjectSnapshot project, fs::path parent)
{
	// Bundle tracks borrow the snapshot's media and the bundle's own output
	// channel. Keep both objects at stable addresses across UI frames.
	auto source = std::make_shared<const ProjectSnapshot>(std::move(project));
	auto bundle = std::make_shared<const ReaperBundle>(*source);
	return {bundle->Omissions(), [source, bundle, parent = std::move(parent)](bool accepted) {
		return bundle->Publish(parent, accepted);
	}};
}

ProjectExporter::Result ReaperProjectExporter::Export(const ProjectSnapshot& project, const fs::path& parent) const
{
	try
	{
		if (!fs::is_directory(parent)) throw std::runtime_error("Choose an existing export directory");
		const ReaperBundle bundle(project);
		const auto& omissions = bundle.Omissions();
		return bundle.Publish(parent, omissions.empty() || (_confirm && _confirm(omissions)));
	}
	catch (const std::exception& e) { return {.Error = e.what()}; }
	catch (...) { return {.Error = "Unexpected REAPER export failure"}; }
}

ProjectExporter::Result ReaperBundle::Publish(const fs::path& parent, bool accepted) const
{
	ProjectExporter::Result result;
	fs::path stage;
	bool owned = false;
	try
	{
		result.Warnings = _warnings;
		result.Warnings.insert(result.Warnings.end(), _omissions.begin(), _omissions.end());
		if (!accepted) { result.Cancelled = true; return result; }
		if (!fs::is_directory(parent)) throw std::runtime_error("Choose an existing export directory");
		const auto stem = Stem(_project.Name);
		const fs::path filename = stem + L".rpp";
		const auto id = utils::GetGuid();
		if (id.empty()) throw std::runtime_error("Cannot allocate an export directory identity");
		stage = parent / (".jamma-export-" + id);
		owned = fs::create_directory(stage);
		if (!owned) throw std::runtime_error("Cannot reserve a private staging directory");
		Write(stage, filename);
		for (unsigned int i = 1; i <= 9999; ++i)
		{
			const auto directory = parent / (stem + L" " + std::to_wstring(i));
			auto published = directory / filename;
			for (unsigned attempt = 0; ; ++attempt)
			{
				if (MoveFileExW(stage.c_str(), directory.c_str(), MOVEFILE_WRITE_THROUGH))
				{
					owned = false;
					result.Path = std::move(published);
					return result;
				}
				const auto error = GetLastError();
				if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS || fs::exists(directory)) break;
				// A scanner may briefly hold a newly closed WAV without delete
				// sharing. Only retry that same non-replacing rename, off audio.
				if ((error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED) || attempt == 4)
					throw std::system_error(error, std::system_category(), "Cannot publish REAPER directory");
				Sleep(10u << attempt);
			}
		}
		throw std::runtime_error("Choose another directory, all export numbers are taken");
	}
	catch (const std::exception& e) { result.Error = e.what(); }
	catch (...) { result.Error = "Unexpected REAPER export failure"; }
	if (owned)
	{
		std::error_code ec;
		fs::remove_all(stage, ec);
		if (ec) result.Error += ". Cannot remove staging directory " + utils::EncodeUtf8(stage.wstring());
	}
	return result;
}
