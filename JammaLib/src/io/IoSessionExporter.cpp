#include "stdafx.h"
#include "IoSessionExporter.h"
#include "FreezeFile.h"
#include "../engine/FreezeOperation.h"
#include <unordered_map>
#include <algorithm>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <random>
#include <sstream>
#include <string_view>
#include <tuple>
#include <fstream>
#include <utility>
#include <vector>
#include "../io/JamFile.h"
#include "../io/TextReadWriter.h"
#include "../io/WavReadWriter.h"
#include "../io/NativeMidiSidecar.h"
#include "../midi/MidiQuantisation.h"

using namespace engine;

namespace io
{
	class IoSessionExporter::VstSaveState
	{
	public:
		struct Slot
		{
			std::string Identity;
			std::shared_ptr<vst::IVstPlugin> Plugin;
			bool operator==(const Slot&) const = default;
		};
		struct Rack
		{
			enum class Scope { Station, Take, Loop, ActiveTemplate, LiveTake, LiveLoop, MidiStream };
			Scope Owner;
			std::string Id;
			std::uint64_t Revision;
			std::vector<Slot> Slots;
			bool operator==(const Rack&) const = default;
		};

		static constexpr auto PendingRackMessage = "Wait for VST rack changes to finish, then retry Save";

		static bool HasPendingRackWork(const std::vector<std::shared_ptr<Station>>& stations)
		{
			return std::ranges::any_of(stations, [](const auto& station) {
				return station && !station->IsRemote() && station->LiveRacks().HasPendingRackWorkForSave();
			});
		}

		static void ForEachRackSlot(const auto& owner, const auto& visit,
			std::size_t limit = (std::numeric_limits<std::size_t>::max)())
		{
			for (std::size_t index = 0; index < limit;)
			{
				auto page = owner.GetVstRackSlots(index);
				if (page.empty()) break;
				const auto count = std::min(page.size(), limit - index);
				for (std::size_t i = 0; i < count; ++i)
					visit(index++, page[i]);
			}
		}

		static std::vector<Rack> Topology(const std::vector<std::shared_ptr<Station>>& stations)
		{
			std::vector<Rack> topology;
			const auto addOwner = [&](Rack::Scope scope, const auto& owner) {
				Rack rack{scope, owner.Id(), owner.RackRevision(), {}};
				ForEachRackSlot(owner, [&](std::size_t, auto& slot) {
					rack.Slots.push_back({std::move(slot.Identity), std::move(slot.Plugin)});
				});
				topology.push_back(std::move(rack));
			};
			const auto addGroup = [&](Rack::Scope scope, std::string id, unsigned int channel,
				const auto& entries, const auto& chain) {
				Rack rack{scope, std::move(id), channel, {}};
				for (std::size_t index = 0u; index < entries.size(); ++index)
					rack.Slots.push_back({entries[index].Id, chain ? chain->GetPlugin(index) : nullptr});
				topology.push_back(std::move(rack));
			};
			for (const auto& station : stations)
			{
				if (!station || station->IsRemote()) continue;
				addOwner(Rack::Scope::Station, *station);
				if (const auto& active = station->LiveRacks().ActiveRackTemplate())
					addGroup(Rack::Scope::ActiveTemplate, station->Id(), active->Configuration.Channel,
						active->Configuration.Entries, active->Chain);
				for (const auto depth : {base::DEPTH_LOOPTAKE, base::DEPTH_LOOP})
					for (const auto& group : station->LiveRacks().LiveRackGroups(depth))
						addGroup(depth == base::DEPTH_LOOPTAKE ? Rack::Scope::LiveTake : Rack::Scope::LiveLoop,
							station->Id(), group.Configuration.Channel, group.Configuration.Entries, group.Chain);
				for (const auto& take : station->GetLoopTakes())
				{
					if (!take) continue;
					addOwner(Rack::Scope::Take, *take);
					for (const auto& loop : take->GetLoops())
						if (loop) addOwner(Rack::Scope::Loop, *loop);
					for (const auto& rack : take->MidiStreamRacks())
						addGroup(Rack::Scope::MidiStream, rack.Stream->Id(), rack.Channel, rack.Configuration.Entries, rack.Chain);
				}
			}
			return topology;
		}

		std::vector<Rack> Racks;
		std::unordered_map<const vst::IVstPlugin*, std::vector<std::uint8_t>> States;
	};

	class ExportAutomationTargets
	{
	public:
		template<typename Owner>
		void AddRack(const Owner& owner, const std::vector<JamFile::VstEntry>& entries, std::string_view scope,
			unsigned int runtimeLoop = 0u, std::optional<unsigned int> emittedLoop = 0u)
		{
			// Read the same staged slot order used to capture the manifest. A
			// rack move can be saved before the audio chain publishes that order.
			const auto limit = emittedLoop ? entries.size() : (std::numeric_limits<std::size_t>::max)();
			IoSessionExporter::VstSaveState::ForEachRackSlot(owner, [&](std::size_t index, auto& slot)
			{
				const auto& identity = emittedLoop ? entries[index].Id
					: slot.Plugin ? slot.Plugin->StateId() : slot.Identity;
				if (slot.Plugin && slot.Plugin->StateId() != identity) slot.Plugin.reset();
				_targets.push_back({scope, identity, std::move(slot.Plugin),
					static_cast<unsigned int>(index), runtimeLoop, emittedLoop});
			}, limit);
		}

