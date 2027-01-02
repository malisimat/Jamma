///////////////////////////////////////////////////////////
//
// Author 2019 Matt Jones
// Subject to the MIT license, see LICENSE file.
//
///////////////////////////////////////////////////////////

#include "JamFile.h"
#include "../engine/FreezeOperation.h"
#include <iomanip>
#include "NativeMidiSidecar.h"
#include "PerformanceGroupPersistence.h"
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <iomanip>
#include <limits>
#include <filesystem>
#include <regex>
#include <set>
#include <string>
#include <type_traits>
#include "../utils/MathUtils.h"
#include "../utils/StringUtils.h"

using namespace io;
using audio::BehaviourParams;

const std::string JamFile::DefaultJson = "{\"name\":\"default\",\"ninjam\":{\"host\":\"ninjam.com:2049\",\"user\":\"jamma_guest\",\"pass\":\"\",\"workdir\":\"\"},\"stations\":[{\"name\":\"Station1\",\"stationtype\":0,\"allowedmidichannels\":[1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16],\"takes\":[]}],\"quantisesamps\":1,\"quantisation\":\"off\"}";

class JamFile::Reader
{
public:
	static std::optional<double> Number(const Json::JsonValue* value)
	{
		if (const auto integer = std::get_if<long>(value)) return static_cast<double>(*integer);
		if (const auto integer = std::get_if<unsigned long>(value)) return static_cast<double>(*integer);
		if (const auto decimal = std::get_if<double>(value)) return *decimal;
		return std::nullopt;
	}

	static bool Gain(const Json::JsonPart& object, const char* key, float& gain)
	{
		const auto value = Number(Json::Field(object, key));
		if (!value || !(*value >= 0 && *value <= 1)) return false;
		gain = static_cast<float>(*value);
		return true;
	}

	static bool ValidBinding(const std::string& id, const KnobJob& job)
	{
		using Kind = KnobJob::Kind;
		if (id.empty() || id.size() > 256 || id.find('\0') != std::string::npos ||
			!(job.Low >= 0 && job.Low <= 1 && job.High >= 0 && job.High <= 1) || job.Low == job.High) return false;
		if (job.Type == Kind::StationGroup)
		{
			std::set<std::string> unique;
			return job.StationIds.size() >= 2 && std::ranges::all_of(job.StationIds, [&](const auto& station) {
				return !station.empty() && station.size() <= 256 && station.find('\0') == std::string::npos &&
					unique.insert(station).second;
			});
		}
		if (!job.StationIds.empty()) return false;
		if (job.Type == Kind::Send || job.Type == Kind::Trim) return true;
		const bool bus = job.Scope == "returnA" || job.Scope == "master";
		if (job.StationId.size() > 256 || job.TakeId.size() > 256 || job.LoopId.size() > 256 ||
			(!bus && job.Scope != "station" && job.Scope != "take" && job.Scope != "loop") ||
			bus != job.StationId.empty() || (job.Scope == "loop" || job.Scope == "take") == job.TakeId.empty() ||
			(job.Scope == "loop") == job.LoopId.empty()) return false;
		if (job.Type == Kind::FixedSend) return !bus;
		return job.Type == Kind::Parameter && !job.Class.empty() && !job.Name.empty() && !job.PluginId.empty() &&
			job.PluginId.size() <= 256 && job.Class.size() <= 1024 && job.Name.size() <= 1024;
	}

	static bool ValidProgramRacks(const Performance& fx, const Performance& master)
	{
		if (!(fx.Trim >= 0.f && fx.Trim <= 1.f) || !(fx.MonitorSend >= 0.f && fx.MonitorSend <= 1.f) ||
			!master.WetId.empty() || (master.Slots.empty() && master.Enabled) ||
			(fx.Slots.empty() ? fx.Enabled || !fx.WetId.empty() : fx.Slots.front().Id != fx.WetId)) return false;
		constexpr std::size_t maxStateBytes = 64u * 1024u * 1024u;
		std::size_t bytes = 0;
		for (const auto* rack : {&fx, &master})
		{
			if (rack->Slots.size() > 8) return false;
			for (const auto& entry : rack->Slots)
			{
				if (entry.Path.empty() || entry.Id.empty() || entry.Id.size() > 256 || !entry.Frozen.empty() ||
					entry.ProgramClass.empty() || !entry.GroupId.empty() || entry.MidiEnabled ||
					entry.State.size() > maxStateBytes - bytes ||
					(!entry.State.empty() && VstEntry::EncodeState(entry.DecodeState()) != entry.State)) return false;
				bytes += entry.State.size();
			}
		}
		return true;
	}

	static bool ReadFx(const Json::JsonPart& json, Performance& fx, Performance& master)
	{
		const auto targeting = Json::Value<std::string>(json, "targeting");
		if (Json::Field(json, "monitorSendA") && !Gain(json, "monitorSendA", fx.MonitorSend)) return false;
		fx.FollowDepth = targeting == "followDepth";
		if (Json::Value<unsigned long>(json, "version") != 2 || (!fx.FollowDepth && targeting != "wholeStation")) return false;
		const auto rack = Json::Get<Json::JsonPart>(json, "returnA");
		const auto entries = Json::Field(json, "bindings");
		const std::vector<Json::JsonPart> empty;
		const auto jobs = entries ? Json::ArrayOrEmpty<Json::JsonPart>(entries) : &empty;
		if (!rack || !jobs || !Gain(*rack, "trim", fx.Trim)) return false;
		const auto muted = Json::Get<bool>(*rack, "muted");
		if (!muted) return false;
		fx.Enabled = !*muted;
		fx.WetId = Json::Value<std::string>(*rack, "wetSlotId");
		const auto readSlots = [&](const Json::JsonPart& group, Performance& bus) {
			const auto slots = Json::ArrayOrEmpty<Json::JsonPart>(Json::Field(group, "slots"));
			if (!slots || slots->size() > 8) return false;
			for (const auto& object : *slots)
			{
				auto entry = VstEntry::FromJson(object);
				if (!entry || !Json::Get<std::string>(object, "state")) return false;
				bus.Slots.push_back(std::move(*entry));
			}
			return true;
		};
		if (!readSlots(*rack, fx)) return false;
		if (Json::Field(json, "master"))
		{
			const auto insert = Json::Get<Json::JsonPart>(json, "master");
			if (!insert || !readSlots(*insert, master)) return false;
			const auto enabled = Json::Get<bool>(*insert, "enabled");
			if (!enabled) return false;
			master.Enabled = *enabled;
		}
		if (!ValidProgramRacks(fx, master)) return false;
		for (const auto& part : *jobs)
		{
			const auto tag = Json::Value<std::string>(part, "kind");
			const auto key = Json::Value<std::string>(part, "id");
			if (fx.Controls.contains(key)) return false;
			auto& job = fx.Controls[key];
			using Kind = KnobJob::Kind;
			if (tag == "selectionSend") job.Type = Kind::Send;
			else if (tag == "returnTrim") job.Type = Kind::Trim;
			else if (tag == "fixedSend") job.Type = Kind::FixedSend;
			else if (tag == "stationGroup") job.Type = Kind::StationGroup;
			else if (tag == "parameter") job.Type = Kind::Parameter;
			else return false;
			if (Json::Field(part, "monitorFallback"))
			{
				const auto fallback = Json::Get<bool>(part, "monitorFallback");
				if (job.Type != Kind::Send || !fallback) return false;
				job.MonitorFallback = *fallback;
			}
			if ((Json::Field(part, "min") && !Gain(part, "min", job.Low)) ||
				(Json::Field(part, "max") && !Gain(part, "max", job.High)) || job.Low == job.High) return false;
			if (const auto ids = Json::Field(part, "stationIds"))
			{
				const auto stations = Json::ArrayOrEmpty<std::string>(ids);
				if (job.Type != Kind::StationGroup || !stations) return false;
				job.StationIds = *stations;
				continue;
			}
			if (job.Type == Kind::Send || job.Type == Kind::Trim) continue;
			job.Scope = Json::Value<std::string>(part, "scope");
			job.StationId = Json::Value<std::string>(part, "stationId");
			job.TakeId = Json::Value<std::string>(part, "takeId");
			job.LoopId = Json::Value<std::string>(part, "loopId");
			if (job.Type == Kind::FixedSend) continue;
			job.Class = Json::Value<std::string>(part, "class");
			job.PluginId = Json::Value<std::string>(part, "pluginId");
			job.Name = Json::Value<std::string>(part, "name");
			const auto id = Json::Get<unsigned long>(part, "parameterId");
			if (!id) return false;
			job.Index = *id;
		}
		for (const auto& [id, job] : fx.Controls) if (!ValidBinding(id, job)) return false;
		return true;
	}

	static std::optional<int> LegacyInt(const Json::JsonValue* value)
	{
		if (const auto integer = std::get_if<long>(value)) return static_cast<int>(*integer);
		if (const auto integer = std::get_if<unsigned long>(value)) return static_cast<int>(*integer);
		if (const auto decimal = std::get_if<double>(value); decimal && std::isfinite(*decimal)
			&& *decimal > static_cast<double>((std::numeric_limits<int>::min)()) - 1.0
			&& *decimal < static_cast<double>((std::numeric_limits<int>::max)()) + 1.0)
			return static_cast<int>(*decimal);
		return std::nullopt;
	}

	static std::int32_t Offset(const Json::JsonPart& json, const char* key)
	{
		const auto value = Json::Field(json, key);
		return value ? ParseInt32Clamped(*value, 0) : 0;
	}

	static double PlaybackRate(const Json::JsonPart& json, const char* key)
	{
		const auto field = Json::Field(json, key);
		if (!field) return 1.0;
		const auto value = Number(field);
		if (value && *value >= 0.5 && *value <= 2.0) return *value;
		std::cout << "JamFile: invalid " << key << "; using 1.0" << std::endl;
		return 1.0;
	}

	template<typename Owner>
	static bool AudioRoutes(const Json::JsonPart& json, std::size_t inputLimit, Owner& owner)
	{
		const auto field = Json::Field(json, "audioRoutes");
		owner.HasAudioRoutes = field != nullptr;
		if (!field) return true;

		const auto rows = Json::ArrayOrEmpty<Json::JsonPart>(field);
		if (!rows || rows->size() > inputLimit) return false;
		std::vector<bool> seenInputs(inputLimit);
		for (const auto& row : *rows)
		{
			const auto input = Json::Get<unsigned long>(row, "input");
			const auto outputs = Json::ArrayOrEmpty<unsigned long>(Json::Field(row, "outputs"));
			if (!input || *input >= inputLimit || seenInputs[*input] || !outputs
				|| outputs->size() > MaxAudioRouteChannels) return false;
			seenInputs[*input] = true;
			std::array<bool, MaxAudioRouteChannels> seenOutputs{};
			for (const auto output : *outputs)
			{
				if (output >= MaxAudioRouteChannels || seenOutputs[output]) return false;
				seenOutputs[output] = true;
			}
			if (owner.AudioRoutes.size() <= *input) owner.AudioRoutes.resize(*input + 1u);
			owner.AudioRoutes[*input] = *outputs;
		}
		return true;
	}

	static bool StereoLinks(const Json::JsonPart& json, audio::StereoLinks& links)
	{
		const auto field = Json::Field(json, "stereoLinks");
		if (!field) return true;
		const auto entries = Json::ArrayOrEmpty<Json::JsonPart>(field);
		if (!entries || entries->size() > JamFile::MaxAudioRouteChannels) return false;
		links.reserve(entries->size());
		for (const auto& entry : *entries)
		{
			const auto left = Json::GetUnsigned(entry, "left");
			const auto balance = Number(Json::Field(entry, "balance"));
			if (!left || !balance || !std::isfinite(*balance) || *balance < -1.0 || *balance > 1.0)
				return false;
			links.push_back({ static_cast<unsigned int>(*left), static_cast<float>(*balance) });
		}
		return true;
	}

