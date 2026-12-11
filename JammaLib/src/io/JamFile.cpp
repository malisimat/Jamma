///////////////////////////////////////////////////////////
//
// Author 2019 Matt Jones
// Subject to the MIT license, see LICENSE file.
//
///////////////////////////////////////////////////////////

#include "JamFile.h"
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
#include <string>
#include <type_traits>
#include "../utils/MathUtils.h"
#include "../utils/StringUtils.h"

using namespace io;
using audio::BehaviourParams;

const std::string JamFile::DefaultJson = "{\"name\":\"default\",\"ninjam\":{\"host\":\"ninjam.com:2049\",\"user\":\"jamma_guest\",\"pass\":\"\",\"workdir\":\"\"},\"stations\":[{\"name\":\"Station1\",\"stationtype\":0,\"allowedmidichannels\":[1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16],\"takes\":[]}],\"quantisesamps\":1,\"quantisation\":\"off\"}";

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
	if (const auto live = json.KeyValues.find("midiChannelRoutes"); live != json.KeyValues.end())
	{
		if (live->second.index() != 5) return false;
		const auto& array = std::get<Json::JsonArray>(live->second);
		if (array.Array.index() != 5) return false;
		const auto& channels = std::get<std::vector<Json::JsonPart>>(array.Array);
		if (channels.size() != 16u) return false;
		std::size_t totalBytes = 0u;
		for (auto channel = 0u; channel < 16u; ++channel)
		{
			const auto ids = channels[channel].KeyValues.find("plugins");
			if (ids == channels[channel].KeyValues.end() || ids->second.index() != 5) return false;
			auto& route = routes[channel];
			const auto& values = std::get<Json::JsonArray>(ids->second);
			if (values.Array.index() == 4)
			{
				const auto& entries = std::get<std::vector<std::string>>(values.Array);
				if (entries.size() > MaxMidiRouteRecoveryIdsPerChannel) return false;
				for (const auto& id : entries)
				{
					if (id.size() > MaxMidiRouteRecoveryBytes - totalBytes) return false;
					totalBytes += id.size();
				}
				route.PluginIds = entries;
			}
			else if (!(values.Array.index() == 0 && std::get<std::vector<bool>>(values.Array).empty())) return false;
			if (const auto raw = channels[channel].KeyValues.find("rawPluginIdsBase64"); raw != channels[channel].KeyValues.end())
			{
				if (raw->second.index() != 5) return false;
				const auto& encoded = std::get<Json::JsonArray>(raw->second);
				if (encoded.Array.index() != 4) return false;
				const auto& entries = std::get<std::vector<std::string>>(encoded.Array);
				if (!route.PluginIds.empty() || entries.size() > MaxMidiRouteRecoveryIdsPerChannel) return false;
				route.PluginIds.resize(entries.size());
				for (std::size_t index = 0; index < entries.size(); ++index)
				{
					if (entries[index].compare(0u, 4u, "b64:") != 0) return false;
					if (entries[index].size() - 4u > 4u * ((MaxMidiRouteRecoveryBytes - totalBytes + 2u) / 3u)) return false;
					const auto encodedId = entries[index].substr(4u);
					const auto bytes = utils::Base64Decode(encodedId);
					if (bytes.size() > MaxMidiRouteRecoveryBytes - totalBytes || utils::Base64Encode(bytes) != encodedId) return false;
					totalBytes += bytes.size();
					route.PluginIds[index].assign(bytes.begin(), bytes.end());
				}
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

double JamFile::ParsePlaybackRate(const Json::JsonPart& json, const char* key)
{
    const auto field = json.KeyValues.find(key);
    if (field == json.KeyValues.end()) return 1.0;
    const auto value = ParseFiniteNumber(field->second);
    if (value && *value >= 0.5 && *value <= 2.0) return *value;
    std::cout << "JamFile: invalid " << key << "; using 1.0" << std::endl;
    return 1.0;
}

std::optional<double> JamFile::ParseFiniteNumber(const Json::JsonValue& value) noexcept
{
	// JSON integer and decimal spellings describe the same mixer level.
	double number = 0.0;
	switch (value.index())
	{
	case 1: number = static_cast<double>(std::get<long>(value)); break;
	case 2: number = static_cast<double>(std::get<unsigned long>(value)); break;
	case 3: number = std::get<double>(value); break;
	default: return std::nullopt;
	}
	return std::isfinite(number) ? std::optional<double>{number} : std::nullopt;
}

std::int32_t JamFile::ParseInt32Clamped(const Json::JsonValue& value, std::int32_t fallback) noexcept
{
	long long parsed = fallback;
	switch (value.index())
	{
	case 1:
		parsed = std::get<long>(value);
		break;
	case 2:
	{
		const auto unsignedValue = std::get<unsigned long>(value);
		parsed = unsignedValue > static_cast<unsigned long>((std::numeric_limits<std::int32_t>::max)()) ?
			static_cast<long long>((std::numeric_limits<std::int32_t>::max)()) :
			static_cast<long long>(unsignedValue);
		break;
	}
	case 3:
		{
			const auto doubleValue = std::get<double>(value);
			if (!std::isfinite(doubleValue))
				return fallback;

			const auto maxInt32Double = static_cast<double>((std::numeric_limits<std::int32_t>::max)());
			const auto minInt32Double = static_cast<double>((std::numeric_limits<std::int32_t>::min)());
			if (doubleValue >= maxInt32Double)
				return (std::numeric_limits<std::int32_t>::max)();
			if (doubleValue <= minInt32Double)
				return (std::numeric_limits<std::int32_t>::min)();

			parsed = static_cast<long long>(doubleValue);
			break;
		}
	default:
		break;
	}

	if (parsed > static_cast<long long>((std::numeric_limits<std::int32_t>::max)()))
		return (std::numeric_limits<std::int32_t>::max)();
	if (parsed < static_cast<long long>((std::numeric_limits<std::int32_t>::min)()))
		return (std::numeric_limits<std::int32_t>::min)();
	return static_cast<std::int32_t>(parsed);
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

std::optional<JamFile> JamFile::FromStream(std::stringstream ss)
{
	auto root = Json::FromStream(std::move(ss));

	if (!root.has_value())
	{
		std::cout << "JamFile: invalid JSON" << std::endl;
		return std::nullopt;
	}

	if (root.value().index() != 6)
	{
		std::cout << "JamFile: root is not an object" << std::endl;
		return std::nullopt;
	}

	auto jamParams = std::get<Json::JsonPart>(root.value());

	if (jamParams.KeyValues.find("name") == jamParams.KeyValues.end())
		return std::nullopt;

	if (jamParams.KeyValues["name"].index() != 4)
		return std::nullopt;

	JamFile jam{};
	jam.Version = VERSION_LEGACY;
	jam.FormatMajor = 0u;
	jam.FormatMinor = 0u;
	jam.FormatPatch = 0u;
	jam.TimerTicks = 0;
	jam.QuantiseSamps = 0;
	jam.GlobalMidiQuantStateValue = GlobalMidiQuantState::Off;
	jam.GlobalPhaseOffsetSamps = 0;
	jam.TransportOffsetLoopFrac = 0.0;
	jam.Quantisation = utils::Timer::QUANTISE_OFF;
	jam.Name = std::get<std::string>(jamParams.KeyValues["name"]);

	const auto versionIter = jamParams.KeyValues.find("formatVersion");
	const auto isCurrentSchema = versionIter != jamParams.KeyValues.end();
	if (isCurrentSchema)
	{
		if (versionIter->second.index() != 4)
		{
			std::cout << "JamFile: invalid formatVersion" << std::endl;
			return std::nullopt;
		}
		const auto versionText = std::get<std::string>(versionIter->second);
		const std::regex versionPattern("^([0-9]+)\\.([0-9]+)\\.([0-9]+)$");
		std::smatch match;
		if (!std::regex_match(versionText, match, versionPattern))
		{
			std::cout << "JamFile: malformed formatVersion '" << versionText << "'" << std::endl;
			return std::nullopt;
		}
		try
		{
			const auto parseComponent = [](const std::ssub_match& item) -> unsigned int
			{
				const auto parsed = std::stoull(item.str());
				if (parsed > (std::numeric_limits<unsigned int>::max)())
					throw std::out_of_range("format version component");
				return static_cast<unsigned int>(parsed);
			};
			jam.FormatMajor = parseComponent(match[1]);
			jam.FormatMinor = parseComponent(match[2]);
			jam.FormatPatch = parseComponent(match[3]);
		}
		catch (const std::exception&)
		{
			std::cout << "JamFile: invalid formatVersion '" << versionText << "'" << std::endl;
			return std::nullopt;
		}
		if (jam.FormatMajor > CurrentFormatMajor)
		{
			std::cout << "JamFile: formatVersion '" << versionText << "' has unsupported newer major" << std::endl;
			return std::nullopt;
		}
		jam.Version = VERSION_V;
		if (jam.FormatMajor != CurrentFormatMajor || jam.FormatMinor != CurrentFormatMinor || jam.FormatPatch != CurrentFormatPatch)
			std::cout << "JamFile: best-effort load for formatVersion '" << versionText << "'" << std::endl;
	}

	auto iter = jamParams.KeyValues.find("ninjam");
	if (!isCurrentSchema && iter != jamParams.KeyValues.end())
	{
		if (jamParams.KeyValues["ninjam"].index() == 6)
		{
			auto ninjamOpt = NinjamConfig::FromJson(std::get<Json::JsonPart>(jamParams.KeyValues["ninjam"]));
			if (ninjamOpt.has_value())
				jam.Ninjam = ninjamOpt.value();
		}
	}

	iter = jamParams.KeyValues.find("stations");
	if (iter != jamParams.KeyValues.end())
	{
		if (jamParams.KeyValues["stations"].index() == 5)
		{
			auto stationArr = std::get<Json::JsonArray>(jamParams.KeyValues["stations"]);
			if (stationArr.Array.index() == 5)
			{
				auto stations = std::get<std::vector<Json::JsonPart>>(stationArr.Array);

				if (stations.size() > MaxStations)
				{
					std::cout << "JamFile: station count exceeds limit" << std::endl;
					return std::nullopt;
				}
				for (auto stationJson : stations)
				{
					auto stationOpt = Station::FromJson(stationJson);
					if (stationOpt.has_value())
						jam.Stations.push_back(stationOpt.value());
					else
						std::cout << "JamFile: skipped invalid station" << std::endl;
				}
			}
		}
	}

	if (!PerformanceGroupPersistence::Read(jamParams, jam)) return std::nullopt;
	iter = jamParams.KeyValues.find("triggerHistories");
	if (iter != jamParams.KeyValues.end())
	{
		if (iter->second.index() != 5)
			return std::nullopt;
		const auto& histories = std::get<Json::JsonArray>(iter->second);
		const auto isEmptyArray = histories.Array.index() == 0u && std::get<std::vector<bool>>(histories.Array).empty();
		if (!isEmptyArray && histories.Array.index() != 5)
			return std::nullopt;
		if (histories.Array.index() == 5)
		{
			for (const auto& historyJson : std::get<std::vector<Json::JsonPart>>(histories.Array))
			{
				auto id = historyJson.KeyValues.find("triggerId");
				auto takes = historyJson.KeyValues.find("takes");
				if (id == historyJson.KeyValues.end() || id->second.index() != 4 || std::get<std::string>(id->second).empty() ||
					takes == historyJson.KeyValues.end() || takes->second.index() != 5)
					return std::nullopt;
				if (std::any_of(jam.TriggerHistories.begin(), jam.TriggerHistories.end(), [&](const TriggerHistory& existing)
					{ return existing.TriggerId == std::get<std::string>(id->second); }))
					return std::nullopt;
				const auto& takeArray = std::get<Json::JsonArray>(takes->second);
				const auto emptyTakes = takeArray.Array.index() == 0u && std::get<std::vector<bool>>(takeArray.Array).empty();
				if (!emptyTakes && takeArray.Array.index() != 5)
					return std::nullopt;
				TriggerHistory history;
				history.TriggerId = std::get<std::string>(id->second);
				if (takeArray.Array.index() == 5)
				{
					const auto& entries = std::get<std::vector<Json::JsonPart>>(takeArray.Array);
					if (entries.size() > MaxTriggerHistoryPerTrigger)
						return std::nullopt;
					for (const auto& entryJson : entries)
					{
						const auto sourceType = Json::GetUnsigned(entryJson, "sourceType");
						auto sourceId = entryJson.KeyValues.find("sourceTakeId");
						auto targetId = entryJson.KeyValues.find("targetTakeId");
						if (!sourceType.has_value() || *sourceType > 2u || sourceId == entryJson.KeyValues.end() || sourceId->second.index() != 4 ||
							targetId == entryJson.KeyValues.end() || targetId->second.index() != 4 || std::get<std::string>(targetId->second).empty())
							return std::nullopt;
						history.Takes.push_back({ static_cast<unsigned int>(*sourceType), std::get<std::string>(sourceId->second),
							std::get<std::string>(targetId->second) });
					}
				}
				jam.TriggerHistories.push_back(std::move(history));
			}
		}
	}

	if (!isCurrentSchema)
	{
		iter = jamParams.KeyValues.find("timerticks");
		if (iter != jamParams.KeyValues.end() && jamParams.KeyValues["timerticks"].index() == 2)
			jam.TimerTicks = std::get<unsigned long>(jamParams.KeyValues["timerticks"]);
		iter = jamParams.KeyValues.find("quantisesamps");
		if (iter != jamParams.KeyValues.end() && jamParams.KeyValues["quantisesamps"].index() == 2)
			jam.QuantiseSamps = std::get<unsigned long>(jamParams.KeyValues["quantisesamps"]);
	}
	// Current manifests carry all local transport data in one object. Legacy
	// top-level fields above are intentionally still accepted as 0.0.0 input.
	iter = jamParams.KeyValues.find("transport");
	if (iter != jamParams.KeyValues.end())
	{
		if (iter->second.index() != 6)
		{
			std::cout << "JamFile: invalid transport object" << std::endl;
			return std::nullopt;
		}
		const auto& transport = std::get<Json::JsonPart>(iter->second);
		bool transportInitialised = true;
		const auto initialisedIter = transport.KeyValues.find("initialized");
		if (initialisedIter != transport.KeyValues.end())
		{
			if (initialisedIter->second.index() != 0)
			{
				std::cout << "JamFile: invalid transport initialized flag" << std::endl;
				return std::nullopt;
			}
			transportInitialised = std::get<bool>(initialisedIter->second);
		}
		jam.TransportInitialised = transportInitialised;
		const auto readUnsigned = [](const Json::JsonPart& object, const char* key, unsigned long& out) -> bool
		{
			auto found = object.KeyValues.find(key);
			if (found == object.KeyValues.end() || found->second.index() != 2)
				return false;
			out = std::get<unsigned long>(found->second);
			return true;
		};
		unsigned long masterLength = 0u;
		unsigned long quantise = 0u;
		std::uint64_t absolute = 0u;
		const auto absoluteIter = transport.KeyValues.find("absoluteSamplePos");
		if (transportInitialised)
		{
			if (!readUnsigned(transport, "masterLengthSamps", masterLength) || !readUnsigned(transport, "quantiseSamps", quantise)
				|| absoluteIter == transport.KeyValues.end() || absoluteIter->second.index() != 4 || masterLength == 0u || masterLength > MaxLoopLengthSamps || quantise == 0u)
			{
				std::cout << "JamFile: invalid essential transport field" << std::endl;
				return std::nullopt;
			}
			const auto absoluteValue = ParseStrictUint64(std::get<std::string>(absoluteIter->second));
			if (!absoluteValue.has_value())
			{
				std::cout << "JamFile: invalid absoluteSamplePos" << std::endl;
				return std::nullopt;
			}
			absolute = *absoluteValue;
			jam.MasterLengthSamps = masterLength;
			jam.QuantiseSamps = static_cast<unsigned int>(quantise);
			jam.AbsoluteSamplePos = absolute;
			const auto quantisationIter = transport.KeyValues.find("quantisation");
			if (quantisationIter != transport.KeyValues.end() && quantisationIter->second.index() == 4)
			{
				const auto& text = std::get<std::string>(quantisationIter->second);
				jam.Quantisation = text == "multiple" ? utils::Timer::QUANTISE_MULTIPLE : text == "power" ? utils::Timer::QUANTISE_POWER : utils::Timer::QUANTISE_OFF;
			}
		}
		jam.PlaybackRate = ParsePlaybackRate(transport, "playbackRate");
		jam.MasterRecordingPlaybackRate = ParsePlaybackRate(transport, "masterRecordingPlaybackRate");
        if (const auto bpi = Json::GetUnsigned(transport, "masterBeatsPerInterval"); bpi && *bpi > 0u && *bpi <= 8192u)
            jam.MasterBeatsPerInterval = static_cast<unsigned int>(*bpi);
		const auto midiStateIter = transport.KeyValues.find("globalMidiQuantState");
		if (midiStateIter != transport.KeyValues.end() && midiStateIter->second.index() == 4)
		{
			const auto& text = std::get<std::string>(midiStateIter->second);
			jam.GlobalMidiQuantStateValue = text == "all" ? GlobalMidiQuantState::All : text == "mixed" ? GlobalMidiQuantState::Mixed : GlobalMidiQuantState::Off;
		}
		const auto masterId = transport.KeyValues.find("masterAudioLoopId");
		if (masterId != transport.KeyValues.end() && masterId->second.index() == 4 && std::get<std::string>(masterId->second).size() <= 1024u)
			jam.MasterAudioLoopId = std::get<std::string>(masterId->second);
        const auto chosen = transport.KeyValues.find("chosenMaster");
        if(chosen!=transport.KeyValues.end())
        {
            jam.ChosenMaster.emplace(); // Present but invalid stays distinct from legacy absence.
            if(chosen->second.index()==6)
            {
                const auto& fields=std::get<Json::JsonPart>(chosen->second).KeyValues;
                const auto identity=[&](const char* key)
                {
                    const auto value=fields.find(key);
                    return value!=fields.end() && value->second.index()==4 && std::get<std::string>(value->second).size()<=1024u
                        ? std::get<std::string>(value->second) : std::string{};
                };
                jam.ChosenMaster->StationId=identity("stationId");
                jam.ChosenMaster->TakeId=identity("takeId");
                if(fields.contains("audioLoopId")) jam.ChosenMaster->AudioLoopId=identity("audioLoopId");
            }
        }
        const auto fractionIter = transport.KeyValues.find("defaultMidiQuantFraction");
		if (fractionIter != transport.KeyValues.end() && fractionIter->second.index() == 2)
		{
			const auto value = std::get<unsigned long>(fractionIter->second);
			if (value < midi::MidiQuantisationFractionCount) jam.DefaultMidiQuantFraction = static_cast<midi::MidiQuantisationFraction>(value);
		}
		const auto globalOffsetIter = transport.KeyValues.find("globalPhaseOffsetSamps");
		if (globalOffsetIter != transport.KeyValues.end())
			jam.GlobalPhaseOffsetSamps = ParseInt32Clamped(globalOffsetIter->second, 0);
		const auto offsetIter = transport.KeyValues.find("transportOffsetLoopFrac");
		if (offsetIter != transport.KeyValues.end())
		{
			const auto value = offsetIter->second.index() == 3 ? std::get<double>(offsetIter->second) : 0.0;
			if (!std::isfinite(value) || value < -1.0 || value > 1.0)
			{
				std::cout << "JamFile: invalid transport offset" << std::endl;
				return std::nullopt;
			}
			jam.TransportOffsetLoopFrac = value;
		}
	}
	else if (isCurrentSchema)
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

	iter = jamParams.KeyValues.find("globalmidiquantstate");
	if (!isCurrentSchema && iter != jamParams.KeyValues.end())
	{
		const auto& value = jamParams.KeyValues["globalmidiquantstate"];
		auto parsed = static_cast<int>(GlobalMidiQuantState::Mixed);
		bool parsedValue = false;

		if (value.index() == 4)
		{
			auto state = std::get<std::string>(value);
			std::transform(state.begin(), state.end(), state.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			if (state == "off")
			{
				parsed = static_cast<int>(GlobalMidiQuantState::Off);
				parsedValue = true;
			}
			else if ((state == "mixed") || (state == "x"))
			{
				parsed = static_cast<int>(GlobalMidiQuantState::Mixed);
				parsedValue = true;
			}
			else if (state == "all")
			{
				parsed = static_cast<int>(GlobalMidiQuantState::All);
				parsedValue = true;
			}
		}
		else if (value.index() == 1)
		{
			parsed = static_cast<int>(std::get<long>(value));
			parsedValue = true;
		}
		else if (value.index() == 2)
		{
			parsed = static_cast<int>(std::get<unsigned long>(value));
			parsedValue = true;
		}
		else if (value.index() == 3)
		{
			parsed = static_cast<int>(std::get<double>(value));
			parsedValue = true;
		}

		if (parsedValue)
		{
			switch (parsed)
			{
			case static_cast<int>(GlobalMidiQuantState::Off):
				jam.GlobalMidiQuantStateValue = GlobalMidiQuantState::Off;
				break;
			case static_cast<int>(GlobalMidiQuantState::All):
				jam.GlobalMidiQuantStateValue = GlobalMidiQuantState::All;
				break;
			case static_cast<int>(GlobalMidiQuantState::Mixed):
			default:
				jam.GlobalMidiQuantStateValue = GlobalMidiQuantState::Mixed;
				break;
			}
		}
	}

	if (!isCurrentSchema)
	{
		iter = jamParams.KeyValues.find("globalphaseoffsetsamps");
		if (iter != jamParams.KeyValues.end())
			jam.GlobalPhaseOffsetSamps = ParseInt32Clamped(jamParams.KeyValues["globalphaseoffsetsamps"], 0);

		iter = jamParams.KeyValues.find("transportoffsetloopfrac");
		if (iter != jamParams.KeyValues.end())
		{
			const auto& value = jamParams.KeyValues["transportoffsetloopfrac"];
			auto parsed = 0.0;
			switch (value.index())
			{
			case 1:
				parsed = static_cast<double>(std::get<long>(value));
				break;
			case 2:
				parsed = static_cast<double>(std::get<unsigned long>(value));
				break;
			case 3:
				parsed = std::get<double>(value);
				break;
			default:
				break;
			}

			jam.TransportOffsetLoopFrac = std::isfinite(parsed) ?
				std::clamp(parsed, -1.0, 1.0) : 0.0;
		}
	}

	if (!isCurrentSchema)
	{
		std::string quantiseStr = "";
		iter = jamParams.KeyValues.find("quantisation");
		if (iter != jamParams.KeyValues.end() && jamParams.KeyValues["quantisation"].index() == 4)
			quantiseStr = std::get<std::string>(jamParams.KeyValues["quantisation"]);
		if (quantiseStr.compare("multiple") == 0)
			jam.Quantisation = utils::Timer::QUANTISE_MULTIPLE;
		else if (quantiseStr.compare("power") == 0)
			jam.Quantisation = utils::Timer::QUANTISE_POWER;
		else
			jam.Quantisation = utils::Timer::QUANTISE_OFF;
	}

	if (isCurrentSchema && jam.Stations.empty())
	{
		std::cout << "JamFile: no constructible stations" << std::endl;
		return std::nullopt;
	}
	if (!PerformanceGroupPersistence::ValidateIdentities(jam)) return std::nullopt;
	return jam;
}

bool JamFile::ToStream(JamFile jam, std::stringstream& ss, std::string* error)
{
	const auto fail = [error](const char* reason) {
		if (error) *error = reason;
		return false;
	};
	if (!PerformanceGroupPersistence::ValidateIdentities(jam)) return fail("Duplicate or invalid session identity");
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
		for (const auto& take : station.LoopTakes)
		{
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
			out += "{" + kvStr("id", stream.Id) + "," + kvStr("sidecar", stream.SidecarPath) + "," + kvUlong("channel", stream.Channel) + ","
				+ kvStr("device", stream.Device) + "," + kvUlong("logicalLength", stream.LogicalLength) + ","
				+ kvStr("automationGlobalSampleOrigin", std::to_string(stream.AutomationGlobalSampleOrigin));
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
				if (stream.LogicalLength == 0u || stream.Channel > 15u || !IsSafeSidecarPath(stream.SidecarPath))
					return fail("Invalid MIDI stream length, channel, or sidecar path");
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
	ss << kvStr("formatVersion", "0.3.0") << ",";
	ss << kvStr("name", jam.Name) << ",";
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
			<< kvUlong("stationtype", station.StationType) << ","
			<< kvDouble("masterLevel", station.MasterLevel) << ","
			<< quoted("busLevels") << ":[";
		for (size_t busIndex = 0; busIndex < station.BusLevels.size(); ++busIndex)
		{
			if (busIndex > 0) ss << ",";
			ss << formatDouble(station.BusLevels[busIndex]);
		}
		ss << "],"
			<< kvInt("stationphaseoffsetsamps", station.StationPhaseOffsetSamps) << ","
			<< kvBool("muted", station.Muted) << ","
			<< quoted("takes") << ":[";

		for (size_t takeIndex = 0; takeIndex < station.LoopTakes.size(); ++takeIndex)
		{
			const auto& take = station.LoopTakes[takeIndex];
			if (takeIndex > 0) ss << ",";
			ss << "{" << kvStr("id", take.Id) << "," << kvStr("name", take.Name) << ","
				<< kvDouble("masterLevel", take.MasterLevel) << ","
				<< quoted("busLevels") << ":[";
			for (size_t busIndex = 0; busIndex < take.BusLevels.size(); ++busIndex)
			{
				if (busIndex > 0) ss << ",";
				ss << formatDouble(take.BusLevels[busIndex]);
			}
			ss << "],"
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
					<< kvUlong("channel", loop.Channel) << ","
					<< kvUlong("length", loop.Length) << ","
					<< kvUlong("bodyPlayIndex", loop.BodyPlayIndex) << ","
					<< kvInt("playbackOffsetSamps", loop.PlaybackOffsetSamps) << ","
					<< kvDouble("level", loop.Level) << ","
					<< kvDouble("speed", loop.Speed) << ","
					<< kvUlong("mutegroups", loop.MuteGroups) << ","
					<< kvUlong("selectgroups", loop.SelectGroups) << ","
					<< kvBool("muted", loop.Muted) << ","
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

std::optional<JamFile::NinjamConfig> JamFile::NinjamConfig::FromJson(Json::JsonPart json)
{
	NinjamConfig config;

	auto iter = json.KeyValues.find("host");
	if ((iter != json.KeyValues.end()) && (json.KeyValues["host"].index() == 4))
		config.Host = std::get<std::string>(json.KeyValues["host"]);

	iter = json.KeyValues.find("user");
	if ((iter != json.KeyValues.end()) && (json.KeyValues["user"].index() == 4))
		config.User = std::get<std::string>(json.KeyValues["user"]);

	iter = json.KeyValues.find("pass");
	if ((iter != json.KeyValues.end()) && (json.KeyValues["pass"].index() == 4))
		config.Pass = std::get<std::string>(json.KeyValues["pass"]);

	iter = json.KeyValues.find("workdir");
	if ((iter != json.KeyValues.end()) && (json.KeyValues["workdir"].index() == 4))
		config.WorkDir = std::get<std::string>(json.KeyValues["workdir"]);

	iter = json.KeyValues.find("bpm");
	if (iter != json.KeyValues.end())
	{
		// JsonValue layout: bool=0, long=1, unsigned long=2, double=3, string=4
		const auto idx = json.KeyValues["bpm"].index();
		if (idx == 3)
			config.Bpm = std::get<double>(json.KeyValues["bpm"]);
		else if (idx == 2)
			config.Bpm = static_cast<double>(std::get<unsigned long>(json.KeyValues["bpm"]));
		else if (idx == 1)
			config.Bpm = static_cast<double>(std::get<long>(json.KeyValues["bpm"]));
	}

	iter = json.KeyValues.find("bpi");
	if ((iter != json.KeyValues.end()) && (json.KeyValues["bpi"].index() == 2))
		config.Bpi = std::get<unsigned long>(json.KeyValues["bpi"]);

	if (config.Host.empty() && config.User.empty() && config.Pass.empty() && config.WorkDir.empty())
		return std::nullopt;

	return config;
}

std::optional<JamFile::VstEntry> JamFile::VstEntry::FromJson(Json::JsonPart json)
{
	VstEntry entry;
	entry.Id = Json::GetString(json, "id").value_or("");
	entry.GroupId = Json::GetString(json, "groupId").value_or("");
	if (const auto raw = Json::GetString(json, "rawIdBase64"))
	{
		const auto bytes = utils::Base64Decode(*raw);
		if (bytes.empty() || utils::Base64Encode(bytes) != *raw) return std::nullopt;
		entry.Id.assign(bytes.begin(), bytes.end());
	}

	auto iter = json.KeyValues.find("path");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["path"].index() == 4)
			entry.Path = std::get<std::string>(json.KeyValues["path"]);
	}

	if (entry.Path.empty())
		return std::nullopt;

	iter = json.KeyValues.find("bypass");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["bypass"].index() == 0)
			entry.Bypass = std::get<bool>(json.KeyValues["bypass"]);
	}

	const auto readEnabled = [&](const char* key, bool& enabled) {
		const auto value = json.KeyValues.find(key);
		if (value != json.KeyValues.end())
			if (const auto flag = std::get_if<bool>(&value->second)) enabled = *flag;
	};
	readEnabled("audioEnabled", entry.AudioEnabled);
	readEnabled("midiEnabled", entry.MidiEnabled);

	iter = json.KeyValues.find("state");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["state"].index() == 4)
			entry.State = std::get<std::string>(json.KeyValues["state"]);
	}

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

std::optional<JamFile::LoopMix> JamFile::LoopMix::FromJson(Json::JsonPart json)
{
	std::string typeStr;
	std::vector<Loop> loops;

	auto iter = json.KeyValues.find("type");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["type"].index() == 4)
			typeStr = std::get<std::string>(json.KeyValues["type"]);
	}

	LoopMix mix;

	if (typeStr.compare("wire") == 0)
		mix.Mix = MIX_WIRE;
	else if (typeStr.compare("pan") == 0)
		mix.Mix = MIX_PAN;
	else
		return std::nullopt;

	switch (mix.Mix)
	{
	case MIX_WIRE:
		iter = json.KeyValues.find("chans");
		if (iter == json.KeyValues.end())
			return std::nullopt;

		if (json.KeyValues["chans"].index() == 5)
		{
			auto arr = std::get<Json::JsonArray>(json.KeyValues["chans"]);
			if (arr.Array.index() == 2)
				mix.Params = std::get<std::vector<unsigned long>>(arr.Array);
		}
		break;
	case MIX_PAN:
		iter = json.KeyValues.find("chans");
		if (iter == json.KeyValues.end())
			return std::nullopt;

		if (json.KeyValues["chans"].index() == 5)
		{
			auto arr = std::get<Json::JsonArray>(json.KeyValues["chans"]);
			if (arr.Array.index() == 3)
				mix.Params = std::get<std::vector<double>>(arr.Array);
		}
		break;
	}

	return mix;
}

std::optional<JamFile::Loop> JamFile::Loop::FromJson(Json::JsonPart json)
{
	std::string name;
	unsigned long length = 0;
	unsigned long index = 0;
	unsigned long bodyPlayIndex = 0;
	unsigned long masterLoopCount = 0;
	double level = 1.0;
	double speed = 1.0;
	unsigned int muteGroups = 0;
	unsigned int selectGroups = 0;
	bool isMuted = false;
	LoopMix mix;

	auto iter = json.KeyValues.find("name");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["name"].index() == 4)
			name = std::get<std::string>(json.KeyValues["name"]);
	}

	iter = json.KeyValues.find("length");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["length"].index() == 2)
			length = std::get<unsigned long>(json.KeyValues["length"]);
	}

	if ((0 == length) || length > MaxLoopLengthSamps || name.empty() || !IsSafeSidecarPath(name))
		return std::nullopt;

	iter = json.KeyValues.find("sidecar");
	if (iter != json.KeyValues.end())
	{
		if (iter->second.index() != 4)
			return std::nullopt;
		name = std::get<std::string>(iter->second);
		if (!IsSafeSidecarPath(name))
			return std::nullopt;
	}

	iter = json.KeyValues.find("index");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["index"].index() == 2)
			index = std::get<unsigned long>(json.KeyValues["index"]);
	}

	iter = json.KeyValues.find("masterloopcount");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["masterloopcount"].index() == 2)
			masterLoopCount = std::get<unsigned long>(json.KeyValues["masterloopcount"]);
	}

	iter = json.KeyValues.find("bodyPlayIndex");
	if (iter != json.KeyValues.end())
	{
		if (iter->second.index() != 2)
			return std::nullopt;
		bodyPlayIndex = std::get<unsigned long>(iter->second);
		if (bodyPlayIndex >= length)
			return std::nullopt;
	}
	else
		bodyPlayIndex = index < length ? index : 0u;

	iter = json.KeyValues.find("level");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["level"].index() == 3)
			level = std::get<double>(json.KeyValues["level"]);
	}
	if (!std::isfinite(level))
		return std::nullopt;

	iter = json.KeyValues.find("speed");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["speed"].index() == 3)
			speed = std::get<double>(json.KeyValues["speed"]);
	}
	if (!std::isfinite(speed) || speed <= 0.0)
		return std::nullopt;

	std::string id;
	unsigned int channel = 0u;
	iter = json.KeyValues.find("id");
	if (iter != json.KeyValues.end())
	{
		if (iter->second.index() != 4 || std::get<std::string>(iter->second).size() > 1024u)
			return std::nullopt;
		id = std::get<std::string>(iter->second);
	}
	iter = json.KeyValues.find("channel");
	if (iter != json.KeyValues.end())
	{
		if (iter->second.index() != 2 || std::get<unsigned long>(iter->second) >= MaxLoopsPerTake)
			return std::nullopt;
		channel = static_cast<unsigned int>(std::get<unsigned long>(iter->second));
	}

	iter = json.KeyValues.find("mutegroups");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["mutegroups"].index() == 2)
			muteGroups = std::get<unsigned long>(json.KeyValues["mutegroups"]);
	}

	iter = json.KeyValues.find("selectgroups");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["selectgroups"].index() == 2)
			selectGroups = std::get<unsigned long>(json.KeyValues["selectgroups"]);
	}

	iter = json.KeyValues.find("muted");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["muted"].index() == 0)
			isMuted = std::get<bool>(json.KeyValues["muted"]);
	}

	iter = json.KeyValues.find("mix");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["mix"].index() == 6)
		{
			auto mixOpt = LoopMix::FromJson(std::get<Json::JsonPart>(json.KeyValues["mix"]));
			if (mixOpt.has_value())
				mix = mixOpt.value();
		}
	}

	std::vector<VstEntry> vstChain;
	iter = json.KeyValues.find("vst");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["vst"].index() == 5)
		{
			auto arr = std::get<Json::JsonArray>(json.KeyValues["vst"]);
			if (arr.Array.index() == 5)
			{
				for (auto& entryJson : std::get<std::vector<Json::JsonPart>>(arr.Array))
				{
					auto entryOpt = VstEntry::FromJson(entryJson);
					if (entryOpt.has_value())
						vstChain.push_back(entryOpt.value());
				}
			}
		}
	}

	Loop loop;
	loop.Name = name;
	loop.Id = id;
	loop.Channel = channel;
	loop.Length = length;
	loop.Index = index;
	loop.MasterLoopCount = masterLoopCount;
	loop.BodyPlayIndex = bodyPlayIndex;
	const auto playbackOffset = json.KeyValues.find("playbackOffsetSamps");
	if (playbackOffset != json.KeyValues.end()) loop.PlaybackOffsetSamps = ParseInt32Clamped(playbackOffset->second, 0);
	loop.Level = level;
	loop.Speed = speed;
	loop.MuteGroups = muteGroups;
	loop.SelectGroups = selectGroups;
	loop.Muted = isMuted;
	loop.Mix = mix;
	loop.VstChain = vstChain;
	loop.CapturedMidiStreamId = Json::GetString(json, "capturedMidiStream").value_or("");
	if (auto channels = ParseAllowedMidiChannels(json)) loop.AllowedMidiChannels = std::move(*channels);
	if (!ParseMidiChannelRoutes(json, loop.MidiChannelRoutes)
		|| !JamFile::ValidSavedRouting(loop.VstChain, loop.MidiChannelRoutes, true)) return std::nullopt;
	return loop;
}

