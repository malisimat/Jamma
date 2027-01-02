///////////////////////////////////////////////////////////
//
// Author 2019 Matt Jones
// Subject to the MIT license, see LICENSE file.
//
///////////////////////////////////////////////////////////

#pragma once

#include <vector>
#include <stack>
#include <map>
#include <optional>
#include <variant>
#include <iostream>
#include <sstream>
#include <cstdint>
#include <cstddef>
#include "Json.h"
#include "Timer.h"
#include "../midi/MidiQuantisation.h"
#include "../midi/MidiArp.h"
#include "../midi/MidiChannelList.h"
#include "../midi/MidiChannelRoute.h"
#include "../audio/AudioMixer.h"
#include "../audio/StereoLinks.h"
#include "../engine/PerformanceGroups.h"
#include "../engine/QuantisationTiming.h"

namespace io
{
	struct JamFile
	{
		enum class GlobalMidiQuantState : std::uint8_t
		{
			Off = 0,
			Mixed = 1,
			All = 2
		};

		enum Version
		{
			VERSION_V,
			VERSION_LEGACY
		};

		static std::optional<JamFile> FromStream(std::stringstream ss);
		static bool ToStream(const JamFile& jam, std::stringstream& ss, std::string* error = nullptr);
		static const std::string DefaultJson;
		static constexpr unsigned int CurrentFormatMajor = 0u;
		static constexpr unsigned int CurrentFormatMinor = 3u;
		static constexpr unsigned int CurrentFormatPatch = 0u;
		static constexpr std::size_t MaxStations = 256u;
		static constexpr std::size_t MaxTakesPerStation = 256u;
		static constexpr std::size_t MaxLoopsPerTake = 1024u;
		static constexpr std::size_t MaxMidiStreamsPerTake = 128u;
		static constexpr std::size_t MaxAudioRouteChannels = 1024u;
		static constexpr std::size_t MaxActiveRackPlugins = 32u;
		// Recovery payloads may exceed active rack limits, but imports stay bounded.
		static constexpr std::size_t MaxMidiRouteRecoveryIdsPerChannel = 4096u;
		static constexpr std::size_t MaxMidiRouteRecoveryBytes = 1024u * 1024u;
		static constexpr std::size_t MaxTriggerHistoryPerTrigger = 64u;
		static constexpr unsigned long MaxLoopLengthSamps = 0x7fffffffu;

		// Sidecars must always be relative to the manifest directory.  This is
		// deliberately lexical: callers resolve the accepted path below the .jam
		// directory and never treat VST compatibility paths as sidecar paths.
		static bool IsSafeSidecarPath(const std::string& path) noexcept;
		static std::optional<std::uint64_t> ParseStrictUint64(const std::string& text) noexcept;
		static std::int32_t ParseInt32Clamped(const Json::JsonValue& value, std::int32_t fallback) noexcept;

		struct NinjamConfig
		{
			std::string Host;
			std::string User;
			std::string Pass;
			std::string WorkDir;
			std::optional<double> Bpm;
			std::optional<unsigned long> Bpi;

			static std::optional<NinjamConfig> FromJson(const Json::JsonPart& json);
		};

		struct LoopMix
		{
			enum MixType
			{
				MIX_WIRE,
				MIX_PAN
			};

			MixType Mix;
			std::variant<std::vector<unsigned long>,std::vector<double>> Params;

			static std::optional<LoopMix> FromJson(const Json::JsonPart& json);
		};

		// Describes a single VST entry in a VstChain.
		struct VstEntry
		{
			// UTF-8 path to the .vst3 bundle or DLL.
			std::string Path;
			bool Bypass = false;
			// Base64-encoded plugin state blob (from IVstPlugin::GetState).
			// Self-describing per plugin type (VST2 param/chunk blob, or
			// VST3 component/controller blob — see Vst3StateBlob.h).
			// Empty string means no saved state for this entry.
			std::string State;
			std::string Id;