	static bool DisabledAutoLinks(const Json::JsonPart& json, std::vector<unsigned int>& gaps)
	{
		const auto field = Json::Field(json, "disabledAutoLinks");
		if (!field) return true;
		const auto values = Json::ArrayOrEmpty<unsigned long>(field);
		if (!values || values->size() > JamFile::MaxAudioRouteChannels) return false;
		gaps.reserve(values->size());
		for (const auto value : *values)
		{
			if (value >= JamFile::MaxAudioRouteChannels - 1u) return false;
			gaps.push_back(static_cast<unsigned int>(value));
		}
		return true;
	}

	static bool ValidStereoOwner(const audio::StereoLinks& links,
		const std::vector<double>& levels,
		const std::vector<std::vector<unsigned long>>& routes,
		unsigned int outputLimit)
	{
		if (links.empty()) return true;
		if (!audio::StereoLayout::Valid(links, static_cast<unsigned int>(levels.size()))
			|| routes.size() > levels.size()) return false;
		auto paddedRoutes = routes;
		paddedRoutes.resize(levels.size());
		if (!audio::StereoLayout::Compatible(links, paddedRoutes, outputLimit)) return false;
		return audio::StereoLayout::ValidLevels(links, levels);
	}

	static bool ValidStationStereo(const JamFile::Station& station)
	{
		std::vector<std::vector<unsigned long>> routes = station.AudioRoutes;
		if (!station.HasAudioRoutes)
		{
			routes.resize(station.BusLevels.size());
			for (std::size_t i = 0u; i < routes.size(); ++i) routes[i].push_back(static_cast<unsigned long>(i));
		}
		if (!ValidStereoOwner(station.StereoLinks, station.BusLevels, routes,
			static_cast<unsigned int>(MaxAudioRouteChannels))) return false;
		std::vector<bool> seen(MaxAudioRouteChannels, false);
		for (const auto gap : station.DisabledAutoLinks)
		{
			if (gap >= MaxAudioRouteChannels - 1u || seen[gap]
				|| std::any_of(station.StereoLinks.begin(), station.StereoLinks.end(),
					[gap](const auto& link) { return link.Left == gap; })) return false;
			seen[gap] = true;
		}
		std::vector<unsigned> destinationGaps;
		for (const auto& link : station.StereoLinks) destinationGaps.push_back(link.Left);
		for (const auto& take : station.LoopTakes)
		{
			if (take.StereoLinks.empty()) continue;
			auto takeRoutes = take.AudioRoutes;
			if (!take.HasAudioRoutes)
			{
				takeRoutes.resize(take.Loops.size());
				for (std::size_t i = 0u; i < takeRoutes.size(); ++i) takeRoutes[i].push_back(static_cast<unsigned long>(i));
			}
			if (takeRoutes.size() > take.Loops.size()) return false;
			takeRoutes.resize(take.Loops.size());
			if (!audio::StereoLayout::Compatible(take.StereoLinks, takeRoutes,
				static_cast<unsigned int>(station.BusLevels.size()))) return false;
			if (!audio::StereoLayout::ReserveDestinations(destinationGaps, take.StereoLinks, takeRoutes)) return false;
		}
		return true;
	}

	static bool MixerLevels(const Json::JsonPart& json, double& master, std::vector<double>& buses)
	{
		if (const auto level = Json::Field(json, "masterLevel"))
		{
			const auto number = Number(level);
			if (!number || !std::isfinite(*number)) return false;
			master = *number;
		}
		const auto field = Json::Field(json, "busLevels");
		if (!field) return true;
		if (const auto decimals = Json::ArrayOrEmpty<double>(field))
		{
			if (std::any_of(decimals->begin(), decimals->end(), [](double value) { return !std::isfinite(value); }))
				return false;
			buses = *decimals;
		}
		else if (const auto integers = Json::Array<long>(field))
			buses.assign(integers->begin(), integers->end());
		else if (const auto integers = Json::Array<unsigned long>(field))
			buses.assign(integers->begin(), integers->end());
		else
			return false;
		return true;
	}

	static std::vector<VstEntry> VstChain(const Json::JsonPart& json)
	{
		std::vector<VstEntry> entries;
		if (const auto objects = MaterialArray(Json::Field(json, "vst")))
			for (const auto& object : *objects)
				if (auto entry = VstEntry::FromJson(object)) entries.push_back(std::move(*entry));
		return entries;
	}

	static std::optional<std::vector<VstEntry>> Rack(const Json::JsonPart& json, const char* key)
	{
		const auto objects = Json::Array<Json::JsonPart>(Json::Field(json, key));
		if (!objects || objects->empty() || objects->size() > MaxActiveRackPlugins) return std::nullopt;
		std::vector<VstEntry> entries;
		entries.reserve(objects->size());
		for (const auto& object : *objects)
		{
			auto entry = VstEntry::FromJson(object);
			if (!entry) return std::nullopt;
			entries.push_back(std::move(*entry));
		}
		return entries;
	}

	static const std::vector<Json::JsonPart>* MaterialArray(const Json::JsonValue* field)
	{
		if (const auto recovered = std::get_if<Json::RecoveredObjectArray>(field)) return &recovered->Objects;
		return Json::ArrayOrEmpty<Json::JsonPart>(field);
	}

	static bool FormatVersion(const std::string& text, JamFile& jam);
	static bool TriggerHistories(const Json::JsonPart& json, JamFile& jam);
	static bool Transport(const Json::JsonPart& json, JamFile& jam);
	static void LegacyFields(const Json::JsonPart& json, JamFile& jam);
	static std::optional<midi::ArpPattern> ReadArp(const Json::JsonValue& field);
	static bool MidiStreams(const Json::JsonPart& json, std::vector<MidiStream>& streams);

private:
	static utils::Timer::QuantisationType Quantisation(const std::string& text)
	{
		if (text == "multiple") return utils::Timer::QUANTISE_MULTIPLE;
		if (text == "power") return utils::Timer::QUANTISE_POWER;
		return utils::Timer::QUANTISE_OFF;
	}
};

bool JamFile::ValidSavedRouting(const std::vector<VstEntry>& entries,
	const std::array<midi::MidiChannelRoute, 16>& routes, bool allowMissingIdentities)
{
	if (entries.size() > MaxActiveRackPlugins) return false;
	std::vector<std::string> ids;
	for (const auto& entry : entries)
	{
		// Import precedes collision-aware legacy identity migration in IoSessionLoader.
		if (allowMissingIdentities && entry.Id.empty()) continue;
		if (entry.Id.empty() || !NativeMidiSidecar::ValidatePluginIdentity(entry.Id)
			|| std::find(ids.begin(), ids.end(), entry.Id) != ids.end()) return false;
		ids.push_back(entry.Id);
	}
	for (const auto& route : routes)
	{
		if (route.PluginIds.size() > MaxActiveRackPlugins) return false;
		ids.clear();
		for (const auto& id : route.PluginIds)
		{
			if (id.empty() || !NativeMidiSidecar::ValidatePluginIdentity(id)
				|| std::find(ids.begin(), ids.end(), id) != ids.end()) return false;
			ids.push_back(id);
		}
	}
	return true;
}

bool JamFile::MidiStreamRack::Valid() const
{
	return ValidSavedRouting(Entries, {}) && !IngressPluginId.empty()
		&& std::any_of(Entries.begin(), Entries.end(), [&](const auto& entry) { return entry.Id == IngressPluginId; });
}

bool JamFile::ParseMidiChannelRoutes(const Json::JsonPart& json, std::array<midi::MidiChannelRoute, 16>& routes)
{
	const auto field = Json::Field(json, "midiChannelRoutes");
	if (!field) return true;
	const auto channels = Json::Array<Json::JsonPart>(field);
	if (!channels || channels->size() != routes.size()) return false;
	std::size_t totalBytes = 0u;
	for (std::size_t channel = 0; channel < channels->size(); ++channel)
	{
		const auto& object = (*channels)[channel];
		auto& ids = routes[channel].PluginIds;
		const auto entries = Json::ArrayOrEmpty<std::string>(Json::Field(object, "plugins"));
		if (!entries || entries->size() > MaxMidiRouteRecoveryIdsPerChannel) return false;
		for (const auto& id : *entries)
		{
			if (id.size() > MaxMidiRouteRecoveryBytes - totalBytes) return false;
			totalBytes += id.size();
		}
		ids = *entries;
		if (const auto raw = Json::Field(object, "rawPluginIdsBase64"))
		{
			const auto encoded = Json::Array<std::string>(raw);
			if (!encoded || !ids.empty() || encoded->size() > MaxMidiRouteRecoveryIdsPerChannel) return false;
			ids.reserve(encoded->size());
			for (const auto& item : *encoded)
			{
				if (item.compare(0u, 4u, "b64:") != 0) return false;
				if (item.size() - 4u > 4u * ((MaxMidiRouteRecoveryBytes - totalBytes + 2u) / 3u)) return false;
				const auto encodedId = item.substr(4u);
				const auto bytes = utils::Base64Decode(encodedId);
				if (bytes.size() > MaxMidiRouteRecoveryBytes - totalBytes || utils::Base64Encode(bytes) != encodedId) return false;
				totalBytes += bytes.size();
				ids.emplace_back(bytes.begin(), bytes.end());
			}
		}
	}
	return true;
}

std::optional<std::vector<int>> JamFile::ParseAllowedMidiChannels(const Json::JsonPart& json)
{
	const auto found = json.KeyValues.find("allowedmidichannels");
	if (found == json.KeyValues.end()) return std::nullopt;
	std::array<bool, 16> enabled{};
	if (const auto array = std::get_if<Json::JsonArray>(&found->second))
	{
		std::visit([&](const auto& values)
		{
			using Value = typename std::decay_t<decltype(values)>::value_type;
			if constexpr (std::is_same_v<Value, long> || std::is_same_v<Value, unsigned long> || std::is_same_v<Value, double>)
				for (const auto value : values)
					if (std::isfinite(static_cast<double>(value)) && value >= 1 && value < 17)
						enabled[static_cast<std::size_t>(value) - 1u] = true;
		}, array->Array);
	}
	std::vector<int> channels;
	for (auto channel = 0u; channel < enabled.size(); ++channel)
		if (enabled[channel]) channels.push_back(static_cast<int>(channel) + 1);
	return channels;
}

std::int32_t JamFile::ParseInt32Clamped(const Json::JsonValue& value, std::int32_t fallback) noexcept
{
	const auto number = Reader::Number(&value);
	if (!number || !std::isfinite(*number)) return fallback;
	constexpr auto minimum = static_cast<double>((std::numeric_limits<std::int32_t>::min)());
	constexpr auto maximum = static_cast<double>((std::numeric_limits<std::int32_t>::max)());
	return static_cast<std::int32_t>(std::clamp(*number, minimum, maximum));
}

bool JamFile::IsSafeSidecarPath(const std::string& path) noexcept
{
	if (path.empty() || path.size() > 1024u)
		return false;
	const std::filesystem::path candidate(path);
	if (candidate.is_absolute() || candidate.has_root_name() || candidate.has_root_directory())
		return false;
	for (const auto& component : candidate)
	{
		if (component == "..")
			return false;
	}
	return candidate.lexically_normal() == candidate && candidate.filename() != ".";
}

std::optional<std::uint64_t> JamFile::ParseStrictUint64(const std::string& text) noexcept
{
	if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos)
		return std::nullopt;
	try
	{
		std::size_t consumed = 0u;
		const auto value = std::stoull(text, &consumed, 10);
		return consumed == text.size() ? std::optional<std::uint64_t>(static_cast<std::uint64_t>(value)) : std::nullopt;
	}
	catch (const std::exception&) { return std::nullopt; }
}