std::optional<JamFile::LoopTake> JamFile::LoopTake::FromJson(Json::JsonPart json)
{
	std::string name;
	std::vector<Loop> loops;
	std::vector<VstEntry> vstChain;
	bool midiQuantEnabled = false;
	int midiQuantFraction = static_cast<int>(midi::MidiQuantisationFraction::Quarter);
	std::int32_t takePhaseOffsetSamps = 0;
	double masterLevel = 1.0;
	std::vector<double> busLevels;

	auto iter = json.KeyValues.find("name");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["name"].index() == 4)
			name = std::get<std::string>(json.KeyValues["name"]);
	}

	iter = json.KeyValues.find("loops");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["loops"].index() == 5)
		{
			auto jsonArray = std::get<Json::JsonArray>(json.KeyValues["loops"]);
			
			if (jsonArray.Array.index() == 5)
			{
				auto loopArray = std::get<std::vector<Json::JsonPart>>(jsonArray.Array);
				if (loopArray.size() > MaxLoopsPerTake)
					return std::nullopt;
				for (auto loopJson : loopArray)
				{
					auto loop = Loop::FromJson(loopJson);
					if (loop.has_value())
						loops.push_back(loop.value());
				}
			}
		}
	}

	if (name.empty())
		return std::nullopt;
	if ((iter = json.KeyValues.find("masterLevel")) != json.KeyValues.end())
	{
		const auto level = ParseFiniteNumber(iter->second);
		if (!level) return std::nullopt;
		masterLevel = *level;
	}
	if ((iter = json.KeyValues.find("busLevels")) != json.KeyValues.end())
	{
		if (iter->second.index() != 5) return std::nullopt;
		const auto& values = std::get<Json::JsonArray>(iter->second);
		if (values.Array.index() == 3)
			for (const auto level : std::get<std::vector<double>>(values.Array))
			{
				if (!std::isfinite(level)) return std::nullopt;
				busLevels.push_back(level);
			}
		else if (values.Array.index() == 2)
			for (const auto level : std::get<std::vector<unsigned long>>(values.Array))
				busLevels.push_back(static_cast<double>(level));
		else if (values.Array.index() == 1)
			for (const auto level : std::get<std::vector<long>>(values.Array))
				busLevels.push_back(static_cast<double>(level));
		else if (!(values.Array.index() == 0 && std::get<std::vector<bool>>(values.Array).empty())) return std::nullopt;
	}

	iter = json.KeyValues.find("takephaseoffsetsamps");
	if (iter != json.KeyValues.end())
		takePhaseOffsetSamps = ParseInt32Clamped(json.KeyValues["takephaseoffsetsamps"], 0);

	iter = json.KeyValues.find("midiquantenabled");
	if (iter != json.KeyValues.end())
	{
		auto& value = json.KeyValues["midiquantenabled"];
		switch (value.index())
		{
		case 0:
			midiQuantEnabled = std::get<bool>(value);
			break;
		case 1:
			midiQuantEnabled = (0 != std::get<long>(value));
			break;
		case 2:
			midiQuantEnabled = (0ul != std::get<unsigned long>(value));
			break;
		case 3:
			midiQuantEnabled = (0.0 != std::get<double>(value));
			break;
		default:
			break;
		}
	}

	iter = json.KeyValues.find("midiquantfraction");
	if (iter != json.KeyValues.end())
	{
		auto& value = json.KeyValues["midiquantfraction"];
		if (value.index() == 1)
			midiQuantFraction = static_cast<int>(std::get<long>(value));
		else if (value.index() == 2)
			midiQuantFraction = static_cast<int>(std::get<unsigned long>(value));
		else if (value.index() == 3)
			midiQuantFraction = static_cast<int>(std::get<double>(value));

		midiQuantFraction = midi::MidiQuantisation::FractionIndex(
			midi::MidiQuantisation::ClampFractionIndex(midiQuantFraction));
	}

	iter = json.KeyValues.find("vst");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["vst"].index() == 5)
		{
			auto arr = std::get<Json::JsonArray>(json.KeyValues["vst"]);
			if (arr.Array.index() == 5)
			{
				for (auto& entryJson : std::get<std::vector<Json::JsonPart>>(arr.Array))
				{
					auto entryOpt = VstEntry::FromJson(entryJson);
					if (entryOpt.has_value())
						vstChain.push_back(entryOpt.value());
				}
			}
		}
	}

	std::vector<MidiStream> midiStreams;
	unsigned long midiPlayIndex = 0u;
	unsigned long midiPlayLength = 0u;
	std::uint64_t midiQuantTransportStart = 0u;
	if ((iter = json.KeyValues.find("midiPlayIndex")) != json.KeyValues.end() && iter->second.index() == 2)
		midiPlayIndex = std::get<unsigned long>(iter->second);
	if ((iter = json.KeyValues.find("midiPlayLength")) != json.KeyValues.end() && iter->second.index() == 2)
		midiPlayLength = std::get<unsigned long>(iter->second);
	if ((iter = json.KeyValues.find("midiQuantTransportStart")) != json.KeyValues.end())
	{
		if (iter->second.index() != 4)
			return std::nullopt;
		const auto parsed = ParseStrictUint64(std::get<std::string>(iter->second));
		if (!parsed.has_value()) return std::nullopt;
		midiQuantTransportStart = *parsed;
	}
	if ((iter = json.KeyValues.find("midiStreams")) != json.KeyValues.end())
	{
		if (iter->second.index() != 5)
			return std::nullopt;
		const auto& array = std::get<Json::JsonArray>(iter->second);
		// Json's legacy array representation has no element-type for an empty
		// array.  An empty current-schema stream list is valid for an audio take.
		const auto hasLegacyEmptyArray = array.Array.index() == 0u
			&& std::get<std::vector<bool>>(array.Array).empty();
		if (!hasLegacyEmptyArray && (array.Array.index() != 5 || std::get<std::vector<Json::JsonPart>>(array.Array).size() > MaxMidiStreamsPerTake))
			return std::nullopt;
		const auto* streamObjects = hasLegacyEmptyArray ? nullptr :
			std::get_if<std::vector<Json::JsonPart>>(&array.Array);
		if (streamObjects)
		for (const auto& streamJson : *streamObjects)
		{
			const auto sidecar = Json::GetString(streamJson, "sidecar");
			const auto device = Json::GetString(streamJson, "device");
			const auto origin = Json::GetString(streamJson, "automationGlobalSampleOrigin");
			const auto channel = Json::GetUnsigned(streamJson, "channel");
			const auto length = Json::GetUnsigned(streamJson, "logicalLength");
			if (!sidecar || !origin || !channel || !length || !IsSafeSidecarPath(*sidecar) || *channel > 15u || *length == 0u || *length > MaxLoopLengthSamps)
			{
				std::cout << "JamFile: skipped invalid MIDI stream" << std::endl;
				continue;
			}
			const auto parsedOrigin = ParseStrictUint64(*origin);
			if (parsedOrigin.has_value())
			{
				MidiStream stream;
				stream.Id = Json::GetString(streamJson, "id").value_or("");
				stream.SidecarPath = *sidecar;
				stream.Device = device.value_or("");
				stream.Channel = *channel;
				stream.LogicalLength = *length;
				stream.AutomationGlobalSampleOrigin = *parsedOrigin;
				const auto enabled = streamJson.KeyValues.find("midiQuantEnabled");
				if (enabled != streamJson.KeyValues.end() && std::holds_alternative<bool>(enabled->second))
					stream.MidiQuantEnabled = std::get<bool>(enabled->second);
				const auto fraction = Json::GetUnsigned(streamJson, "midiQuantFraction");
				if (fraction && *fraction < midi::MidiQuantisationFractionCount)
					stream.MidiQuantFraction = static_cast<int>(*fraction);
				const auto phase = streamJson.KeyValues.find("phaseOffsetSamps");
				if (phase != streamJson.KeyValues.end())
					stream.PhaseOffsetSamps = ParseInt32Clamped(phase->second, 0);

				if (const auto rackField = streamJson.KeyValues.find("rack"); rackField != streamJson.KeyValues.end())
				{
					const auto rack = std::get_if<Json::JsonPart>(&rackField->second);
					if (rack)
					{
						MidiStreamRack saved;
						saved.IngressPluginId = Json::GetString(*rack, "ingressPluginId").value_or("");
						const auto vst = rack->KeyValues.find("vst");
						const auto entries = vst == rack->KeyValues.end() ? nullptr : std::get_if<Json::JsonArray>(&vst->second);
						const auto objects = entries ? std::get_if<std::vector<Json::JsonPart>>(&entries->Array) : nullptr;
						if (objects && objects->size() <= MaxActiveRackPlugins)
						{
							for (const auto& object : *objects)
								if (auto entry = VstEntry::FromJson(object)) saved.Entries.push_back(std::move(*entry));
							if (saved.Entries.size() == objects->size() && saved.Valid()) stream.Rack = std::move(saved);
						}
					}
					if (!stream.Rack) std::cerr << "JamFile: skipped invalid rack on MIDI stream " << stream.Id << std::endl;
				}
				midiStreams.push_back(std::move(stream));
			}
			else
			{
				std::cout << "JamFile: skipped MIDI stream with invalid origin" << std::endl;
			}
		}
	}

	std::vector<std::vector<unsigned long>> audioRoutes;
	bool hasAudioRoutes = false;
	iter = json.KeyValues.find("audioRoutes");
	if (iter != json.KeyValues.end())
	{
		hasAudioRoutes = true;
		if (iter->second.index() != 5)
			return std::nullopt;
		const auto& array = std::get<Json::JsonArray>(iter->second);
		const auto isEmptyArray = array.Array.index() == 0u
			&& std::get<std::vector<bool>>(array.Array).empty();
		if (!isEmptyArray && array.Array.index() != 5)
			return std::nullopt;
		if (array.Array.index() == 5)
		{
			std::vector<bool> seenInputs(MaxLoopsPerTake, false);
			for (const auto& routeJson : std::get<std::vector<Json::JsonPart>>(array.Array))
			{
				const auto input = Json::GetUnsigned(routeJson, "input");
				auto outputsIter = routeJson.KeyValues.find("outputs");
				if (!input || *input >= MaxLoopsPerTake || outputsIter == routeJson.KeyValues.end() || outputsIter->second.index() != 5)
					return std::nullopt;
				if (seenInputs[*input])
					return std::nullopt;
				seenInputs[*input] = true;
				const auto& outputs = std::get<Json::JsonArray>(outputsIter->second);
				const auto isEmptyOutputs = outputs.Array.index() == 0u
					&& std::get<std::vector<bool>>(outputs.Array).empty();
				if (!isEmptyOutputs && outputs.Array.index() != 2)
					return std::nullopt;
				if (audioRoutes.size() <= *input) audioRoutes.resize(static_cast<size_t>(*input) + 1u);
				if (!audioRoutes[*input].empty())
					return std::nullopt;
				if (outputs.Array.index() == 2)
				{
					for (auto output : std::get<std::vector<unsigned long>>(outputs.Array))
					{
						if (output >= MaxAudioRouteChannels
							|| std::find(audioRoutes[*input].begin(), audioRoutes[*input].end(), output) != audioRoutes[*input].end())
							return std::nullopt;
						audioRoutes[*input].push_back(output);
					}
				}
			}
		}
	}
	// A named empty take still owns routes, levels, quantisation and plugins.
	// Preserve that state across saves, including a session with no recordings.

	LoopTake take;
	take.Id = Json::GetString(json, "id").value_or("");
	take.Name = name;
	take.MasterLevel = masterLevel;
	take.BusLevels = std::move(busLevels);
	take.Loops = loops;
	take.VstChain = vstChain;
	take.CapturedMidiStreamId = Json::GetString(json, "capturedMidiStream").value_or("");
	if (auto channels = ParseAllowedMidiChannels(json)) take.AllowedMidiChannels = std::move(*channels);
	if (!ParseMidiChannelRoutes(json, take.MidiChannelRoutes)
		|| !JamFile::ValidSavedRouting(take.VstChain, take.MidiChannelRoutes, true)) return std::nullopt;
	take.MidiQuantEnabled = midiQuantEnabled;
	take.MidiQuantFraction = midiQuantFraction;
	take.TakePhaseOffsetSamps = takePhaseOffsetSamps;
	take.MidiPlayIndex = midiPlayIndex;
	if ((iter = json.KeyValues.find("midiSourcePosition")) != json.KeyValues.end())
	{
		if (iter->second.index() != 4) return std::nullopt;
		const auto& text = std::get<std::string>(iter->second);
		std::int64_t position = 0;
		const auto parsed = std::from_chars(text.data(), text.data() + text.size(), position);
		if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) return std::nullopt;
		take.MidiSourcePosition = position;
	}
	take.MidiPlayLength = midiPlayLength;
	take.MidiQuantTransportStart = midiQuantTransportStart;
	const auto baseIntervalText = Json::GetString(json, "midiBaseIntervalSamps");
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

	take.RecordingPlaybackRate = ParsePlaybackRate(json, "recordingPlaybackRate");
	const auto recordingLength = Json::GetUnsigned(json, "recordingMasterLengthSamps");
	const auto recordingBeats = Json::GetUnsigned(json, "recordingBeatsPerInterval");
	// Missing or invalid optional geometry retains the legacy source ruler.
	if (recordingLength && *recordingLength > 0u && *recordingLength <= MaxLoopLengthSamps
		&& recordingBeats && *recordingBeats > 0u && *recordingBeats <= *recordingLength)
	{
		take.RecordingMasterLengthSamps = static_cast<unsigned long>(*recordingLength);
		take.RecordingBeatsPerInterval = static_cast<unsigned int>(*recordingBeats);
	}

	take.MidiStreams = std::move(midiStreams);
	take.AudioRoutes = std::move(audioRoutes);
	take.HasAudioRoutes = hasAudioRoutes;
	return take;
}