			bool AudioEnabled = true;
			bool MidiEnabled = true;
			std::string GroupId; // Empty for legacy serial rack slots.
			std::string Frozen; // Versioned local rack print descriptor on slot zero.

			std::string ProgramClass; // Guard shared-rack state before calling the SDK.
			static std::optional<VstEntry> FromJson(const Json::JsonPart& json);

			// Encode a raw state blob to base64 for storage in State.
			static std::string EncodeState(const std::vector<std::uint8_t>& blob);
			// Decode State back to a raw blob for IVstPlugin::SetState.
			// Returns an empty vector when State is empty or malformed.
			std::vector<std::uint8_t> DecodeState() const;
		};
		struct KnobJob
		{
			enum class Kind { Off, Send, Trim, Parameter, FixedSend, StationGroup };
			Kind Type = Kind::Off;
			float Low = 0, High = 1;
			unsigned int Index = 0;
			std::string Name, Class, PluginId, Scope, StationId, TakeId, LoopId;
			std::vector<std::string> StationIds;
			bool MonitorFallback = false;
			bool operator==(const KnobJob&) const = default;
		};
		using Bindings = std::map<std::string, KnobJob>;
		struct Performance
		{
			static constexpr float InitialTrim = 0.25118864f;
			std::vector<VstEntry> Slots;
			std::string WetId;
			bool Enabled = false;
			float Trim = InitialTrim;
			float MonitorSend = 0.f;
			Bindings Controls;
			bool HasAutomation = false;
			bool FollowDepth = false;
		};
		Performance Fx, Master;
		float MasterOutputGain = 1.f;
		static bool ValidSavedRouting(const std::vector<VstEntry>& entries,
			const std::array<midi::MidiChannelRoute, 16>& routes, bool allowMissingIdentities = false);

		struct Loop
		{
			std::string Name;
			std::string Id;
			unsigned int Channel = 0;
			unsigned long Length;
			unsigned long Index;
			unsigned long MasterLoopCount;
			// Current-schema body phase. Index is retained only for legacy readers.
			unsigned long BodyPlayIndex = 0;
			std::int32_t PlaybackOffsetSamps = 0;
			double Level;
			double Speed;
			unsigned int MuteGroups;
			unsigned int SelectGroups;
			bool Muted = false;
			LoopMix Mix;
			std::vector<VstEntry> VstChain;
			std::string CapturedMidiStreamId;
			// Each rack owns its channel choices independently.
			std::vector<int> AllowedMidiChannels = midi::AllMidiChannels;
			std::array<midi::MidiChannelRoute, 16> MidiChannelRoutes{};

			bool ReplacementAuditioned = false;
			// Only the internal lane moves when missing media compacts a linked take.
			// Station bus numbers in audioRoutes are external and stay unchanged.
			bool RemapLocalSlot(unsigned oldSlot, unsigned newSlot)
			{
				if (oldSlot == newSlot) return true;
				if (Mix.Mix == LoopMix::MIX_WIRE)
				{
					auto* wires = std::get_if<std::vector<unsigned long>>(&Mix.Params);
					if (!wires || wires->size() != 1 || wires->front() != oldSlot) return false;
					wires->front() = newSlot;
				}
				else
				{
					auto* pan = std::get_if<std::vector<double>>(&Mix.Params);
					if (!pan || oldSlot >= pan->size()) return false;
					for (unsigned i = 0; i < pan->size(); ++i)
						if (i != oldSlot && (*pan)[i] != 0) return false;
					(*pan)[newSlot] = (*pan)[oldSlot];
					(*pan)[oldSlot] = 0;
				}
				Channel = newSlot;
				return true;
			}

			float FxSend = 0;
			static std::optional<Loop> FromJson(const Json::JsonPart& json);
		};

		struct AutomationPoint
		{
			double Fraction = 0.0;
			double Value = 0.0;
		};