bool JamFile::Reader::FormatVersion(const std::string& text, JamFile& jam)
{
	static const std::regex versionPattern(R"(^([0-9]+)\.([0-9]+)\.([0-9]+)$)");
	std::smatch match;
	if (!std::regex_match(text, match, versionPattern))
	{
		std::cout << "JamFile: malformed formatVersion '" << text << "'" << std::endl;
		return false;
	}
	const auto parseComponent = [&](std::size_t index, unsigned int& value)
	{
		const auto component = match[index].str();
		const auto end = component.data() + component.size();
		const auto parsed = std::from_chars(component.data(), end, value);
		return parsed.ec == std::errc{} && parsed.ptr == end;
	};
	if (!parseComponent(1, jam.FormatMajor) || !parseComponent(2, jam.FormatMinor) || !parseComponent(3, jam.FormatPatch))
	{
		std::cout << "JamFile: invalid formatVersion '" << text << "'" << std::endl;
		return false;
	}
	if (jam.FormatMajor > CurrentFormatMajor && text != "1.0.1" && text != "1.2.0")
	{
		std::cout << "JamFile: formatVersion '" << text << "' has unsupported newer major" << std::endl;
		return false;
	}
	jam.Version = VERSION_V;
	if (jam.FormatMajor != CurrentFormatMajor || jam.FormatMinor != CurrentFormatMinor || jam.FormatPatch != CurrentFormatPatch)
		std::cout << "JamFile: best-effort load for formatVersion '" << text << "'" << std::endl;
	return true;
}

bool JamFile::Reader::TriggerHistories(const Json::JsonPart& json, JamFile& jam)
{
	const auto field = Json::Field(json, "triggerHistories");
	if (!field) return true;
	const auto histories = Json::ArrayOrEmpty<Json::JsonPart>(field);
	if (!histories) return false;
	for (const auto& object : *histories)
	{
		const auto id = Json::Get<std::string>(object, "triggerId");
		const auto entries = Json::ArrayOrEmpty<Json::JsonPart>(Json::Field(object, "takes"));
		if (!id || id->empty() || !entries || entries->size() > MaxTriggerHistoryPerTrigger) return false;
		if (std::any_of(jam.TriggerHistories.begin(), jam.TriggerHistories.end(), [&](const auto& existing)
			{ return existing.TriggerId == *id; })) return false;

		TriggerHistory history;
		history.TriggerId = *id;
		for (const auto& entry : *entries)
		{
			const auto sourceType = Json::GetUnsigned(entry, "sourceType");
			const auto sourceId = Json::Get<std::string>(entry, "sourceTakeId");
			const auto targetId = Json::Get<std::string>(entry, "targetTakeId");
			if (!sourceType || *sourceType > 2u || !sourceId || !targetId || targetId->empty()) return false;
			history.Takes.push_back({*sourceType, *sourceId, *targetId});
		}
		jam.TriggerHistories.push_back(std::move(history));
	}
	return true;
}

bool JamFile::Reader::Transport(const Json::JsonPart& json, JamFile& jam)
{
	if (const auto field = Json::Field(json, "initialized"))
	{
		const auto initialized = std::get_if<bool>(field);
		if (!initialized)
		{
			std::cout << "JamFile: invalid transport initialized flag" << std::endl;
			return false;
		}
		jam.TransportInitialised = *initialized;
	}
	if (jam.TransportInitialised)
	{
		const auto masterLength = Json::Get<unsigned long>(json, "masterLengthSamps");
		const auto quantise = Json::Get<unsigned long>(json, "quantiseSamps");
		const auto absolute = Json::Get<std::string>(json, "absoluteSamplePos");
		if (!masterLength || *masterLength == 0u || *masterLength > MaxLoopLengthSamps || !quantise || *quantise == 0u || !absolute)
		{
			std::cout << "JamFile: invalid essential transport field" << std::endl;
			return false;
		}
		const auto position = ParseStrictUint64(*absolute);
		if (!position)
		{
			std::cout << "JamFile: invalid absoluteSamplePos" << std::endl;
			return false;
		}
		jam.MasterLengthSamps = *masterLength;
		jam.QuantiseSamps = static_cast<unsigned int>(*quantise);
		jam.AbsoluteSamplePos = *position;
		jam.Quantisation = Quantisation(Json::Value<std::string>(json, "quantisation"));
	}
	jam.PlaybackRate = PlaybackRate(json, "playbackRate");
	jam.MasterRecordingPlaybackRate = PlaybackRate(json, "masterRecordingPlaybackRate");
	if (const auto bpi = Json::GetUnsigned(json, "masterBeatsPerInterval"); bpi && *bpi > 0u && *bpi <= 8192u)
		jam.MasterBeatsPerInterval = *bpi;
	if (const auto state = Json::Get<std::string>(json, "globalMidiQuantState"))
		jam.GlobalMidiQuantStateValue = *state == "all" ? GlobalMidiQuantState::All
			: *state == "mixed" ? GlobalMidiQuantState::Mixed : GlobalMidiQuantState::Off;
	const auto identity = [](const Json::JsonPart& object, const char* key)
	{
		const auto value = Json::Get<std::string>(object, key);
		return value && value->size() <= 1024u ? *value : std::string{};
	};
	jam.MasterAudioLoopId = identity(json, "masterAudioLoopId");
	if (const auto chosen = Json::Field(json, "chosenMaster"))
	{
		jam.ChosenMaster.emplace(); // Present but invalid stays distinct from legacy absence.
		if (const auto fields = std::get_if<Json::JsonPart>(chosen))
		{
			jam.ChosenMaster->StationId = identity(*fields, "stationId");
			jam.ChosenMaster->TakeId = identity(*fields, "takeId");
			if (Json::Field(*fields, "audioLoopId")) jam.ChosenMaster->AudioLoopId = identity(*fields, "audioLoopId");
		}
	}
	if (const auto fraction = Json::Get<unsigned long>(json, "defaultMidiQuantFraction");
		fraction && *fraction < midi::MidiQuantisationFractionCount)
		jam.DefaultMidiQuantFraction = static_cast<midi::MidiQuantisationFraction>(*fraction);
	if (Json::Field(json, "globalPhaseOffsetSamps"))
		jam.GlobalPhaseOffsetSamps = Offset(json, "globalPhaseOffsetSamps");
	jam.TransportOffsetLoopFrac = Json::Value<double>(json, "transportOffsetLoopFrac");
	if (!std::isfinite(jam.TransportOffsetLoopFrac) || jam.TransportOffsetLoopFrac < -1.0 || jam.TransportOffsetLoopFrac > 1.0)
	{
		std::cout << "JamFile: invalid transport offset" << std::endl;
		return false;
	}
	return true;
}