std::optional<JamFile::Station> JamFile::Station::FromJson(Json::JsonPart json)
{
	std::string name;
	unsigned int stationType = 0;
	std::vector<LoopTake> takes;
	std::int32_t stationPhaseOffsetSamps = 0;
	std::vector<int> allowedMidiChannels;
	double masterLevel = 1.0;
	std::vector<double> busLevels;

	auto iter = json.KeyValues.find("name");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["name"].index() == 4)
			name = std::get<std::string>(json.KeyValues["name"]);
	}

	iter = json.KeyValues.find("stationtype");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["stationtype"].index() == 2)
			stationType = std::get<unsigned long>(json.KeyValues["stationtype"]);
	}

	iter = json.KeyValues.find("takes");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["takes"].index() == 5)
		{
			auto jsonArray = std::get<Json::JsonArray>(json.KeyValues["takes"]);

			if (jsonArray.Array.index() == 5)
			{
				auto takeArray = std::get<std::vector<Json::JsonPart>>(jsonArray.Array);
				if (takeArray.size() > MaxTakesPerStation)
					return std::nullopt;
				for (auto takeJson : takeArray)
				{
					auto take = LoopTake::FromJson(takeJson);
					if (take.has_value())
						takes.push_back(take.value());
				}
			}
		}
	}

	iter = json.KeyValues.find("stationphaseoffsetsamps");
	if (iter != json.KeyValues.end())
		stationPhaseOffsetSamps = ParseInt32Clamped(json.KeyValues["stationphaseoffsetsamps"], 0);

	allowedMidiChannels = ParseAllowedMidiChannels(json).value_or(std::vector<int>{});

	std::vector<VstEntry> vstChain;
	iter = json.KeyValues.find("vst");
	if (iter != json.KeyValues.end())
	{
		if (json.KeyValues["vst"].index() == 5)
		{
			auto arr = std::get<Json::JsonArray>(json.KeyValues["vst"]);
			if (arr.Array.index() == 5)
			{
				for (auto& entryJson : std::get<std::vector<Json::JsonPart>>(arr.Array))
				{
					auto entryOpt = VstEntry::FromJson(entryJson);
					if (entryOpt.has_value())
						vstChain.push_back(entryOpt.value());
				}
			}
		}
	}

	std::vector<std::vector<unsigned long>> audioRoutes;
	bool hasAudioRoutes = false;
	iter = json.KeyValues.find("audioRoutes");
	if (iter != json.KeyValues.end())
	{
		hasAudioRoutes = true;
		if (iter->second.index() != 5)
			return std::nullopt;
		const auto& array = std::get<Json::JsonArray>(iter->second);
		const auto isEmptyArray = array.Array.index() == 0u
			&& std::get<std::vector<bool>>(array.Array).empty();
		if (!isEmptyArray && array.Array.index() != 5)
			return std::nullopt;
		if (array.Array.index() == 5)
		{
			std::vector<bool> seenInputs(MaxAudioRouteChannels, false);
			for (const auto& routeJson : std::get<std::vector<Json::JsonPart>>(array.Array))
			{
				const auto input = Json::GetUnsigned(routeJson, "input");
				auto outputsIter = routeJson.KeyValues.find("outputs");
				if (!input || *input >= MaxAudioRouteChannels || outputsIter == routeJson.KeyValues.end() || outputsIter->second.index() != 5)
					return std::nullopt;
				if (seenInputs[*input])
					return std::nullopt;
				seenInputs[*input] = true;
				const auto& outputs = std::get<Json::JsonArray>(outputsIter->second);
				const auto isEmptyOutputs = outputs.Array.index() == 0u
					&& std::get<std::vector<bool>>(outputs.Array).empty();
				if (!isEmptyOutputs && outputs.Array.index() != 2)
					return std::nullopt;
				if (audioRoutes.size() <= *input) audioRoutes.resize(static_cast<size_t>(*input) + 1u);
				if (!audioRoutes[*input].empty())
					return std::nullopt;
				if (outputs.Array.index() == 2)
				{
					for (auto output : std::get<std::vector<unsigned long>>(outputs.Array))
					{
						if (output >= MaxAudioRouteChannels
							|| std::find(audioRoutes[*input].begin(), audioRoutes[*input].end(), output) != audioRoutes[*input].end())
							return std::nullopt;
						audioRoutes[*input].push_back(output);
					}
				}
			}
		}
	}

	if (name.empty())
		return std::nullopt;
	if ((iter = json.KeyValues.find("masterLevel")) != json.KeyValues.end())
	{
		const auto level = ParseFiniteNumber(iter->second);
		if (!level) return std::nullopt;
		masterLevel = *level;
	}
	if ((iter = json.KeyValues.find("busLevels")) != json.KeyValues.end())
	{
		if (iter->second.index() != 5) return std::nullopt;
		const auto& values = std::get<Json::JsonArray>(iter->second);
		if (values.Array.index() == 3)
			for (const auto level : std::get<std::vector<double>>(values.Array))
			{
				if (!std::isfinite(level)) return std::nullopt;
				busLevels.push_back(level);
			}
		else if (values.Array.index() == 2)
			for (const auto level : std::get<std::vector<unsigned long>>(values.Array))
				busLevels.push_back(static_cast<double>(level));
		else if (values.Array.index() == 1)
			for (const auto level : std::get<std::vector<long>>(values.Array))
				busLevels.push_back(static_cast<double>(level));
		else if (!(values.Array.index() == 0 && std::get<std::vector<bool>>(values.Array).empty())) return std::nullopt;
	}

	Station station;
	station.Id = Json::GetString(json, "id").value_or("");
	station.Name = name;
	if (const auto muted = json.KeyValues.find("muted"); muted != json.KeyValues.end())
	{
		if (muted->second.index() != 0) return std::nullopt;
		station.Muted = std::get<bool>(muted->second);
	}
	station.StationType = stationType;
	station.MasterLevel = masterLevel;
	station.BusLevels = std::move(busLevels);
	station.LoopTakes = takes;
	station.VstChain = std::move(vstChain);
	const auto rackMode = Json::GetString(json, "rackMode");
	if (rackMode == "newRackPerTake") station.RackMode = VstRackMode::NewRackPerTake;
	else if (rackMode == "newRackPerLoop") station.RackMode = VstRackMode::NewRackPerLoop;
	const auto parseRack = [](const Json::JsonPart& part, const char* key) -> std::optional<std::vector<VstEntry>> {
		const auto found = part.KeyValues.find(key);
		if (found == part.KeyValues.end()) return std::nullopt;
		const auto array = std::get_if<Json::JsonArray>(&found->second);
		if (!array) return std::nullopt;
		const auto objects = std::get_if<std::vector<Json::JsonPart>>(&array->Array);
		if (!objects || objects->empty() || objects->size() > MaxActiveRackPlugins) return std::nullopt;
		std::vector<VstEntry> entries;
		for (const auto& object : *objects)
		{
			auto entry = VstEntry::FromJson(object);
			if (!entry) return std::nullopt;
			entries.push_back(std::move(*entry));
		}
		if (!JamFile::ValidSavedRouting(entries, {}, true)) return std::nullopt;
		return entries;
	};
	station.RackTemplate = parseRack(json, "rackTemplate");
	const auto activeRack = json.KeyValues.find("activeRack");
	// A saved null means the Station had no active rack. Only older JAMs
	// without this field can adopt a live group or arm from legacy settings.
	station.AdoptLegacyRack = activeRack == json.KeyValues.end();
	if (!station.AdoptLegacyRack)
	{
		if (const auto group = std::get_if<Json::JsonPart>(&activeRack->second))
		{
			const auto channel = Json::GetUnsigned(*group, "channel");
			if (channel && *channel <= 16u)
				if (auto entries = parseRack(*group, "vst"))
					station.ActiveRack = VstRackGroup{*channel, std::move(*entries)};
		}
	}
	if (const auto found = json.KeyValues.find("sharedTemplateRoutes"); found != json.KeyValues.end())
	{
		const auto array = std::get_if<Json::JsonArray>(&found->second);
		const auto routes = array ? std::get_if<std::vector<Json::JsonPart>>(&array->Array) : nullptr;
		if (routes)
			for (const auto& route : *routes)
			{
				const auto streamId = Json::GetString(route, "streamId");
				const auto groupId = Json::GetString(route, "groupId");
				if (!streamId || streamId->empty() || !NativeMidiSidecar::ValidatePluginIdentity(*streamId)
					|| !groupId || groupId->empty() || !NativeMidiSidecar::ValidatePluginIdentity(*groupId)) continue;
				station.SharedTemplateRoutes.try_emplace(*streamId, *groupId);
			}
	}
	const auto parseLiveRacks = [&](const char* key, std::vector<VstRackGroup>& groups) {
		const auto found = json.KeyValues.find(key);
		if (found == json.KeyValues.end()) return;
		const auto array = std::get_if<Json::JsonArray>(&found->second);
		if (!array) return;
		const auto objects = std::get_if<std::vector<Json::JsonPart>>(&array->Array);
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
				groups.push_back({static_cast<unsigned int>(*channel), std::move(*entries)});
				usedChannels |= bit;
			}
		}
	};
	parseLiveRacks("liveTakeRacks", station.LiveTakeRacks);
	parseLiveRacks("liveLoopRacks", station.LiveLoopRacks);
	station.StationPhaseOffsetSamps = stationPhaseOffsetSamps;
	std::sort(allowedMidiChannels.begin(), allowedMidiChannels.end());
	allowedMidiChannels.erase(std::unique(allowedMidiChannels.begin(), allowedMidiChannels.end()), allowedMidiChannels.end());
	station.AllowedMidiChannels = std::move(allowedMidiChannels);
	if (!ParseMidiChannelRoutes(json, station.MidiChannelRoutes)) return std::nullopt;
	station.AudioRoutes = std::move(audioRoutes);
	station.HasAudioRoutes = hasAudioRoutes;
	return station;
}