		struct AutomationLane
		{
			enum class MappingType : std::uint8_t { Cc, Editor };
			MappingType Mapping = MappingType::Cc;
			std::uint8_t Channel = 0;
			std::uint8_t Controller = 0;
			std::string TargetScope = "station";
			std::string TargetPluginId; // v0.4 sidecars; authoritative when present.
			unsigned int TargetPluginIndex = 0;
			unsigned int TargetLoopIndex = 0;
			unsigned int TargetParameterIndex = 0;
			std::vector<AutomationPoint> Points;
			std::string ParameterClass, ParameterName;
			unsigned int NativeParameter = 0;
		};

		struct MidiStreamRack
		{
			std::vector<VstEntry> Entries;
			std::string IngressPluginId;
			bool Valid() const;
		};

		// Metadata in the manifest for a native .jammidi sidecar. Event and lane
		// payloads live in NativeMidiSidecar so a corrupt asset can skip this stream
		// without invalidating other takes.
		struct MidiStream
		{
			std::string SidecarPath;
			unsigned int Channel = 0;
			std::string Device;
			unsigned long LogicalLength = 0;
			std::uint64_t AutomationGlobalSampleOrigin = 0;
			std::optional<bool> MidiQuantEnabled;
			std::optional<int> MidiQuantFraction;
			std::optional<std::int32_t> PhaseOffsetSamps;
			std::string Id;
			// Channel and device belong to the stream. The rack consumes only this source.
			std::optional<MidiStreamRack> Rack;
			std::optional<midi::ArpPattern> Arp;
		};

		struct LoopTake
		{
			std::string Name;
			double MasterLevel = 1.0;
			std::vector<double> BusLevels;
			std::vector<Loop> Loops;
			std::vector<VstEntry> VstChain;
			std::string CapturedMidiStreamId;
			// Each rack owns its channel choices independently.
			std::vector<int> AllowedMidiChannels = midi::AllMidiChannels;
			std::array<midi::MidiChannelRoute, 16> MidiChannelRoutes{};
			bool MidiQuantEnabled = false;
			int MidiQuantFraction = static_cast<int>(midi::MidiQuantisationFraction::Quarter);
			std::int32_t TakePhaseOffsetSamps = 0;
			unsigned long MidiPlayIndex = 0;
			std::optional<std::int64_t> MidiSourcePosition;
			unsigned long MidiPlayLength = 0;
			std::uint64_t MidiQuantTransportStart = 0;
			std::optional<std::uint64_t> BaseIntervalSamps;
			std::optional<std::uint32_t> BaseDivisions;
			double RecordingPlaybackRate = 1.0;
			unsigned long RecordingMasterLengthSamps = 0ul;
			unsigned int RecordingBeatsPerInterval = 0u;
			std::vector<MidiStream> MidiStreams;
			// One destination-bus list per audio input (loop) mixer.
			std::vector<std::vector<unsigned long>> AudioRoutes;
			audio::StereoLinks StereoLinks;
			// Presence is distinct from content: an explicit [] disconnects every input,
			// while a missing field requests legacy one-to-one defaults.
			bool HasAudioRoutes = false;
			std::string Id;

			// Performer intent and completed overdub suppression have different lifetimes.
			bool Muted = false;
			bool ReplacementMuted = false;
			std::string ReplacementSourceTakeId;

			float FxSend = 0;
			static std::optional<LoopTake> FromJson(const Json::JsonPart& json);
		};

		enum class VstRackMode
		{
			SharedStation,
			NewRackPerTake,
			NewRackPerLoop
		};

		struct VstRackGroup
		{
			unsigned int Channel = 0u; // One-based MIDI grid channel, or zero when unassigned.
			std::vector<VstEntry> Entries;
		};