		void AddTake(const LoopTake& take, const JamFile::LoopTake& manifest, const std::vector<std::size_t>& emittedIndices)
		{
			AddRack(take, manifest.VstChain, "take");
			const auto& loops = take.GetLoops();
			std::size_t emitted = 0;
			for (std::size_t index = 0; index < loops.size(); ++index)
			{
				if (!loops[index]) continue;
				const auto runtime = static_cast<unsigned int>(index);
				if (emitted < emittedIndices.size() && emittedIndices[emitted] == index)
				{
					AddRack(*loops[index], manifest.Loops[emitted].VstChain, "loop", runtime, static_cast<unsigned int>(emitted));
					++emitted;
				}
				else
					AddRack(*loops[index], {}, "loop", runtime, std::nullopt);
			}
		}

		bool Resolve(const midi::MidiLoop::AutomationLaneExport& lane, const ExportAutomationTargets& station,
			JamFile::AutomationLane& output) const
		{
			auto [slot, duplicate] = station.Find(lane);
			if (!slot && !duplicate)
				std::tie(slot, duplicate) = Find(lane);
			if (slot)
			{
				output.TargetScope = slot->Scope;
				const auto collision = !slot->EmittedLoop && std::ranges::any_of(_targets, [&](const auto& other)
				{
					return other.EmittedLoop && other.Scope == slot->Scope && other.Identity == slot->Identity;
				});
				output.TargetPluginId = PersistedIdentity(collision ? std::string{} : slot->Identity);
				output.TargetPluginIndex = slot->PluginIndex;
				output.TargetLoopIndex = slot->EmittedLoop.value_or((std::numeric_limits<unsigned int>::max)());
				return true;
			}
			// Retain missing or removed targets by ID so the index cannot bind a
			// different processor on reload.
			const auto& saved = lane.SavedTarget;
			if (saved.Scope.empty()) return false;
			output.TargetScope = saved.Scope;
			output.TargetPluginId = PersistedIdentity(duplicate ? std::string{} : saved.PluginId);
			output.TargetPluginIndex = saved.PluginIndex;
			output.TargetLoopIndex = saved.LoopIndex;
			return true;
		}

	private:
		struct Slot
		{
			std::string_view Scope;
			std::string Identity;
			std::shared_ptr<vst::IVstPlugin> Plugin;
			unsigned int PluginIndex;
			unsigned int RuntimeLoop;
			std::optional<unsigned int> EmittedLoop;
		};

		static std::string PersistedIdentity(const std::string& identity)
		{
			return !identity.empty() && NativeMidiSidecar::ValidatePluginIdentity(identity)
				? identity : "unavailable:" + utils::GetGuid();
		}

		std::pair<const Slot*, bool> Find(const midi::MidiLoop::AutomationLaneExport& lane) const
		{
			const auto& saved = lane.SavedTarget;
			const Slot* byPointer = nullptr;
			const Slot* byIdentity = nullptr;
			const Slot* byOwner = nullptr;
			bool duplicate = false;
			for (const auto& slot : _targets)
			{
				if (!saved.Scope.empty() && saved.Scope != slot.Scope) continue;
				if (!saved.PluginId.empty() && saved.PluginId != slot.Identity) continue;
				if (!byPointer && slot.Plugin && slot.Plugin.get() == lane.TargetPlugin) byPointer = &slot;
				if (saved.PluginId.empty()) continue;
				if (byIdentity) duplicate = true;
				else byIdentity = &slot;
				if (!byOwner && saved.Scope == "loop" && slot.RuntimeLoop == saved.LoopIndex) byOwner = &slot;
			}
			if (byPointer) return {byPointer, duplicate};
			if (byOwner) return {byOwner, duplicate};
			return {duplicate ? nullptr : byIdentity, duplicate};
		}

		std::vector<Slot> _targets;
	};

	std::shared_ptr<const IoSessionExporter::VstSaveState> IoSessionExporter::CaptureVstStateOnUiThread(
		const std::vector<std::shared_ptr<Station>>& stations, std::mutex& sceneMutex)
	{
		auto saved = std::make_shared<VstSaveState>();
		{
			std::scoped_lock lock(sceneMutex);
			if (VstSaveState::HasPendingRackWork(stations)) return {};
			saved->Racks = VstSaveState::Topology(stations);
		}
		// SDK calls may pump editor/window messages. Snapshot handles under the
		// Scene lock and release it before the first editor-owned state read.
		for (const auto& rack : saved->Racks)
			for (const auto& slot : rack.Slots)
			{
				if (!slot.Plugin || saved->States.contains(slot.Plugin.get())) continue;
				std::vector<std::uint8_t> state;
				if (!slot.Plugin->TryReadStateOnUiThread(state)) return {};
				saved->States.emplace(slot.Plugin.get(), std::move(state));
			}
		return saved;
	}