void JamFile::Reader::LegacyFields(const Json::JsonPart& json, JamFile& jam)
{
	if (const auto field = Json::Field(json, "globalmidiquantstate"))
	{
		if (const auto text = std::get_if<std::string>(field))
		{
			auto state = *text;
			std::transform(state.begin(), state.end(), state.begin(),
				[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			if (state == "off") jam.GlobalMidiQuantStateValue = GlobalMidiQuantState::Off;
			else if (state == "mixed" || state == "x") jam.GlobalMidiQuantStateValue = GlobalMidiQuantState::Mixed;
			else if (state == "all") jam.GlobalMidiQuantStateValue = GlobalMidiQuantState::All;
		}
		else if (const auto number = LegacyInt(field))
			jam.GlobalMidiQuantStateValue = *number == static_cast<int>(GlobalMidiQuantState::Off) ? GlobalMidiQuantState::Off
				: *number == static_cast<int>(GlobalMidiQuantState::All) ? GlobalMidiQuantState::All : GlobalMidiQuantState::Mixed;
	}
	if (Json::Field(json, "globalphaseoffsetsamps"))
		jam.GlobalPhaseOffsetSamps = Offset(json, "globalphaseoffsetsamps");
	if (const auto field = Json::Field(json, "transportoffsetloopfrac"))
	{
		const auto value = Number(field).value_or(0.0);
		jam.TransportOffsetLoopFrac = std::isfinite(value) ? std::clamp(value, -1.0, 1.0) : 0.0;
	}
	jam.Quantisation = Quantisation(Json::Value<std::string>(json, "quantisation"));
}

std::optional<JamFile> JamFile::FromStream(std::stringstream ss)
{
	const auto root = Json::FromStream(std::move(ss), Json::ObjectArrayRecovery::LeadingObject);
	if (!root)
	{
		std::cout << "JamFile: invalid JSON" << std::endl;
		return std::nullopt;
	}
	const auto json = std::get_if<Json::JsonPart>(&*root);
	if (!json)
	{
		std::cout << "JamFile: root is not an object" << std::endl;
		return std::nullopt;
	}
	const auto name = Json::Get<std::string>(*json, "name");
	if (!name) return std::nullopt;

	JamFile jam{};
	jam.Name = *name;
	if (Json::Field(*json, "masterOutputGain") && !Reader::Gain(*json, "masterOutputGain", jam.MasterOutputGain))
		return std::nullopt;
	jam.Version = VERSION_LEGACY;
	jam.FormatMajor = jam.FormatMinor = jam.FormatPatch = 0u;
	jam.QuantiseSamps = 0u;

	const auto version = Json::Field(*json, "formatVersion");
	if (version)
	{
		const auto text = std::get_if<std::string>(version);
		if (!text)
		{
			std::cout << "JamFile: invalid formatVersion" << std::endl;
			return std::nullopt;
		}
		if (!Reader::FormatVersion(*text, jam)) return std::nullopt;
	}
	else
	{
		if (const auto ninjam = Json::Get<Json::JsonPart>(*json, "ninjam"))
			jam.Ninjam = NinjamConfig::FromJson(*ninjam);
		jam.TimerTicks = Json::Value<unsigned long>(*json, "timerticks");
		jam.QuantiseSamps = static_cast<unsigned int>(Json::Value<unsigned long>(*json, "quantisesamps"));
	}

	const bool performance = jam.FormatMajor == 1 && jam.FormatMinor == 2;
	if (performance || Json::Field(*json, "performanceFx"))
	{
		const auto block = Json::Get<Json::JsonPart>(*json, "performanceFx");
		if (!performance || !block || !Reader::ReadFx(*block, jam.Fx, jam.Master)) return std::nullopt;
	}

	if (const auto stations = Reader::MaterialArray(Json::Field(*json, "stations")))
	{
		if (stations->size() > MaxStations)
		{
			std::cout << "JamFile: station count exceeds limit" << std::endl;
			return std::nullopt;
		}
		for (const auto& object : *stations)
		{
			const auto validSend = [performance](const auto& owner, float& gain) {
				return !Json::Field(owner, "fxSendA") || (performance && Reader::Gain(owner, "fxSendA", gain));
			};
			float parent = 0;
			if (!validSend(object, parent)) return std::nullopt;
			if (const auto takes = Reader::MaterialArray(Json::Field(object, "takes")))
				for (const auto& take : *takes)
				{
					float middle = 0;
					if (!validSend(take, middle) || (parent && middle)) return std::nullopt;
					if (const auto loops = Reader::MaterialArray(Json::Field(take, "loops")))
						for (const auto& loop : *loops)
						{
							float leaf = 0;
							if (!validSend(loop, leaf) || (leaf && (parent || middle))) return std::nullopt;
						}
				}
			if (auto station = Station::FromJson(object)) jam.Stations.push_back(std::move(*station));
			else
			{
				bool hasExplicitStereo = Json::Field(object, "stereoLinks")
					|| Json::Field(object, "disabledAutoLinks");
				if (const auto takes = Reader::MaterialArray(Json::Field(object, "takes")))
					for (const auto& take : *takes)
						hasExplicitStereo = hasExplicitStereo || Json::Field(take, "stereoLinks");
				if (hasExplicitStereo)
				{
					std::cout << "JamFile: invalid explicit stereo state; rejecting session" << std::endl;
					return std::nullopt;
				}
				std::cout << "JamFile: skipped invalid station" << std::endl;
			}
		}
	}
	if (!PerformanceGroupPersistence::Read(*json, jam) || !Reader::TriggerHistories(*json, jam))
		return std::nullopt;

	if (const auto field = Json::Field(*json, "transport"))
	{
		const auto transport = std::get_if<Json::JsonPart>(field);
		if (!transport)
		{
			std::cout << "JamFile: invalid transport object" << std::endl;
			return std::nullopt;
		}
		if (!Reader::Transport(*transport, jam)) return std::nullopt;
	}
	else if (version)
	{
		std::cout << "JamFile: current format requires transport" << std::endl;
		return std::nullopt;
	}

	if (!jam.TransportInitialised)
	{
		for (const auto& station : jam.Stations)
			for (const auto& take : station.LoopTakes)
				if (!take.Loops.empty() || !take.MidiStreams.empty())
				{
					std::cout << "JamFile: uninitialised transport cannot contain recorded loops" << std::endl;
					return std::nullopt;
				}
	}
	if (!version)
		Reader::LegacyFields(*json, jam);
	else if (jam.Stations.empty())
	{
		std::cout << "JamFile: no constructible stations" << std::endl;
		return std::nullopt;
	}
	if (!PerformanceGroupPersistence::ValidateIdentities(jam)) return std::nullopt;

	// Bound the entire decoded session before opening even the first asset.
	std::size_t remaining = engine::FreezeOperation::SessionBytes / sizeof(float);
	const auto reserve = [&](const std::vector<VstEntry>& slots) {
		if (slots.empty() || slots.front().Frozen.empty()) return true;
		if (jam.FormatMajor != 1u) return false;
		std::istringstream input(slots.front().Frozen);
		input.imbue(std::locale::classic());
		std::string tag, file, owner;
		unsigned int version, rate, length, width;
		double baseline;
		if (!(input >> tag >> version >> file >> std::quoted(owner) >> rate >> baseline >> length >> width)
			|| !length || !width || length > remaining / width) return false;
		remaining -= std::size_t{length} * width;
		return true;
	};
	for (const auto& station : jam.Stations)
	{
		if (!reserve(station.VstChain)) return std::nullopt;
		for (const auto& take : station.LoopTakes)
		{
			if (!reserve(take.VstChain)) return std::nullopt;
			for (const auto& loop : take.Loops) if (!reserve(loop.VstChain)) return std::nullopt;
			for (const auto& stream : take.MidiStreams) if (stream.Rack && !reserve(stream.Rack->Entries)) return std::nullopt;
		}
	}
	return jam;
}

bool JamFile::ToStream(const JamFile& jam, std::stringstream& ss, std::string* error)
{
	const auto fail = [error](const char* reason) {
		if (error) *error = reason;
		return false;
	};
	if (!PerformanceGroupPersistence::ValidateIdentities(jam)) return fail("Duplicate or invalid session identity");
	if (!Reader::ValidProgramRacks(jam.Fx, jam.Master)) return fail("Invalid performance rack");
	for (const auto& [id, job] : jam.Fx.Controls)
		if ((job.MonitorFallback && job.Type != KnobJob::Kind::Send) || !Reader::ValidBinding(id, job)) return fail("Invalid performance binding");
	const auto sendLevel = [](float value) { return std::isfinite(value) && value >= 0 && value <= 1; };
	for (const auto& station : jam.Stations)
	{
		if (!sendLevel(station.FxSend)) return fail("Invalid Station send");
		for (const auto& take : station.LoopTakes)
		{
			if (!sendLevel(take.FxSend) || (station.FxSend && take.FxSend)) return fail("Invalid or overlapping Take send");
			for (const auto& leaf : take.Loops)
				if (!sendLevel(leaf.FxSend) || (leaf.FxSend && (station.FxSend || take.FxSend)))
					return fail("Invalid or overlapping Loop send");
		}
	}
	const auto validRoutes = [](const std::array<midi::MidiChannelRoute, 16>& routes)
	{
		std::size_t totalBytes = 0u;
		for (const auto& route : routes)
		{
			if (route.PluginIds.size() > MaxMidiRouteRecoveryIdsPerChannel) return false;
			for (const auto& id : route.PluginIds)
			{
				if (id.size() > MaxMidiRouteRecoveryBytes - totalBytes) return false;
				totalBytes += id.size();
			}
		}
		return true;
	};
	for (const auto& station : jam.Stations)
	{
		if (!validRoutes(station.MidiChannelRoutes)) return fail("MIDI route recovery data exceeds import limits");
		if (!Reader::ValidStationStereo(station)) return fail("Invalid Station stereo links, exclusions, levels, or bus sends");
		for (const auto& take : station.LoopTakes)
		{
			std::vector<double> loopLevels;
			loopLevels.reserve(take.Loops.size());
			for (const auto& loop : take.Loops) loopLevels.push_back(loop.Level);
			if (!Reader::ValidStereoOwner(take.StereoLinks, loopLevels,
				take.AudioRoutes, static_cast<unsigned int>(MaxAudioRouteChannels)))
				return fail("Invalid take stereo links, levels, or routes");
			if (!JamFile::ValidSavedRouting(take.VstChain, take.MidiChannelRoutes)) return fail("Invalid child MIDI routing");
			for (const auto& loop : take.Loops)
				if (!JamFile::ValidSavedRouting(loop.VstChain, loop.MidiChannelRoutes)) return fail("Invalid child MIDI routing");
		}
	}

	auto escapeJsonString = [](const std::string& s) -> std::string {
		std::string escaped;
		escaped.reserve(s.size());
		const char* HEX_DIGITS = "0123456789abcdef";

		for (unsigned char c : s)
		{
			switch (c)
			{
			case '\"': escaped += "\\\""; break;
			case '\\': escaped += "\\\\"; break;
			case '\b': escaped += "\\b"; break;
			case '\f': escaped += "\\f"; break;
			case '\n': escaped += "\\n"; break;
			case '\r': escaped += "\\r"; break;
			case '\t': escaped += "\\t"; break;
			default:
				if (c < 0x20)
				{
					escaped += "\\u00";
					escaped += HEX_DIGITS[(c >> 4) & 0x0f];
					escaped += HEX_DIGITS[c & 0x0f];
				}
				else
				{
					escaped += static_cast<char>(c);
				}
				break;
			}
		}

		return escaped;
	};

	auto quoted = [&](const std::string& s) { return "\"" + escapeJsonString(s) + "\""; };
	auto formatDouble = [](double value) -> std::string {
		std::ostringstream out;
		out << std::setprecision(15) << std::defaultfloat << value;
		auto str = out.str();
		if (str.find('.') == std::string::npos && str.find('e') == std::string::npos && str.find('E') == std::string::npos)
			str += ".0";
		return str;
	};
	auto kvStr = [&](const std::string& key, const std::string& value)
		{ return quoted(key) + ":" + quoted(value); };
	auto kvUlong = [&](const std::string& key, unsigned long value)
		{ return quoted(key) + ":" + std::to_string(value); };
	auto kvInt = [&](const std::string& key, std::int32_t value)
		{ return quoted(key) + ":" + std::to_string(value); };
	auto kvDouble = [&](const std::string& key, double value)
		{ return quoted(key) + ":" + formatDouble(value); };
	auto kvBool = [&](const std::string& key, bool value)
		{ return quoted(key) + ":" + (value ? "true" : "false"); };
	auto kvIntArray = [&](const std::string& key, const std::vector<int>& values)
		{
			std::string out = quoted(key) + ":[";
			for (size_t i = 0; i < values.size(); ++i)
			{
				if (i > 0) out += ",";
				out += std::to_string(values[i]);
			}
			out += "]";
			return out;
		};

	auto writeMidiChannelRoutes = [&](const std::array<midi::MidiChannelRoute, 16>& routes)
		{
			ss << ",\"midiChannelRoutes\":[";
			for (auto channel = 0u; channel < 16u; ++channel)
			{
				if (channel) ss << ",";
				const auto& route = routes[channel];
				const bool hasRawIds = std::any_of(route.PluginIds.begin(), route.PluginIds.end(), [](const auto& id) { return id.empty() || !NativeMidiSidecar::ValidatePluginIdentity(id); });
				ss << "{\"plugins\":[";
				for (std::size_t index = 0; index < (hasRawIds ? 0u : route.PluginIds.size()); ++index)
				{
					if (index) ss << ",";
					const auto& id = route.PluginIds[index];
					ss << quoted(id);
				}
				ss << "]";
				if (hasRawIds)
				{
					// Malformed inactive routes use a complete canonical byte array.
					ss << ",\"rawPluginIdsBase64\":[";
					for (std::size_t index = 0; index < route.PluginIds.size(); ++index)
					{
						if (index) ss << ",";
						const auto& id = route.PluginIds[index];
						const std::vector<std::uint8_t> bytes(id.begin(), id.end());
						ss << quoted("b64:" + utils::Base64Encode(bytes));
					}
					ss << "]";
				}
				ss << "}";
			}
			ss << "]";
		};

	auto quantStr = [](utils::Timer::QuantisationType quant) -> std::string {
		switch (quant)
		{
		case utils::Timer::QUANTISE_MULTIPLE:
			return "multiple";
		case utils::Timer::QUANTISE_POWER:
			return "power";
		case utils::Timer::QUANTISE_OFF:
		default:
			return "off";
		}
	};

	auto midiGlobalQuantStr = [](JamFile::GlobalMidiQuantState state) -> std::string {
		switch (state)
		{
		case JamFile::GlobalMidiQuantState::Off:
			return "off";
		case JamFile::GlobalMidiQuantState::All:
			return "all";
		case JamFile::GlobalMidiQuantState::Mixed:
		default:
			return "mixed";
		}
	};

	auto mixToJson = [&](const JamFile::LoopMix& mix) -> std::string {
		std::string chans;
		const auto mixType = (mix.Mix == LoopMix::MIX_WIRE) ? "wire" : "pan";

		if (mix.Mix == LoopMix::MIX_WIRE)
		{
			if (auto values = std::get_if<std::vector<unsigned long>>(&mix.Params))
			{
				for (size_t i = 0; i < values->size(); ++i)
				{
					if (i > 0) chans += ",";
					chans += std::to_string((*values)[i]);
				}
			}
		}
		else
		{
			if (auto values = std::get_if<std::vector<double>>(&mix.Params))
			{
				for (size_t i = 0; i < values->size(); ++i)
				{
					if (i > 0) chans += ",";
					chans += formatDouble((*values)[i]);
				}
			}
		}

		return "{" + kvStr("type", mixType) + "," + quoted("chans") + ":[" + chans + "]}";
	};

	auto ninjamToJson = [&](const JamFile::NinjamConfig& ninjam) -> std::string {
		auto out = std::string("{") + kvStr("host", ninjam.Host)
			+ "," + kvStr("user", ninjam.User)
			+ "," + kvStr("pass", ninjam.Pass)
			+ "," + kvStr("workdir", ninjam.WorkDir);
		if (ninjam.Bpm.has_value())
			out += "," + kvDouble("bpm", ninjam.Bpm.value());
		if (ninjam.Bpi.has_value())
			out += "," + kvUlong("bpi", ninjam.Bpi.value());
		out += "}";
		return out;
	};

	auto vstEntryToJson = [&](const JamFile::VstEntry& entry) -> std::string {
		std::string out = "{" + kvStr("path", entry.Path)
			+ "," + kvStr("id", entry.Id)
			+ "," + kvBool("bypass", entry.Bypass)
			+ "," + kvStr("state", entry.State);
		if (!NativeMidiSidecar::ValidatePluginIdentity(entry.Id))
		{
			// A raw inactive identity may contain invalid UTF-8 or NUL. Encode
			// its original bytes explicitly; the JAM remains valid JSON.
			const std::vector<std::uint8_t> bytes(entry.Id.begin(), entry.Id.end());
			out = "{" + kvStr("path", entry.Path) + "," + kvStr("id", "")
				+ "," + kvStr("rawIdBase64", utils::Base64Encode(bytes))
				+ "," + kvBool("bypass", entry.Bypass) + "," + kvStr("state", entry.State);
		}
		if (!entry.ProgramClass.empty()) out += "," + kvStr("programClass", entry.ProgramClass);
		if (!entry.Frozen.empty()) out += "," + kvStr("frozenRack", entry.Frozen);
		if (!entry.GroupId.empty()) out += "," + kvStr("groupId", entry.GroupId);
		out += "," + kvBool("audioEnabled", entry.AudioEnabled) + "," + kvBool("midiEnabled", entry.MidiEnabled) + "}";
		return out;
	};

	auto vstChainToJson = [&](const std::vector<JamFile::VstEntry>& chain) -> std::string {
		std::string out = "[";
		for (size_t i = 0; i < chain.size(); ++i)
		{
			if (i > 0) out += ",";
			out += vstEntryToJson(chain[i]);
		}
		out += "]";
		return out;
	};
	auto rackGroupToJson = [&](const JamFile::VstRackGroup& group) {
		return "{" + kvUlong("channel", group.Channel) + "," + quoted("vst") + ":" + vstChainToJson(group.Entries) + "}";
	};
	auto liveRacksToJson = [&](const std::vector<JamFile::VstRackGroup>& groups) {
		std::string out = "[";
		for (const auto& group : groups)
		{
			if (out.size() > 1u) out += ",";
			out += rackGroupToJson(group);
		}
		return out + "]";
	};
	auto midiStreamsToJson = [&](const std::vector<JamFile::MidiStream>& streams) -> std::string {
		std::string out = "[";
		for (size_t i = 0; i < streams.size(); ++i)
		{
			const auto& stream = streams[i];
			if (i > 0) out += ",";
			out += "{" + kvStr("id", stream.Id) + ","
				+ (stream.SidecarPath.empty() ? kvBool("empty", true) : kvStr("sidecar", stream.SidecarPath))
				+ "," + kvUlong("channel", stream.Channel) + ","
				+ kvStr("device", stream.Device) + "," + kvUlong("logicalLength", stream.LogicalLength) + ","
				+ kvStr("automationGlobalSampleOrigin", std::to_string(stream.AutomationGlobalSampleOrigin));
			if (stream.Arp)
			{
				const auto& arp = *stream.Arp;
				out += "," + quoted("arp") + ":{" + kvInt("version", 1) + "," + kvBool("enabled", arp.Enabled)
					+ "," + kvBool("retrigger", arp.Retrigger) + "," + kvInt("startStep", arp.StartStep)
					+ "," + kvInt("firstCellDelay", arp.FirstCellDelay)
					+ "," + kvInt("gate", arp.Gate) + "," + quoted("steps") + ":[";
				for (unsigned column = 0; column < arp.Count; ++column)
				{
					const auto& step = arp.Steps[column];
					if (column) out += ",";
					out += "{" + kvInt("mask", step.Mask);
					if (step.RankOffset) out += "," + kvInt("rankOffset", step.RankOffset);
					out += "," + quoted("velocities") + ":[";
					for (unsigned rank = 0; rank < step.Velocity.size(); ++rank)
					{
						if (rank) out += ",";
						out += std::to_string(step.Velocity[rank]);
					}
					if (step.HasOverrides())
					{
						out += "]," + quoted("gates") + ":[";
						for (unsigned rank = 0; rank < step.Gate.size(); ++rank)
						{
							if (rank) out += ",";
							out += std::to_string(step.Gate[rank]);
						}
					}
					out += "]}";
				}
				out += "]}";
			}
			if (stream.MidiQuantEnabled) out += "," + kvBool("midiQuantEnabled", *stream.MidiQuantEnabled);
			if (stream.MidiQuantFraction) out += "," + kvInt("midiQuantFraction", *stream.MidiQuantFraction);
			if (stream.PhaseOffsetSamps) out += "," + kvInt("phaseOffsetSamps", *stream.PhaseOffsetSamps);
			if (stream.Rack)
			{
				out += "," + quoted("rack") + ":{" + kvStr("ingressPluginId", stream.Rack->IngressPluginId)
					+ "," + quoted("vst") + ":" + vstChainToJson(stream.Rack->Entries) + "}";
			}
			out += "}";
		}
		return out + "]";
	};
	auto audioRoutesToJson = [&](const std::vector<std::vector<unsigned long>>& routes) -> std::string {
		std::string out = "[";
		for (size_t i = 0; i < routes.size(); ++i)
		{
			if (i > 0) out += ",";
			out += "{\"input\":" + std::to_string(i) + ",\"outputs\":[";
			for (size_t j = 0; j < routes[i].size(); ++j)
			{
				if (j > 0) out += ",";
				out += std::to_string(routes[i][j]);
			}
			out += "]}";
		}
		return out + "]";
	};
	auto stereoLinksToJson = [&](const audio::StereoLinks& links) -> std::string {
		std::ostringstream out;
		out << "[";
		for (std::size_t i = 0u; i < links.size(); ++i)
		{
			if (i) out << ",";
			out << "{" << kvUlong("left", links[i].Left) << "," << kvDouble("balance", links[i].Balance) << "}";
		}
		out << "]";
		return out.str();
	};
	auto unsignedArrayToJson = [&](const std::vector<unsigned int>& values) -> std::string {
		std::ostringstream out;
		out << "[";
		for (std::size_t i = 0u; i < values.size(); ++i)
		{
			if (i) out << ",";
			out << values[i];
		}
		out << "]";
		return out.str();
	};

	if (!std::isfinite(jam.MasterOutputGain) || jam.MasterOutputGain < 0.f || jam.MasterOutputGain > 1.f)
		return fail("Invalid master output gain");
	if (jam.TransportInitialised && (jam.MasterLengthSamps == 0u || jam.MasterLengthSamps > MaxLoopLengthSamps))
	{
		std::cout << "JamFile: refusing to write invalid local master length" << std::endl;
		return fail("Invalid local master length");
	}
	for (const auto& station : jam.Stations)
	{
		if (station.LoopTakes.size() > MaxTakesPerStation)
			return fail("Too many takes in a station");
		for (const auto& take : station.LoopTakes)
		{
			if (!jam.TransportInitialised && (!take.Loops.empty() || !take.MidiStreams.empty()))
				return fail("Loop content requires an initialised transport");
			if (take.Loops.size() > MaxLoopsPerTake || take.MidiStreams.size() > MaxMidiStreamsPerTake)
				return fail("Too many loops or MIDI streams in a take");
			for (const auto& loop : take.Loops)
				if (loop.Length == 0u || loop.Length > MaxLoopLengthSamps || loop.BodyPlayIndex >= loop.Length || !IsSafeSidecarPath(loop.Name))
					return fail("Invalid audio loop length, position, or sidecar path");
			for (const auto& stream : take.MidiStreams)
			{
				if (stream.LogicalLength == 0u || stream.Channel > 15u
					|| (!stream.SidecarPath.empty() && !IsSafeSidecarPath(stream.SidecarPath)))
					return fail("Invalid MIDI stream length, channel, or sidecar path");
				if (stream.Arp && !stream.Arp->Valid()) return fail("Invalid MIDI arpeggio");
				if (stream.Rack && !stream.Rack->Valid()) return fail("Invalid MIDI stream rack");
			}
		}
	}
	for (const auto& history : jam.TriggerHistories)
	{
		if (history.TriggerId.empty() || history.Takes.size() > MaxTriggerHistoryPerTrigger ||
			std::count_if(jam.TriggerHistories.begin(), jam.TriggerHistories.end(), [&history](const TriggerHistory& other)
				{ return other.TriggerId == history.TriggerId; }) != 1)
			return fail("Invalid trigger history");
		for (const auto& entry : history.Takes)
			if (entry.SourceType > 2u || entry.TargetTakeId.empty())
				return fail("Invalid trigger take history");
	}
	const auto transportOffsetLoopFrac = std::isfinite(jam.TransportOffsetLoopFrac) ?
		std::clamp(jam.TransportOffsetLoopFrac, -1.0, 1.0) : 0.0;

	ss << "{";
	const auto& fx = jam.Fx;
	const bool performance = fx.MonitorSend != 0.f || fx.FollowDepth || !jam.Master.Slots.empty() || fx.HasAutomation || !fx.Slots.empty() || fx.Trim != Performance::InitialTrim ||
		!fx.Controls.empty() || std::any_of(jam.Stations.begin(), jam.Stations.end(), [](const auto& owner) {
			if (owner.FxSend != 0) return true;
			for (const auto& take : owner.LoopTakes)
			{
				if (take.FxSend != 0) return true;
				for (const auto& loop : take.Loops) if (loop.FxSend != 0) return true;
			}
			return false;
		});
	ss << kvStr("formatVersion", performance ? "1.2.0" : jam.FormatMajor == 1u ? "1.0.1" : "0.3.0") << ",";
	if (performance)
	{
		ss << quoted("performanceFx") << ":{" << kvUlong("version",2) << "," << kvStr("targeting", fx.FollowDepth ? "followDepth" : "wholeStation")
			<< (fx.MonitorSend ? "," + kvDouble("monitorSendA", fx.MonitorSend) : "")
			<< "," << quoted("returnA") << ":{" << kvBool("muted", !fx.Enabled) << "," << kvDouble("trim",fx.Trim)
			<< "," << kvStr("wetSlotId",fx.WetId) << "," << quoted("slots") << ":" << vstChainToJson(fx.Slots)
			<< "}," << quoted("master") << ":{" << kvBool("enabled", jam.Master.Enabled)
			<< "," << quoted("slots") << ":" << vstChainToJson(jam.Master.Slots)
			<< "}";
		if (!fx.Controls.empty()) ss << "," << quoted("bindings") << ":[";
		bool first = true;
		for (const auto& [id, job] : fx.Controls)
		{
			static constexpr const char* tags[] = {"off","selectionSend","returnTrim","parameter","fixedSend","stationGroup"};
			const auto kind = static_cast<unsigned>(job.Type);
			if (!first) ss << ",";
			first = false;
			ss << "{" << kvStr("id", id) << "," << kvStr("kind", tags[kind]);
			if (job.MonitorFallback) ss << "," << kvBool("monitorFallback", true);
			if (job.Type == KnobJob::Kind::StationGroup)
			{
				ss << "," << quoted("stationIds") << ":[";
				for (size_t i = 0; i < job.StationIds.size(); ++i)
					ss << (i ? "," : "") << quoted(job.StationIds[i]);
				ss << "]";
			}
			if (job.Type == KnobJob::Kind::Parameter || job.Type == KnobJob::Kind::FixedSend)
				ss << "," << kvStr("scope",job.Scope) << "," << kvStr("stationId",job.StationId)
					<< "," << kvStr("takeId",job.TakeId) << "," << kvStr("loopId",job.LoopId);
			if (job.Type == KnobJob::Kind::Parameter)
				ss << "," << kvStr("pluginId",job.PluginId) << "," << kvStr("name",job.Name)
					<< "," << kvStr("class",job.Class) << "," << kvUlong("parameterId",job.Index);
			if (job.Low != 0.f || job.High != 1.f)
				ss << "," << kvDouble("min",job.Low) << "," << kvDouble("max",job.High);
			ss << "}";
		}
		if (!fx.Controls.empty()) ss << "]";
		ss << "},";
	}
	ss << kvStr("name", jam.Name) << ",";
	ss << kvDouble("masterOutputGain", jam.MasterOutputGain) << ",";
	ss << quoted("transport") << ":{";
	ss << kvBool("initialized", jam.TransportInitialised) << ",";
	if (jam.TransportInitialised)
	{
		ss << kvUlong("masterLengthSamps", jam.MasterLengthSamps) << ",";
		ss << kvUlong("quantiseSamps", jam.QuantiseSamps) << ",";
		ss << kvStr("quantisation", quantStr(jam.Quantisation)) << ",";
	}
	ss << kvStr("globalMidiQuantState", midiGlobalQuantStr(jam.GlobalMidiQuantStateValue)) << ",";
    ss << kvStr("masterAudioLoopId", jam.MasterAudioLoopId) << ",";
    if(jam.ChosenMaster)
    {
        ss << quoted("chosenMaster") << ":{" << kvStr("stationId",jam.ChosenMaster->StationId) << ","
            << kvStr("takeId",jam.ChosenMaster->TakeId);
        if(jam.ChosenMaster->AudioLoopId) ss << "," << kvStr("audioLoopId",*jam.ChosenMaster->AudioLoopId);
        ss << "},";
    }
	ss << kvInt("defaultMidiQuantFraction", static_cast<int>(jam.DefaultMidiQuantFraction)) << ",";
	ss << kvInt("globalPhaseOffsetSamps", jam.GlobalPhaseOffsetSamps) << ",";
	if (jam.TransportInitialised)
		ss << kvStr("absoluteSamplePos", std::to_string(jam.AbsoluteSamplePos)) << ",";
	ss << kvDouble("transportOffsetLoopFrac", transportOffsetLoopFrac)
		<< "," << kvDouble("playbackRate", jam.PlaybackRate)
		<< "," << kvDouble("masterRecordingPlaybackRate", jam.MasterRecordingPlaybackRate)
        << "," << kvUlong("masterBeatsPerInterval", jam.MasterBeatsPerInterval);
	ss << "},";
	ss << quoted("stations") << ":[";

	for (size_t stationIndex = 0; stationIndex < jam.Stations.size(); ++stationIndex)
	{
		const auto& station = jam.Stations[stationIndex];
		if (stationIndex > 0) ss << ",";
		ss << "{" << kvStr("id", station.Id) << "," << kvStr("name", station.Name) << ","
			<< (station.FxSend != 0 ? kvDouble("fxSendA", station.FxSend) + "," : "")
			<< kvUlong("stationtype", station.StationType) << ","
			<< kvDouble("masterLevel", station.MasterLevel) << ","
			<< quoted("busLevels") << ":[";
		for (size_t busIndex = 0; busIndex < station.BusLevels.size(); ++busIndex)
		{
			if (busIndex > 0) ss << ",";
			ss << formatDouble(station.BusLevels[busIndex]);
		}
		ss << "],";
		if (!station.TakeDisplayOrder.empty() && station.TakeDisplayOrder.size() <= MaxTakesPerStation)
		{
			ss << quoted("takeDisplayOrder") << ":[";
			for (size_t i = 0; i < station.TakeDisplayOrder.size(); ++i)
			{
				if (i) ss << ",";
				ss << quoted(station.TakeDisplayOrder[i]);
			}
			ss << "],";
		}
		if (!station.StereoLinks.empty())
			ss << quoted("stereoLinks") << ":" << stereoLinksToJson(station.StereoLinks) << ",";
		if (!station.DisabledAutoLinks.empty())
			ss << quoted("disabledAutoLinks") << ":" << unsignedArrayToJson(station.DisabledAutoLinks) << ",";
		ss
			<< kvInt("stationphaseoffsetsamps", station.StationPhaseOffsetSamps) << ","
			<< kvBool("muted", station.Muted) << ","
			<< quoted("takes") << ":[";

		for (size_t takeIndex = 0; takeIndex < station.LoopTakes.size(); ++takeIndex)
		{
			const auto& take = station.LoopTakes[takeIndex];
			if (takeIndex > 0) ss << ",";
			ss << "{" << kvStr("id", take.Id) << "," << kvStr("name", take.Name) << ","
				<< (take.FxSend != 0 ? kvDouble("fxSendA", take.FxSend) + "," : "")
				<< kvBool("muted", take.Muted) << ","
				<< kvBool("replacementMuted", take.ReplacementMuted) << ","
				<< kvStr("replacementSourceTakeId", take.ReplacementSourceTakeId) << ","
				<< kvDouble("masterLevel", take.MasterLevel) << ","
				<< quoted("busLevels") << ":[";
			for (size_t busIndex = 0; busIndex < take.BusLevels.size(); ++busIndex)
			{
				if (busIndex > 0) ss << ",";
				ss << formatDouble(take.BusLevels[busIndex]);
			}
			ss << "],";
			if (!take.StereoLinks.empty())
				ss << quoted("stereoLinks") << ":" << stereoLinksToJson(take.StereoLinks) << ",";
			ss
				<< kvBool("midiquantenabled", take.MidiQuantEnabled) << ","
				<< kvInt("midiquantfraction", static_cast<std::int32_t>(take.MidiQuantFraction)) << ","
				<< kvInt("takephaseoffsetsamps", take.TakePhaseOffsetSamps) << ","
				<< quoted("loops") << ":[";

			for (size_t loopIndex = 0; loopIndex < take.Loops.size(); ++loopIndex)
			{
				const auto& loop = take.Loops[loopIndex];
				if (loopIndex > 0) ss << ",";
				ss << "{"
					<< kvStr("name", loop.Name) << ","
					<< kvStr("sidecar", loop.Name) << ","
					<< kvStr("id", loop.Id) << ","
					<< (loop.FxSend != 0 ? kvDouble("fxSendA", loop.FxSend) + "," : "")
					<< kvUlong("channel", loop.Channel) << ","
					<< kvUlong("length", loop.Length) << ","
					<< kvUlong("bodyPlayIndex", loop.BodyPlayIndex) << ","
					<< kvInt("playbackOffsetSamps", loop.PlaybackOffsetSamps) << ","
					<< kvDouble("level", loop.Level) << ","
					<< kvDouble("speed", loop.Speed) << ","
					<< kvUlong("mutegroups", loop.MuteGroups) << ","
					<< kvUlong("selectgroups", loop.SelectGroups) << ","
					<< kvBool("muted", loop.Muted) << ","
					<< kvBool("replacementAuditioned", loop.ReplacementAuditioned) << ","
					<< quoted("mix") << ":" << mixToJson(loop.Mix);
				if (!loop.VstChain.empty())
					ss << "," << quoted("vst") << ":" << vstChainToJson(loop.VstChain);
				if (!loop.CapturedMidiStreamId.empty() && !loop.VstChain.empty())
					ss << "," << kvStr("capturedMidiStream", loop.CapturedMidiStreamId);
				ss << "," << kvIntArray("allowedmidichannels", loop.AllowedMidiChannels);
				writeMidiChannelRoutes(loop.MidiChannelRoutes);
				ss << "}";
			}

			ss << "]";
			if (take.BaseIntervalSamps && take.BaseDivisions && *take.BaseIntervalSamps > 0u && *take.BaseDivisions > 0u
				&& *take.BaseIntervalSamps <= (std::numeric_limits<std::uint32_t>::max)()
				&& *take.BaseDivisions <= *take.BaseIntervalSamps)
				ss << "," << kvStr("midiBaseIntervalSamps", std::to_string(*take.BaseIntervalSamps))
					<< "," << kvUlong("midiBaseDivisions", *take.BaseDivisions);
			if (take.RecordingMasterLengthSamps > 0ul && take.RecordingMasterLengthSamps <= MaxLoopLengthSamps
				&& take.RecordingBeatsPerInterval > 0u && take.RecordingBeatsPerInterval <= take.RecordingMasterLengthSamps)
				ss << "," << kvUlong("recordingMasterLengthSamps", take.RecordingMasterLengthSamps)
					<< "," << kvUlong("recordingBeatsPerInterval", take.RecordingBeatsPerInterval);
			ss << "," << kvDouble("recordingPlaybackRate", take.RecordingPlaybackRate);
			if (take.MidiSourcePosition) ss << "," << kvStr("midiSourcePosition", std::to_string(*take.MidiSourcePosition));
			ss << "," << kvUlong("midiPlayIndex", take.MidiPlayIndex)
				<< "," << kvUlong("midiPlayLength", take.MidiPlayLength)
				<< "," << kvStr("midiQuantTransportStart", std::to_string(take.MidiQuantTransportStart))
				<< "," << quoted("midiStreams") << ":" << midiStreamsToJson(take.MidiStreams);
			if (take.HasAudioRoutes)
				ss << "," << quoted("audioRoutes") << ":" << audioRoutesToJson(take.AudioRoutes);
			if (!take.VstChain.empty())
				ss << "," << quoted("vst") << ":" << vstChainToJson(take.VstChain);
			if (!take.CapturedMidiStreamId.empty() && !take.VstChain.empty())
				ss << "," << kvStr("capturedMidiStream", take.CapturedMidiStreamId);
			ss << "," << kvIntArray("allowedmidichannels", take.AllowedMidiChannels);
			writeMidiChannelRoutes(take.MidiChannelRoutes);
			ss << "}";
		}

		ss << "]";
		ss << "," << kvIntArray("allowedmidichannels", station.AllowedMidiChannels);
		writeMidiChannelRoutes(station.MidiChannelRoutes);
		if (station.HasAudioRoutes)
			ss << "," << quoted("audioRoutes") << ":" << audioRoutesToJson(station.AudioRoutes);
		if (!station.VstChain.empty())
			ss << "," << quoted("vst") << ":" << vstChainToJson(station.VstChain);
		if (station.RackMode == VstRackMode::NewRackPerTake)
			ss << "," << kvStr("rackMode", "newRackPerTake");
		else if (station.RackMode == VstRackMode::NewRackPerLoop)
			ss << "," << kvStr("rackMode", "newRackPerLoop");
		if (station.RackTemplate && !station.RackTemplate->empty())
			ss << "," << quoted("rackTemplate") << ":" << vstChainToJson(*station.RackTemplate);
		if (station.ActiveRack)
			ss << "," << quoted("activeRack") << ":" << rackGroupToJson(*station.ActiveRack);
		else if (!station.AdoptLegacyRack)
			ss << "," << quoted("activeRack") << ":null";
		if (!station.SharedTemplateRoutes.empty())
		{
			ss << "," << quoted("sharedTemplateRoutes") << ":[";
			bool first = true;
			for (const auto& [streamId, groupId] : station.SharedTemplateRoutes)
			{
				if (!first) ss << ",";
				ss << "{" << kvStr("streamId", streamId) << "," << kvStr("groupId", groupId) << "}";
				first = false;
			}
			ss << "]";
		}
		if (!station.LiveTakeRacks.empty())
			ss << "," << quoted("liveTakeRacks") << ":" << liveRacksToJson(station.LiveTakeRacks);
		if (!station.LiveLoopRacks.empty())
			ss << "," << quoted("liveLoopRacks") << ":" << liveRacksToJson(station.LiveLoopRacks);
		ss << "}";
	}

	ss << "]," << quoted("triggerHistories") << ":[";
	for (size_t historyIndex = 0; historyIndex < jam.TriggerHistories.size(); ++historyIndex)
	{
		if (historyIndex > 0) ss << ",";
		const auto& history = jam.TriggerHistories[historyIndex];
		ss << "{" << kvStr("triggerId", history.TriggerId) << "," << quoted("takes") << ":[";
		for (size_t takeIndex = 0; takeIndex < history.Takes.size(); ++takeIndex)
		{
			if (takeIndex > 0) ss << ",";
			const auto& take = history.Takes[takeIndex];
			ss << "{" << kvUlong("sourceType", take.SourceType) << ","
				<< kvStr("sourceTakeId", take.SourceTakeId) << ","
				<< kvStr("targetTakeId", take.TargetTakeId) << "}";
		}
		ss << "]}";
	}
	std::stringstream groupStream;
	if (!PerformanceGroupPersistence::Write(jam, groupStream)) return fail("Invalid performance group snapshot");
	ss << "]," << quoted("performanceGroups") << ":" << groupStream.str() << "}";
	return true;
}

std::optional<JamFile::NinjamConfig> JamFile::NinjamConfig::FromJson(const Json::JsonPart& json)
{
	NinjamConfig config;
	config.Host = Json::Value<std::string>(json, "host");
	config.User = Json::Value<std::string>(json, "user");
	config.Pass = Json::Value<std::string>(json, "pass");
	config.WorkDir = Json::Value<std::string>(json, "workdir");
	config.Bpm = Reader::Number(Json::Field(json, "bpm"));
	if (const auto bpi = Json::Get<unsigned long>(json, "bpi")) config.Bpi = *bpi;
	if (config.Host.empty() && config.User.empty() && config.Pass.empty() && config.WorkDir.empty())
		return std::nullopt;
	return config;
}

std::optional<JamFile::VstEntry> JamFile::VstEntry::FromJson(const Json::JsonPart& json)
{
	const auto path = Json::Get<std::string>(json, "path");
	if (!path || path->empty()) return std::nullopt;
	VstEntry entry;
	entry.Path = *path;
	entry.ProgramClass = Json::Value<std::string>(json, "programClass");
	entry.Id = Json::Value<std::string>(json, "id");
	entry.GroupId = Json::Value<std::string>(json, "groupId");
	entry.Frozen = Json::Value<std::string>(json, "frozenRack");
	if (const auto raw = Json::Get<std::string>(json, "rawIdBase64"))
	{
		const auto bytes = utils::Base64Decode(*raw);
		if (bytes.empty() || utils::Base64Encode(bytes) != *raw) return std::nullopt;
		entry.Id.assign(bytes.begin(), bytes.end());
	}
	entry.Bypass = Json::Value<bool>(json, "bypass");
	entry.AudioEnabled = Json::Value<bool>(json, "audioEnabled", true);
	entry.MidiEnabled = Json::Value<bool>(json, "midiEnabled", true);
	entry.State = Json::Value<std::string>(json, "state");
	return entry;
}

std::string JamFile::VstEntry::EncodeState(const std::vector<std::uint8_t>& blob)
{
	return utils::Base64Encode(blob);
}

std::vector<std::uint8_t> JamFile::VstEntry::DecodeState() const
{
	return utils::Base64Decode(State);
}

std::optional<JamFile::LoopMix> JamFile::LoopMix::FromJson(const Json::JsonPart& json)
{
	const auto type = Json::Get<std::string>(json, "type");
	const auto channels = Json::Field(json, "chans");
	if (!type || !channels) return std::nullopt;

	LoopMix mix{};
	if (*type == "wire")
	{
		mix.Mix = MIX_WIRE;
		if (const auto values = Json::Array<unsigned long>(channels)) mix.Params = *values;
	}
	else if (*type == "pan")
	{
		mix.Mix = MIX_PAN;
		if (const auto values = Json::Array<double>(channels)) mix.Params = *values;
	}
	else
		return std::nullopt;
	return mix;
}

std::optional<JamFile::Loop> JamFile::Loop::FromJson(const Json::JsonPart& json)
{
	const auto name = Json::Get<std::string>(json, "name");
	const auto length = Json::Get<unsigned long>(json, "length");
	if (!length || *length == 0u || *length > MaxLoopLengthSamps || !name || !IsSafeSidecarPath(*name))
		return std::nullopt;

	Loop loop{};
	if (Json::Field(json, "fxSendA") && !Reader::Gain(json, "fxSendA", loop.FxSend)) return {};
	loop.Name = *name;
	loop.Length = *length;
	if (const auto field = Json::Field(json, "sidecar"))
	{
		const auto path = std::get_if<std::string>(field);
		if (!path || !IsSafeSidecarPath(*path)) return std::nullopt;
		loop.Name = *path;
	}
	loop.Index = Json::Value<unsigned long>(json, "index");
	loop.MasterLoopCount = Json::Value<unsigned long>(json, "masterloopcount");
	if (const auto field = Json::Field(json, "bodyPlayIndex"))
	{
		const auto index = std::get_if<unsigned long>(field);
		if (!index || *index >= loop.Length) return std::nullopt;
		loop.BodyPlayIndex = *index;
	}
	else if (loop.Index < loop.Length)
		loop.BodyPlayIndex = loop.Index;

	loop.Level = Json::Value<double>(json, "level", 1.0);
	loop.Speed = Json::Value<double>(json, "speed", 1.0);
	if (!std::isfinite(loop.Level) || !std::isfinite(loop.Speed) || loop.Speed <= 0.0)
		return std::nullopt;

	if (const auto field = Json::Field(json, "id"))
	{
		const auto id = std::get_if<std::string>(field);
		if (!id || id->size() > 1024u) return std::nullopt;
		loop.Id = *id;
	}
	if (const auto field = Json::Field(json, "channel"))
	{
		const auto channel = std::get_if<unsigned long>(field);
		if (!channel || *channel >= MaxLoopsPerTake) return std::nullopt;
		loop.Channel = static_cast<unsigned int>(*channel);
	}

	loop.MuteGroups = static_cast<unsigned int>(Json::Value<unsigned long>(json, "mutegroups"));
	loop.SelectGroups = static_cast<unsigned int>(Json::Value<unsigned long>(json, "selectgroups"));
	loop.Muted = Json::Value<bool>(json, "muted");
	loop.ReplacementAuditioned = Json::Value<bool>(json, "replacementAuditioned");
	loop.PlaybackOffsetSamps = Reader::Offset(json, "playbackOffsetSamps");
	if (const auto mix = Json::Get<Json::JsonPart>(json, "mix"))
		if (auto parsed = LoopMix::FromJson(*mix)) loop.Mix = std::move(*parsed);
	loop.VstChain = Reader::VstChain(json);
	loop.CapturedMidiStreamId = Json::Value<std::string>(json, "capturedMidiStream");
	if (auto channels = ParseAllowedMidiChannels(json)) loop.AllowedMidiChannels = std::move(*channels);
	if (!ParseMidiChannelRoutes(json, loop.MidiChannelRoutes)
		|| !ValidSavedRouting(loop.VstChain, loop.MidiChannelRoutes, true)) return std::nullopt;
	return loop;
}

std::optional<midi::ArpPattern> JamFile::Reader::ReadArp(const Json::JsonValue& field)
{
	const auto* object = std::get_if<Json::JsonPart>(&field);
	if (!object || Json::GetUnsigned(*object, "version") != 1u) return {};
	const auto enabled = Json::Get<bool>(*object, "enabled");
	const auto gate = Json::GetUnsigned(*object, "gate");
	const auto* steps = Json::Array<Json::JsonPart>(Json::Field(*object, "steps"));
	midi::ArpPattern pattern;
	if (!enabled || !gate || !steps || steps->size() > pattern.Steps.size()) return {};
	pattern.Enabled = *enabled;
	pattern.Gate = *gate;
	const auto retrigger = Json::Get<bool>(*object, "retrigger");
	const auto start = Json::GetUnsigned(*object, "startStep");
	const auto delay = Json::GetUnsigned(*object, "firstCellDelay");
	if ((!retrigger && Json::Field(*object, "retrigger")) || (!start && Json::Field(*object, "startStep"))
		|| (!delay && Json::Field(*object, "firstCellDelay"))) return {};
	pattern.Retrigger = retrigger && *retrigger;
	pattern.StartStep = start.value_or(0);
	pattern.FirstCellDelay = delay.value_or(0);
	for (const auto& column : *steps)
	{
		const auto mask = Json::GetUnsigned(column, "mask");
		const auto* velocities = Json::Array<unsigned long>(Json::Field(column, "velocities"));
		auto& step = pattern.Steps[pattern.Count++];
		if (!mask || *mask >= 2048 || !velocities || velocities->size() != step.Velocity.size()) return {};
		step.Mask = static_cast<std::uint16_t>(*mask);
		const auto rank = Json::GetUnsigned(column, "rankOffset");
		if (!rank && Json::Field(column, "rankOffset")) return {};
		const auto offset = rank.value_or(0);
		if (offset > 22) return {};
		step.RankOffset = static_cast<std::uint8_t>(offset);
		for (unsigned i = 0; i < velocities->size(); ++i)
		{
			if ((*velocities)[i] > 127) return {};
			step.Velocity[i] = static_cast<std::uint8_t>((*velocities)[i]);
		}
		if (const auto* gatesField = Json::Field(column, "gates"))
		{
			const auto* gates = Json::Array<unsigned long>(gatesField);
			if (!gates || gates->size() != step.Gate.size()) return {};
			for (unsigned i = 0; i < gates->size(); ++i)
			{
				if ((*gates)[i] > 100) return {};
				step.Gate[i] = static_cast<std::uint8_t>((*gates)[i]);
			}
		}
	}
	if (!pattern.Valid()) return {};
	return pattern;
}

bool JamFile::Reader::MidiStreams(const Json::JsonPart& json, std::vector<MidiStream>& streams)
{
	const auto field = Json::Field(json, "midiStreams");
	if (!field) return true;
	const auto objects = MaterialArray(field);
	if (!objects || objects->size() > MaxMidiStreamsPerTake) return false;
	for (const auto& object : *objects)
	{
		const auto sidecar = Json::Get<std::string>(object, "sidecar");
		const auto origin = Json::Get<std::string>(object, "automationGlobalSampleOrigin");
		const auto channel = Json::GetUnsigned(object, "channel");
		const auto length = Json::GetUnsigned(object, "logicalLength");
		const bool empty = Json::Value<bool>(object, "empty");
		if ((empty ? Json::Field(object, "sidecar") != nullptr : !sidecar || !IsSafeSidecarPath(*sidecar))
			|| !origin || !channel || !length
			|| *channel > 15u || *length == 0u || *length > MaxLoopLengthSamps)
		{
			std::cout << "JamFile: skipped invalid MIDI stream" << std::endl;
			continue;
		}
		const auto position = ParseStrictUint64(*origin);
		if (!position)
		{
			std::cout << "JamFile: skipped MIDI stream with invalid origin" << std::endl;
			continue;
		}

		MidiStream stream;
		stream.Id = Json::Value<std::string>(object, "id");
		if (sidecar) stream.SidecarPath = *sidecar;
		stream.Device = Json::Value<std::string>(object, "device");
		stream.Channel = *channel;
		stream.LogicalLength = *length;
		stream.AutomationGlobalSampleOrigin = *position;
		if (const auto* field = Json::Field(object, "arp"))
		{
			stream.Arp = ReadArp(*field);
			if (!stream.Arp) std::cerr << "JamFile: invalid or unsupported ARP on " << stream.Id << ", playing dry\n";
		}
		if (const auto enabled = Json::Get<bool>(object, "midiQuantEnabled")) stream.MidiQuantEnabled = *enabled;
		if (const auto fraction = Json::GetUnsigned(object, "midiQuantFraction"); fraction && *fraction < midi::MidiQuantisationFractionCount)
			stream.MidiQuantFraction = static_cast<int>(*fraction);
		if (Json::Field(object, "phaseOffsetSamps")) stream.PhaseOffsetSamps = Offset(object, "phaseOffsetSamps");

		if (const auto rackField = Json::Field(object, "rack"))
		{
			if (const auto rack = std::get_if<Json::JsonPart>(rackField))
			{
				if (auto entries = Rack(*rack, "vst"))
				{
					MidiStreamRack saved{std::move(*entries), Json::Value<std::string>(*rack, "ingressPluginId")};
					if (saved.Valid()) stream.Rack = std::move(saved);
				}
			}
			if (!stream.Rack) std::cerr << "JamFile: skipped invalid rack on MIDI stream " << stream.Id << std::endl;
		}
		streams.push_back(std::move(stream));
	}
	return true;
}

std::optional<JamFile::LoopTake> JamFile::LoopTake::FromJson(const Json::JsonPart& json)
{
	// A named empty take still owns routes, levels, quantisation and plugins.
	LoopTake take;
	if (Json::Field(json, "fxSendA") && !Reader::Gain(json, "fxSendA", take.FxSend)) return {};
	take.Name = Json::Value<std::string>(json, "name");
	if (take.Name.empty() || !Reader::MixerLevels(json, take.MasterLevel, take.BusLevels)
			|| !Reader::AudioRoutes(json, MaxLoopsPerTake, take)
			|| !Reader::StereoLinks(json, take.StereoLinks)) return std::nullopt;
	take.Id = Json::Value<std::string>(json, "id");
	take.Muted = Json::Value<bool>(json, "muted");
	take.ReplacementMuted = Json::Value<bool>(json, "replacementMuted");
	take.ReplacementSourceTakeId = Json::Value<std::string>(json, "replacementSourceTakeId");
	if (const auto loops = Reader::MaterialArray(Json::Field(json, "loops")))
	{
		if (loops->size() > MaxLoopsPerTake) return std::nullopt;
		for (const auto& object : *loops)
			if (auto loop = Loop::FromJson(object)) take.Loops.push_back(std::move(*loop));
			else if (!take.StereoLinks.empty()) return std::nullopt;
	}
	if (!take.StereoLinks.empty())
	{
		std::vector<double> levels;
		levels.reserve(take.Loops.size());
		for (const auto& loop : take.Loops) levels.push_back(loop.Level);
		std::vector<std::vector<unsigned long>> routes = take.AudioRoutes;
		if (!take.HasAudioRoutes)
		{
			routes.resize(levels.size());
			for (std::size_t i = 0u; i < routes.size(); ++i) routes[i].push_back(static_cast<unsigned long>(i));
		}
		if (!Reader::ValidStereoOwner(take.StereoLinks, levels, routes,
			static_cast<unsigned int>(MaxAudioRouteChannels))) return std::nullopt;
	}

	take.VstChain = Reader::VstChain(json);
	take.CapturedMidiStreamId = Json::Value<std::string>(json, "capturedMidiStream");
	if (auto channels = ParseAllowedMidiChannels(json)) take.AllowedMidiChannels = std::move(*channels);
	if (!ParseMidiChannelRoutes(json, take.MidiChannelRoutes)
		|| !ValidSavedRouting(take.VstChain, take.MidiChannelRoutes, true)) return std::nullopt;

	if (const auto field = Json::Field(json, "midiquantenabled"))
	{
		if (const auto flag = std::get_if<bool>(field)) take.MidiQuantEnabled = *flag;
		else take.MidiQuantEnabled = Reader::Number(field).value_or(0.0) != 0.0;
	}
	if (const auto fraction = Reader::LegacyInt(Json::Field(json, "midiquantfraction")))
		take.MidiQuantFraction = midi::MidiQuantisation::FractionIndex(midi::MidiQuantisation::ClampFractionIndex(*fraction));
	take.TakePhaseOffsetSamps = Reader::Offset(json, "takephaseoffsetsamps");
	take.MidiPlayIndex = Json::Value<unsigned long>(json, "midiPlayIndex");
	take.MidiPlayLength = Json::Value<unsigned long>(json, "midiPlayLength");
	if (const auto field = Json::Field(json, "midiQuantTransportStart"))
	{
		const auto text = std::get_if<std::string>(field);
		const auto position = text ? ParseStrictUint64(*text) : std::nullopt;
		if (!position) return std::nullopt;
		take.MidiQuantTransportStart = *position;
	}
	if (const auto field = Json::Field(json, "midiSourcePosition"))
	{
		const auto text = std::get_if<std::string>(field);
		if (!text) return std::nullopt;
		std::int64_t position = 0;
		const auto end = text->data() + text->size();
		const auto parsed = std::from_chars(text->data(), end, position);
		if (parsed.ec != std::errc{} || parsed.ptr != end) return std::nullopt;
		take.MidiSourcePosition = position;
	}
	if (!Reader::MidiStreams(json, take.MidiStreams)) return std::nullopt;

	const auto baseIntervalText = Json::Get<std::string>(json, "midiBaseIntervalSamps");
	const auto baseDivisions = Json::GetUnsigned(json, "midiBaseDivisions");
	const auto baseInterval = baseIntervalText ? ParseStrictUint64(*baseIntervalText) : std::nullopt;
	// Old manifests omit this pair and inherit the ordinary grain grid. Invalid
	// or partial geometry also falls back rather than fabricating boundaries.
	if (baseInterval && *baseInterval > 0u && baseDivisions && *baseDivisions > 0u
		&& *baseInterval <= (std::numeric_limits<std::uint32_t>::max)()
		&& *baseDivisions <= *baseInterval)
	{
		take.BaseIntervalSamps = *baseInterval;
		take.BaseDivisions = static_cast<std::uint32_t>(*baseDivisions);
	}

	take.RecordingPlaybackRate = Reader::PlaybackRate(json, "recordingPlaybackRate");
	const auto recordingLength = Json::GetUnsigned(json, "recordingMasterLengthSamps");
	const auto recordingBeats = Json::GetUnsigned(json, "recordingBeatsPerInterval");
	// Missing or invalid optional geometry retains the legacy source ruler.
	if (recordingLength && *recordingLength > 0u && *recordingLength <= MaxLoopLengthSamps
		&& recordingBeats && *recordingBeats > 0u && *recordingBeats <= *recordingLength)
	{
		take.RecordingMasterLengthSamps = *recordingLength;
		take.RecordingBeatsPerInterval = *recordingBeats;
	}
	return take;
}

std::optional<JamFile::Station> JamFile::Station::FromJson(const Json::JsonPart& json)
{
	Station station;
	station.Name = Json::Value<std::string>(json, "name");
	if (station.Name.empty() || !Reader::MixerLevels(json, station.MasterLevel, station.BusLevels)
		|| !Reader::AudioRoutes(json, MaxAudioRouteChannels, station)
		|| !Reader::StereoLinks(json, station.StereoLinks)
		|| !Reader::DisabledAutoLinks(json, station.DisabledAutoLinks)) return std::nullopt;
	station.Id = Json::Value<std::string>(json, "id");
	if (Json::Field(json, "fxSendA") && !Reader::Gain(json, "fxSendA", station.FxSend)) return {};
	if (const auto field = Json::Field(json, "muted"))
	{
		const auto muted = std::get_if<bool>(field);
		if (!muted) return std::nullopt;
		station.Muted = *muted;
	}
	station.StationType = static_cast<unsigned int>(Json::Value<unsigned long>(json, "stationtype"));
	if (const auto takes = Reader::MaterialArray(Json::Field(json, "takes")))
	{
		if (takes->size() > MaxTakesPerStation) return std::nullopt;
		for (const auto& object : *takes)
			if (auto take = LoopTake::FromJson(object)) station.LoopTakes.push_back(std::move(*take));
			else if (Json::Field(object, "stereoLinks")) return std::nullopt;
	}
	// A bad layout is recoverable metadata. Never reject or truncate material.
	if (const auto order = Json::Array<std::string>(Json::Field(json, "takeDisplayOrder"));
		order && order->size() <= MaxTakesPerStation && order->size() == station.LoopTakes.size())
	{
		std::set<std::string> ids;
		for (const auto& take : station.LoopTakes) if (!take.Id.empty()) ids.insert(take.Id);
		if (std::all_of(order->begin(), order->end(), [&](const auto& id) { return ids.erase(id) == 1u; }))
			station.TakeDisplayOrder = *order;
	}
	if (!Reader::ValidStationStereo(station)) return std::nullopt;
	station.StationPhaseOffsetSamps = Reader::Offset(json, "stationphaseoffsetsamps");
	station.AllowedMidiChannels = ParseAllowedMidiChannels(json).value_or(std::vector<int>{});
	station.VstChain = Reader::VstChain(json);
	if (!ParseMidiChannelRoutes(json, station.MidiChannelRoutes)) return std::nullopt;

	const auto rackMode = Json::Get<std::string>(json, "rackMode");
	if (rackMode && *rackMode == "newRackPerTake") station.RackMode = VstRackMode::NewRackPerTake;
	else if (rackMode && *rackMode == "newRackPerLoop") station.RackMode = VstRackMode::NewRackPerLoop;
	const auto parseRack = [](const Json::JsonPart& part, const char* key) -> std::optional<std::vector<VstEntry>>
	{
		auto entries = Reader::Rack(part, key);
		if (entries && !ValidSavedRouting(*entries, {}, true)) return std::nullopt;
		return entries;
	};
	station.RackTemplate = parseRack(json, "rackTemplate");
	const auto activeRack = Json::Field(json, "activeRack");
	// A saved null means the Station had no active rack. Only older JAMs
	// without this field can adopt a live group or arm from legacy settings.
	station.AdoptLegacyRack = activeRack == nullptr;
	if (const auto group = std::get_if<Json::JsonPart>(activeRack))
	{
		const auto channel = Json::GetUnsigned(*group, "channel");
		if (channel && *channel <= 16u)
			if (auto entries = parseRack(*group, "vst"))
				station.ActiveRack = VstRackGroup{*channel, std::move(*entries)};
	}

	if (const auto routes = Json::Array<Json::JsonPart>(Json::Field(json, "sharedTemplateRoutes")))
	{
		for (const auto& route : *routes)
		{
			const auto streamId = Json::Get<std::string>(route, "streamId");
			const auto groupId = Json::Get<std::string>(route, "groupId");
			if (!streamId || streamId->empty() || !NativeMidiSidecar::ValidatePluginIdentity(*streamId)
				|| !groupId || groupId->empty() || !NativeMidiSidecar::ValidatePluginIdentity(*groupId)) continue;
			station.SharedTemplateRoutes.try_emplace(*streamId, *groupId);
		}
	}
	const auto parseLiveRacks = [&](const char* key, std::vector<VstRackGroup>& groups)
	{
		const auto objects = Json::Array<Json::JsonPart>(Json::Field(json, key));
		if (!objects) return;
		std::uint16_t usedChannels = 0u;
		for (const auto& object : *objects)
		{
			const auto channel = Json::GetUnsigned(object, "channel");
			if (!channel || *channel < 1u || *channel > 16u) continue;
			const auto bit = static_cast<std::uint16_t>(1u << (*channel - 1u));
			if ((usedChannels & bit) != 0u) continue;
			if (auto entries = parseRack(object, "vst"))
			{
				groups.push_back({*channel, std::move(*entries)});
				usedChannels |= bit;
			}
		}
	};
	parseLiveRacks("liveTakeRacks", station.LiveTakeRacks);
	parseLiveRacks("liveLoopRacks", station.LiveLoopRacks);
	return station;
}