		struct Station
		{
			std::string Name;
			unsigned int StationType;
			double MasterLevel = 1.0;
			std::vector<double> BusLevels;
			std::vector<LoopTake> LoopTakes;
			std::vector<VstEntry> VstChain;
			VstRackMode RackMode = VstRackMode::SharedStation;
			std::optional<std::vector<VstEntry>> RackTemplate;
			std::optional<VstRackGroup> ActiveRack;
			bool AdoptLegacyRack = false;
			std::map<std::string, std::string> SharedTemplateRoutes; // MIDI stream ID to rack group ID.
			std::vector<VstRackGroup> LiveTakeRacks;
			std::vector<VstRackGroup> LiveLoopRacks;
			std::int32_t StationPhaseOffsetSamps = 0;
			bool Muted = false; // Retained station intent; absent in legacy sessions.
			std::vector<int> AllowedMidiChannels;
			std::array<midi::MidiChannelRoute, 16> MidiChannelRoutes{};
			// One destination-output list per station bus mixer.
			std::vector<std::vector<unsigned long>> AudioRoutes;
			audio::StereoLinks StereoLinks;
			std::vector<unsigned int> DisabledAutoLinks;
			bool HasAudioRoutes = false;
			std::string Id;
			std::vector<std::string> TakeDisplayOrder; // Empty means chronological (LoopTakes) order.
			float FxSend = 0;
			static std::optional<Station> FromJson(const Json::JsonPart& json);
		};

		struct TriggerHistoryEntry
		{
			unsigned int SourceType = 0u;
			std::string SourceTakeId;
			std::string TargetTakeId;
		};

		// Key history by stable Trigger identity so rerouting preserves it.
		struct TriggerHistory
		{
			std::string TriggerId;
			std::vector<TriggerHistoryEntry> Takes;
		};

		Version Version = VERSION_V;
		unsigned int FormatMajor = CurrentFormatMajor;
		unsigned int FormatMinor = CurrentFormatMinor;
		unsigned int FormatPatch = CurrentFormatPatch;
		std::string Name;
		std::optional<NinjamConfig> Ninjam;
		std::vector<Station> Stations;
		std::vector<TriggerHistory> TriggerHistories;
		std::array<std::optional<engine::MuteGroupSnapshot>, 9> MuteGroups;
		std::array<std::optional<engine::SelectionGroupSnapshot>, 9> SelectionGroups;
		// Zero-based active slot; empty rows have no active slot.
		std::optional<unsigned int> MuteActiveGroup;
		std::optional<unsigned int> SelectionActiveGroup;
		unsigned long TimerTicks = 0;
		unsigned int QuantiseSamps = 1;
		GlobalMidiQuantState GlobalMidiQuantStateValue = GlobalMidiQuantState::Off;
		std::string MasterAudioLoopId;
        std::optional<engine::ChosenMasterReference> ChosenMaster;
		midi::MidiQuantisationFraction DefaultMidiQuantFraction = midi::MidiQuantisationFraction::Quarter;
		std::int32_t GlobalPhaseOffsetSamps = 0;
		double TransportOffsetLoopFrac = 0.0;
		double PlaybackRate = 1.0;
		double MasterRecordingPlaybackRate = 1.0;
        unsigned int MasterBeatsPerInterval = 0u;
		utils::Timer::QuantisationType Quantisation = utils::Timer::QUANTISE_OFF;
		// A loopless session has no local master geometry. Its first successful
		// recording establishes the master length, grain, and BPI.
		bool TransportInitialised = true;
		// Absolute local master sample coordinate. It is independent of TimerTicks,
		// which remains legacy compatibility metadata only.
		unsigned long MasterLengthSamps = 1;
		std::uint64_t AbsoluteSamplePos = 0;
	private:
		static std::optional<std::vector<int>> ParseAllowedMidiChannels(const Json::JsonPart& json);
		static bool ParseMidiChannelRoutes(const Json::JsonPart& json, std::array<midi::MidiChannelRoute, 16>& routes);
		class Reader;
	};
}