	bool IoSessionExporter::ExportSessionToDirectory(const std::vector<std::shared_ptr<Station>>& stations,
		const std::shared_ptr<const engine::RigSnapshot>& rigSnapshot,
		const engine::Quantiser& quantisation,
		io::JamFile::GlobalMidiQuantState globalMidiQuantState,
		double transportOffsetLoopFrac,
		const io::UserConfig& userConfig,
		const audio::AudioStreamParams& streamParams,
		audio::AudioDevice* device,
		std::mutex& sceneMutex,
		const std::shared_ptr<ninjam::NinjamController>& ninjamController,
		const std::wstring& exportDir, const engine::PerformanceGroups* groups)
    {
        // Device::Pause cannot establish callback exclusion. Legacy API is
        // intentionally limited to caller-owned offline material.
        if (device) return false;
        return ExportToDirectory(stations, rigSnapshot, quantisation, globalMidiQuantState,
            transportOffsetLoopFrac, userConfig, streamParams, nullptr, sceneMutex,
            ninjamController, exportDir, false, {}, {}, groups, nullptr).Success;
    }

	IoSessionExporter::ExportResult IoSessionExporter::ExportSessionVersionToDirectory(const std::vector<std::shared_ptr<Station>>& stations,
		const std::shared_ptr<const engine::RigSnapshot>& rigSnapshot,
		const engine::Quantiser& quantisation,
		io::JamFile::GlobalMidiQuantState globalMidiQuantState,
		double transportOffsetLoopFrac,
		const io::UserConfig& userConfig,
		const audio::AudioStreamParams& streamParams,
		audio::AudioHost* host,
		std::mutex& sceneMutex,
		const std::shared_ptr<ninjam::NinjamController>& ninjamController,
		const std::wstring& exportDir,
        const std::function<bool(std::string&)>& afterCapture,
        const std::function<bool(std::string&)>& beforeCapture, const engine::PerformanceGroups* groups,
		const VstSaveState* vstState)
    {
        return ExportToDirectory(stations, rigSnapshot, quantisation, globalMidiQuantState,
            transportOffsetLoopFrac, userConfig, streamParams, host, sceneMutex,
            ninjamController, exportDir, true, afterCapture, beforeCapture, groups, vstState);
    }

	IoSessionExporter::ExportResult IoSessionExporter::ExportToDirectory(const std::vector<std::shared_ptr<Station>>& stations,
		const std::shared_ptr<const engine::RigSnapshot>& rigSnapshot,
		const engine::Quantiser& quantisation,
		io::JamFile::GlobalMidiQuantState globalMidiQuantState,
		double transportOffsetLoopFrac,
		const io::UserConfig& userConfig,
		const audio::AudioStreamParams& streamParams,
		audio::AudioHost* host,
		std::mutex& sceneMutex,
		const std::shared_ptr<ninjam::NinjamController>& ninjamController,
		const std::wstring& exportDir, bool numbered,
        const std::function<bool(std::string&)>& afterCapture,
        const std::function<bool(std::string&)>& beforeCapture, const engine::PerformanceGroups* groups,
		const VstSaveState* vstState)
    {
        ExportResult result;
        const auto appendError = [&](const std::string& error)
        {
            if (!result.Error.empty()) result.Error += "; ";
            result.Error += error;
        };
        // All state below is operation-local, written/read only by the control
        // owner and destroyed after capture/disk completion. No shared publishers.
        struct AudioPauseGuard
        {
            audio::AudioHost* Host;
            audio::AudioHost::QuiescenceState State{};
            bool Active = false;
            ExportResult& Result;
            ~AudioPauseGuard() { Resume(); }
            bool Pause()
            {
                if (!Host) return true; // Offline/test material, no callback owner.
                Active = Host->BeginQuiescence(State, Result.Error);
                if (!Active) Result.AudioResumed = false; // Failed admission leaves engine explicitly stopped/error.
                return Active;
            }
            void Resume() noexcept
            {
                if (!Active) return;
                Active = false;
                std::string error;
                try
                {
                    Result.AudioResumed = Host->EndQuiescence(State, error);
                    if (!Result.AudioResumed) Result.Error += "; audio restoration failed: " + error;
                }
                catch (...)
                {
                    Result.AudioResumed = false;
                    // Keep the failure flag even if formatting/allocation failed.
                }
            }
        };
        struct AttemptFiles
        {
            std::vector<std::wstring> Paths;
            bool Committed = false;
            ~AttemptFiles()
            {
                if (!Committed)
                    for (const auto& path : Paths) DeleteFileW(path.c_str());
            }
            bool Write(const std::wstring& path, const std::string& bytes)
            {
                const auto handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                    CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (handle == INVALID_HANDLE_VALUE) return false;
                // Capacity is reserved before creating any files. Add ownership
                // immediately after exclusive creation, never for somebody else's file.
                try { Paths.push_back(path); }
                catch (...) { CloseHandle(handle); DeleteFileW(path.c_str()); throw; }
                bool success = true;
                std::size_t offset = 0;
                while (offset < bytes.size())
                {
                    const auto size = static_cast<DWORD>(std::min<std::size_t>(bytes.size()-offset, 1024u*1024u));
                    DWORD written = 0;
                    if (!WriteFile(handle, bytes.data()+offset, size, &written, nullptr) || written != size)
                    { success = false; break; }
                    offset += written;
                }
                if (!FlushFileBuffers(handle)) success = false;
                if (!CloseHandle(handle)) success = false;
                return success;
            }
            bool WriteWav(const std::wstring& path, const std::vector<float>& samples, unsigned int sampleRate)
            {
                const auto bytes = WavReadWriter::EncodePcm16(samples, sampleRate);
                return bytes && Write(path, *bytes);
            }
        };
        AttemptFiles files;
        AudioPauseGuard pause{ host, {}, false, result };
        try
        {

		struct LoopSnapshot
		{
			std::wstring TemporaryPath;
			std::wstring FinalPath;
			std::vector<float> Samples;
		};

		struct MidiSnapshot
		{
			std::wstring TemporaryPath;
			std::wstring FinalPath;
			NativeMidiSidecar::Stream Stream;
		};

		if (exportDir.empty()) { result.Cancelled = true; return result; }

        std::error_code directoryError;
        if (!std::filesystem::is_directory(exportDir, directoryError) || directoryError)
        { appendError("Save folder is unavailable"); return result; }
        std::vector<wchar_t> volumePath(32768, L'\0');
        if (!GetVolumePathNameW(exportDir.c_str(), volumePath.data(), static_cast<DWORD>(volumePath.size())))
        { appendError("Cannot establish destination filesystem"); return result; }
        const auto driveType = GetDriveTypeW(volumePath.data());
        if (driveType != DRIVE_FIXED && driveType != DRIVE_REMOVABLE && driveType != DRIVE_RAMDISK)
        { appendError("Atomic save requires a local filesystem"); return result; }
        std::uint64_t maxVersion = 0;
        if (numbered)
        {
            for (const auto& entry : std::filesystem::directory_iterator(exportDir))
            {
                const auto name = entry.path().filename().wstring();
                if (name.size() < 13 || name.compare(0, 8, L"session-") || name.substr(name.size()-4) != L".jam") continue;
                const auto digits = name.substr(8, name.size()-12);
                if (digits.empty() || digits.find_first_not_of(L"0123456789") != std::wstring::npos) continue;
                std::uint64_t value = 0;
                for (auto digit : digits)
                {
                    if (value > (std::numeric_limits<std::uint64_t>::max() - (digit-L'0')) / 10)
                    { appendError("Session version exceeds numbering capacity"); return result; }
                    value = value * 10 + (digit-L'0');
                }
                maxVersion = std::max(maxVersion, value);
            }
        }
        if (maxVersion == std::numeric_limits<std::uint64_t>::max())
        { appendError("Session version numbering exhausted"); return result; }
        std::ostringstream version;
        version << "session-" << std::setw(4) << std::setfill('0') << (maxVersion + 1);
        const auto manifestStem = numbered ? version.str() : std::string("session");
        std::random_device random;
        std::ostringstream token;
        token << manifestStem << "-" << std::hex << GetCurrentProcessId() << "-" << random() << random();
        const auto assetPrefix = token.str() + "-";

		const auto sampleRate = (streamParams.SampleRate == 0u) ? userConfig.Audio.SampleRate : streamParams.SampleRate;

		io::JamFile jam;
		jam.Version = io::JamFile::VERSION_V;
		jam.Name = "export";
		// A portable .jam is deliberately local-only.  In particular, do not
		// capture the controller config here: it can contain credentials and live
		// remote timing has no meaning when restoring a local session.
		(void)ninjamController;
		jam.TimerTicks = 0;

		jam.GlobalMidiQuantStateValue = globalMidiQuantState;

		jam.TransportOffsetLoopFrac = transportOffsetLoopFrac;
		jam.Quantisation = utils::Timer::QUANTISE_OFF;

		std::vector<LoopSnapshot> loops;
		std::vector<MidiSnapshot> midiStreams;
		std::vector<FreezeFile::Asset> prints;
		const auto capture = [&](auto& entries, const auto& chain, const std::string& owner, double rate,
			const std::string& children = {}) {
			if (FreezeFile::Capture(prints, entries, chain, assetPrefix, owner, sampleRate, rate, children)) return true;
			result.Error = "Frozen rack busy or missing media: " + owner + ". Repair or retry Save.";
			return false;
		};

        {
            // A pending rack return may need another audio boundary. Reject
            // this attempt before pausing audio so the return can finish.
            std::scoped_lock lock(sceneMutex);
            if (VstSaveState::HasPendingRackWork(stations))
            {
                appendError(VstSaveState::PendingRackMessage);
                return result;
            }
        }
        if (!pause.Pause()) return result;
        const auto finishCapture = [&]()
        {
            pause.Resume();
            if (afterCapture)
            {
                std::string restoreError;
                const bool restored = afterCapture(restoreError);
                result.AudioResumed = result.AudioResumed && restored;
                if (!restored) appendError("Audio restoration failed: " + restoreError);
            }
        };
        if (beforeCapture)
        {
            std::string captureError;
            if (!beforeCapture(captureError))
            {
                appendError(captureError.empty() ? "Session capture is unavailable" : captureError);
                finishCapture();
                return result;
            }
        }
		// The lifecycle writer has excluded structural job work and audio/MIDI
		// readers are stopped. Plugin SDK calls may still pump window messages.
		std::shared_ptr<const VstSaveState> currentVstState;
		if (host && !vstState)
		{
			try { currentVstState = CaptureVstStateOnUiThread(stations, sceneMutex); }
			catch (const std::exception& error) { appendError(std::string("Could not capture VST state: ") + error.what()); }
			catch (...) { appendError("Could not capture VST state"); }
			if (!currentVstState)
			{
				if (result.Error.empty()) appendError("A VST rack is busy. Retry saving the Jam.");
				finishCapture();
				return result;
			}
			vstState = currentVstState.get();
		}
        const bool captured = [&]() -> bool
        {
			std::scoped_lock lock(sceneMutex);
			if (VstSaveState::HasPendingRackWork(stations))
			{
				appendError(VstSaveState::PendingRackMessage);
				return false;
			}
			if (vstState && vstState->Racks != VstSaveState::Topology(stations))
			{
				appendError("VST racks changed during state capture. Retry saving the Jam.");
				return false;
			}
			const vst::SavedStateLookup lookup = [vstState](const auto& plugin) { return vstState->States.at(&plugin); };
			const auto savedState = vstState ? &lookup : nullptr;
            if (host)
            {
                const auto rate = host->ObservePlaybackRate();
                if (!rate) { appendError("Playback timing snapshot unavailable"); return false; }
                jam.PlaybackRate = rate->Target;
            }
            if(quantisation.LocalMasterTimingPending())
            {
                appendError("Wait for the master change before saving");
                return false;
            }
            jam.ChosenMaster=quantisation.ExportChosenMasterReference(stations);
            jam.QuantiseSamps = quantisation.EffectiveSamps();
            jam.GlobalPhaseOffsetSamps = quantisation.GlobalPhaseOffsetSamps();
            jam.DefaultMidiQuantFraction = quantisation.DefaultMidiQuantisationFraction();
            jam.MasterAudioLoopId = quantisation.MasterAudioLoopId();
		if (groups)
		{
			for (std::size_t slot = 1u; slot <= 9u; ++slot)
			{
				if (const auto snapshot = groups->Mute.Get(slot)) jam.MuteGroups[slot - 1u] = *snapshot;
				if (const auto snapshot = groups->Selection.Get(slot)) jam.SelectionGroups[slot - 1u] = *snapshot;
			}
			if (const auto active = groups->Mute.ActiveSlot()) jam.MuteActiveGroup = static_cast<unsigned int>(*active - 1u);
			if (const auto active = groups->Selection.ActiveSlot()) jam.SelectionActiveGroup = static_cast<unsigned int>(*active - 1u);
		}

			const auto clock = quantisation.Clock();
			const auto hasSavedLoopContent = std::any_of(stations.begin(), stations.end(),
				[](const std::shared_ptr<Station>& station)
				{
					if (!station || station->IsRemote())
                        return false;
					const auto& takes = station->GetLoopTakes();
					return std::any_of(takes.begin(), takes.end(), [](const std::shared_ptr<LoopTake>& take)
						{ return take && (!take->GetLoops().empty() || !take->GetMidiLoops().empty()); });
				});
			if (!hasSavedLoopContent)
				jam.TransportInitialised = false;
			else if (clock && clock->SeedSourceLength() != 0ul)
			{
				jam.MasterLengthSamps = clock->SeedSourceLength();
				jam.MasterRecordingPlaybackRate = clock->MasterRecordingPlaybackRate();
                jam.MasterBeatsPerInterval = clock->MasterBeatsPerInterval();
				jam.AbsoluteSamplePos = clock->AbsoluteSamplePos();
				jam.Quantisation = clock->Quantisation();
				if (host)
					if (const auto local = host->LocalMasterReferenceForSaveAfterReadersStopped())
					{
						jam.AbsoluteSamplePos = clock->LoopCount() * local->Length
							+ static_cast<std::uint64_t>(clock->SampOffset()) * local->Length / clock->SeedSourceLength();
						jam.MasterLengthSamps = local->Length;
						jam.QuantiseSamps = local->Grain;
						jam.MasterBeatsPerInterval = local->Bpi;
						jam.MasterRecordingPlaybackRate = local->RecordingRate;
						jam.Quantisation = local->Quantisation;
					}
			}
			else
			{
				std::cout << "Export: local master timer is not initialised" << std::endl;
	            result.Error = "Session capture failed"; return false;
			}

			for (std::size_t stationIndex = 0u; stationIndex < stations.size(); ++stationIndex)
			{
				const auto& station = stations[stationIndex];
				if (!station)
					continue;
				if (station->IsRemote())
					continue;

				engine::FreezeOperation::CheckBeforeSave(*station);
				io::JamFile::Station jamStation;
				jamStation.Id = station->Id();
				jamStation.Name = station->Name();
				jamStation.StationType = 0;
				jamStation.MasterLevel = station->MasterLevelForExport();
				jamStation.BusLevels = station->BusLevelsForExport();
				jamStation.VstChain = station->VstEntries(savedState);
				jamStation.RackMode = station->LiveRacks().RackMode();
				jamStation.RackTemplate = station->LiveRacks().RackTemplate();
				jamStation.SharedTemplateRoutes = station->SharedTemplateRoutes();
				auto liveTakeRacks = station->LiveRacks().LiveRackEntriesAfterReadersStopped(base::DEPTH_LOOPTAKE, savedState);
				auto liveLoopRacks = station->LiveRacks().LiveRackEntriesAfterReadersStopped(base::DEPTH_LOOP, savedState);
				if (!liveTakeRacks || !liveLoopRacks
					|| !station->LiveRacks().CaptureActiveRackAfterReadersStopped(savedState, jamStation.ActiveRack))
				{
					appendError("A live VST rack was busy during state capture. Retry saving the Jam.");
					return false;
				}
				jamStation.LiveTakeRacks = std::move(*liveTakeRacks);
				jamStation.LiveLoopRacks = std::move(*liveLoopRacks);
				jamStation.StationPhaseOffsetSamps = station->StationPhaseOffsetSamps();
				jamStation.Muted = station->RetainedMuted();
				jamStation.AllowedMidiChannels = station->AllowedMidiChannels();
				jamStation.MidiChannelRoutes = station->MidiChannelRoutes();
				jamStation.AudioRoutes = station->SnapshotAudioRoutesForExport();
				jamStation.HasAudioRoutes = true;
                if (numbered) for (auto& routes : jamStation.AudioRoutes)
                    std::erase_if(routes, [&](auto channel) { return channel >= streamParams.NumOutputChannels; });

				std::optional<ExportAutomationTargets> stationTargets;

				const auto& takes = station->GetLoopTakes();
				for (std::size_t takeIndex = 0u; takeIndex < takes.size(); ++takeIndex)
				{
					const auto& take = takes[takeIndex];
					if (!take)
						continue;
					io::JamFile::LoopTake jamTake;
					jamTake.Id = take->Id();
					jamTake.Name = take->Id();
					jamTake.Muted = take->Tweakable::IsMuted();
					jamTake.ReplacementMuted = take->IsReplacementMuted();
					jamTake.ReplacementSourceTakeId = take->SourceId();
					const auto recordingGeometry = take->RecordingGeometry();
					jamTake.RecordingMasterLengthSamps = recordingGeometry.IntervalLengthSamps;
					jamTake.RecordingPlaybackRate = take->RecordingPlaybackRate();
					jamTake.RecordingBeatsPerInterval = recordingGeometry.Bpi;
					jamTake.MasterLevel = take->MasterLevelForExport();
					auto busLevels = take->BusLevelsForExport();
					jamTake.VstChain = take->VstEntries(savedState);
					jamTake.CapturedMidiStreamId = take->CapturedMidiStreamId();
					jamTake.AllowedMidiChannels = take->AllowedMidiChannels();
					jamTake.MidiChannelRoutes = take->MidiChannelRoutes();
					jamTake.MidiQuantEnabled = take->MidiQuantisation().Enabled;
					jamTake.MidiQuantFraction = midi::MidiQuantisation::FractionIndex(take->MidiQuantisation().Fraction);
					jamTake.TakePhaseOffsetSamps = take->MidiQuantisation().PhaseOffsetSamps;
					auto audioRoutes = take->SnapshotAudioRoutesForExport();
					jamTake.HasAudioRoutes = true;

					std::vector<std::size_t> emittedLoopIndices;

					const auto& audioLoops = take->GetLoops();
					for (std::size_t loopIndex = 0u; loopIndex < audioLoops.size(); ++loopIndex)
					{
						const auto& loop = audioLoops[loopIndex];
						if (!loop)
							continue;
						const auto stem = assetPrefix + "s" + std::to_string(stationIndex) + "_t" + std::to_string(takeIndex)
							+ "_a" + std::to_string(loopIndex);
						const auto wavFilename = stem + ".wav";

						auto samples = loop->ExportSamples(true);
						if (samples.empty()) continue;
						auto jamLoop = loop->ToJamFile(wavFilename, savedState);
						jamLoop.ReplacementAuditioned = jamTake.ReplacementMuted && !loop->Mixer()->IsCaptureSourceMuted();
						if (loop->LoopLength()) jamLoop.BodyPlayIndex = static_cast<unsigned long>(ninjam::PositiveModulo(
							static_cast<std::int64_t>(jamLoop.BodyPlayIndex) + take->SavedSharedPlaybackOffset(), loop->LoopLength()));
						if (!capture(jamLoop.VstChain, loop->PreparedVstChain(), jamLoop.Id, jamTake.RecordingPlaybackRate,
							FreezeFile::Routes(jamLoop.MidiChannelRoutes, jamLoop.AllowedMidiChannels))) return false;
						jamTake.Loops.push_back(std::move(jamLoop));
						emittedLoopIndices.push_back(loopIndex);
						// Route rows and audio mixer levels follow emitted loop ordinals.
						if (loopIndex < audioRoutes.size())
						{
							auto& routes = audioRoutes[loopIndex];
							if (numbered)
								std::erase_if(routes, [&](auto channel) { return channel >= station->NumBusChannels(); });
							jamTake.AudioRoutes.push_back(std::move(routes));
						}
						if (loopIndex < busLevels.size()) jamTake.BusLevels.push_back(busLevels[loopIndex]);

						LoopSnapshot snap;
						snap.FinalPath = exportDir + L"\\" + utils::DecodeUtf8(wavFilename);
						snap.TemporaryPath = snap.FinalPath + L".tmp.wav";
						snap.Samples = std::move(samples);
						loops.push_back(std::move(snap));
					}

					if (audioLoops.empty()) jamTake.BusLevels = std::move(busLevels);
					LoopTake::MidiExportState midiExport;
					if (!take->SnapshotMidiForExport(midiExport, savedState))
					{
						std::cout << "Export: could not snapshot MIDI take " << take->Id() << std::endl;
			            result.Error = "Session capture failed"; return false;
					}
					jamTake.MidiPlayIndex = midiExport.PlayIndex;
					jamTake.MidiSourcePosition = midiExport.SourcePosition;
					jamTake.MidiPlayLength = midiExport.LoopLengthSamps;
					jamTake.MidiQuantTransportStart = midiExport.QuantisationTransportStartSamps;
					if (midiExport.BaseIntervalSamps > 0u && midiExport.BaseDivisions > 0u)
					{
						jamTake.BaseIntervalSamps = midiExport.BaseIntervalSamps;
						jamTake.BaseDivisions = midiExport.BaseDivisions;
					}

					std::optional<ExportAutomationTargets> childTargets;
					for (std::size_t streamIndex = 0u; streamIndex < midiExport.Streams.size(); ++streamIndex)
					{
						const auto& stream = midiExport.Streams[streamIndex];
						const auto stem = assetPrefix + "s" + std::to_string(stationIndex) + "_t" + std::to_string(takeIndex)
							+ "_m" + std::to_string(streamIndex);
						const auto filename = stem + ".jammidi";
						NativeMidiSidecar::Stream sidecar;
						sidecar.LogicalLength = stream.Loop.LoopLengthSamps;
						sidecar.AutomationGlobalSampleOrigin = stream.Loop.AutomationGlobalSampleOrigin;
						sidecar.Events.reserve(stream.Loop.EventCount);
						for (std::size_t eventIndex = 0u; eventIndex < stream.Loop.EventCount; ++eventIndex)
						{
							const auto& event = stream.Loop.Events[eventIndex];
							sidecar.Events.push_back({ event.sampleOffset, event.status, event.data1, event.data2, event.flags });
						}
						for (const auto& exportedLane : stream.Loop.AutomationLanes)
						{
							if (exportedLane.MatchKey == midi::AutomationMapping::kInactive)
								continue;
							io::JamFile::AutomationLane lane;
							lane.Mapping = exportedLane.MatchKey == midi::AutomationMapping::MakeEditorMatchKey() ?
								io::JamFile::AutomationLane::MappingType::Editor :
								io::JamFile::AutomationLane::MappingType::Cc;
							lane.Channel = static_cast<std::uint8_t>((exportedLane.MatchKey >> 8u) & 0xffu);
							lane.Controller = static_cast<std::uint8_t>(exportedLane.MatchKey & 0xffu);
							lane.TargetParameterIndex = exportedLane.TargetParameterIndex;
							if (!childTargets)
							{
								if (!stationTargets)
									stationTargets.emplace().AddRack(*station, jamStation.VstChain, "station");
								childTargets.emplace().AddTake(*take, jamTake, emittedLoopIndices);
							}
							if (!childTargets->Resolve(exportedLane, *stationTargets, lane))
							{
								std::cout << "Export: unresolved automation target in take " << take->Id() << std::endl;
					            result.Error = "Session capture failed"; return false;
							}
							lane.Points.reserve(exportedLane.PointCount);
							for (std::size_t pointIndex = 0u; pointIndex < exportedLane.PointCount; ++pointIndex)
								lane.Points.push_back({ exportedLane.Points[pointIndex].first, exportedLane.Points[pointIndex].second });
							sidecar.Lanes.push_back(std::move(lane));
						}
						jamTake.MidiStreams.push_back({ filename, stream.Channel, stream.Device,
							stream.Loop.LoopLengthSamps, stream.Loop.AutomationGlobalSampleOrigin });
						auto& manifestStream = jamTake.MidiStreams.back();
						manifestStream.Id = stream.Id;
						manifestStream.Rack = stream.Rack;
						if (manifestStream.Rack)
							for (const auto& rack : take->MidiStreamRacks())
								if (rack.Stream && rack.Stream->Id() == stream.Id
									&& !capture(manifestStream.Rack->Entries, rack.Chain, stream.Id, jamTake.RecordingPlaybackRate))
									return false;
						const auto& overrides = stream.Loop.LoopQuantisation;
						manifestStream.MidiQuantEnabled = overrides.Enabled;
						if (overrides.Fraction)
							manifestStream.MidiQuantFraction = midi::MidiQuantisation::FractionIndex(*overrides.Fraction);
						manifestStream.PhaseOffsetSamps = overrides.PhaseOffsetSamps;

						MidiSnapshot midiSnapshot;
						midiSnapshot.FinalPath = exportDir + L"\\" + utils::DecodeUtf8(filename);
						midiSnapshot.TemporaryPath = midiSnapshot.FinalPath + L".tmp";
						midiSnapshot.Stream = std::move(sidecar);
						midiStreams.push_back(std::move(midiSnapshot));
					}

					if (!capture(jamTake.VstChain, take->PreparedVstChain(), jamTake.Id, jamTake.RecordingPlaybackRate,
						FreezeFile::Children(jamTake))) return false;
					jamStation.LoopTakes.push_back(std::move(jamTake));
				}

				const auto busRack = engine::FreezeOperation::StationChain(*station);
				const auto anchor = busRack ? busRack->Freeze().Layout().TakeIndex : 0u;
				const auto stationRate = anchor < jamStation.LoopTakes.size() ? jamStation.LoopTakes[anchor].RecordingPlaybackRate : 1.0;
				if (!capture(jamStation.VstChain, busRack, jamStation.Id,
					stationRate,
					FreezeFile::Children(jamStation))) return false;
				jam.Stations.push_back(std::move(jamStation));
			}
			if (rigSnapshot)
			{
				for (const auto& runtime : rigSnapshot->Triggers)
				{
					if (!runtime.Instance || runtime.Id.empty())
						continue;
					io::JamFile::TriggerHistory history;
					history.TriggerId = runtime.Id;
					for (const auto& take : runtime.Instance->GetTakes())
						history.Takes.push_back({ static_cast<unsigned int>(take.SourceType), take.SourceTakeId, take.TargetTakeId });
					if (!history.Takes.empty())
						jam.TriggerHistories.push_back(std::move(history));
				}
			}
            return true;
        }();
        finishCapture();
        if (!captured) return result;

		if (jam.Stations.empty())
		{
			std::cout << "Export: nothing to export" << std::endl;
            appendError("Session capture or serialization failed"); return result;
		}

		if (!prints.empty()) jam.FormatMajor = 1u;
		std::stringstream jamStream;
		std::string serializationError;
		if (!io::JamFile::ToStream(jam, jamStream, &serializationError))
		{
			std::cout << "Export: failed to serialize session.jam: " << serializationError << std::endl;
            appendError("Session serialization failed: " + serializationError); return result;
		}

        // Audio has resumed before serialization and all disk work.
        // Manifest text is reparsed to verify schema before any publication.
        std::stringstream validation(jamStream.str());
        if (!JamFile::FromStream(std::move(validation)))
        { appendError("Serialized session failed validation"); return result; }
        files.Paths.reserve(loops.size() * 2 + midiStreams.size() * 2 + prints.size() + 1);
        for (const auto& print : prints)
        {
            const auto path = exportDir + L"\\" + utils::DecodeUtf8(print.File);
            if (!files.Write(path, print.Bytes()))
            { appendError("Failed writing frozen rack"); return result; }
        }
        for (const auto& loop : loops)
        {
            if (!files.WriteWav(loop.TemporaryPath, loop.Samples, sampleRate))
            { appendError("Failed writing WAV asset"); return result; }
        }
        for (const auto& midi : midiStreams)
        {
            std::stringstream bytes;
            std::string error;
            if (!NativeMidiSidecar::ToStream(midi.Stream, bytes, &error))
            { appendError("Failed serializing MIDI asset: " + error); return result; }
            if (!files.Write(midi.TemporaryPath, bytes.str()))
            { appendError("Failed writing MIDI asset"); return result; }
        }
        const auto jamPath = exportDir + L"\\" + utils::DecodeUtf8(manifestStem + ".jam");
        const auto temporaryJamPath = exportDir + L"\\" + utils::DecodeUtf8(assetPrefix + "manifest.tmp");
        if (!files.Write(temporaryJamPath, jamStream.str()))
        { appendError("Failed writing session manifest"); return result; }
        for (const auto& loop : loops)
        {
            if (!MoveFileExW(loop.TemporaryPath.c_str(), loop.FinalPath.c_str(), MOVEFILE_WRITE_THROUGH))
            { appendError("Failed publishing WAV asset"); return result; }
            try { files.Paths.push_back(loop.FinalPath); }
            catch (...) { DeleteFileW(loop.FinalPath.c_str()); throw; }
        }
        for (const auto& midi : midiStreams)
        {
            if (!MoveFileExW(midi.TemporaryPath.c_str(), midi.FinalPath.c_str(), MOVEFILE_WRITE_THROUGH))
            { appendError("Failed publishing MIDI asset"); return result; }
            try { files.Paths.push_back(midi.FinalPath); }
            catch (...) { DeleteFileW(midi.FinalPath.c_str()); throw; }
        }
        result.Path = jamPath;
        // Same-directory move, without REPLACE_EXISTING or COPY_ALLOWED: a
        // competing saver cannot replace an existing numbered version.
        if (!MoveFileExW(temporaryJamPath.c_str(), jamPath.c_str(), MOVEFILE_WRITE_THROUGH))
        { appendError("Manifest commit failed (possible version collision); retry Save"); return result; }
        files.Committed = true;
        result.Success = true;
        return result;
        }
        catch (const std::exception& error)
        {
            pause.Resume();
            result.Error += std::string("; session export failed: ") + error.what();
            return result;
        }
        catch (...)
        {
            pause.Resume();
            result.Error += "; session export failed";
            return result;
        }
    }
}
