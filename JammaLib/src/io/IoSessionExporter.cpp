#include "stdafx.h"
#include "IoSessionExporter.h"
#include "../utils/PathUtils.h"
#include "FreezeFile.h"
#include "../engine/FreezeOperation.h"
#include "VstSaveState.h"
#include <unordered_map>
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <new>
#include <random>
#include <sstream>
#include <string_view>
#include <tuple>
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
	class SavedSidecarSource
	{
	public:
		// Inspect the opened entry and prevent writers and renames until its
		// handle is closed. OPEN_REPARSE_POINT prevents following a leaf redirect.
		struct CloseFile
		{
			void operator()(void* handle) const noexcept { CloseHandle(handle); }
		};
		using ReadHandle = std::unique_ptr<void, CloseFile>;

		static std::filesystem::path NormalizedPath(HANDLE handle)
		{
			std::array<wchar_t, MAX_PATH> name;
			const auto size = GetFinalPathNameByHandleW(handle, name.data(),
				static_cast<DWORD>(name.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
			if (!size) return {};
			if (size < name.size())
				return std::filesystem::path(std::wstring_view(name.data(), size));
			std::vector<wchar_t> longName(size);
			const auto length = GetFinalPathNameByHandleW(handle, longName.data(),
				size, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
			if (!length || length >= size) return {};
			return std::filesystem::path(std::wstring_view(longName.data(), length));
		}

		static ReadHandle OpenDirectory(const std::filesystem::path& path)
		{
			const auto handle = CreateFileW(path.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
				FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
			if (handle == INVALID_HANDLE_VALUE) return {};
			ReadHandle directory(handle);
			BY_HANDLE_FILE_INFORMATION info{};
			if (GetFileType(handle) != FILE_TYPE_DISK || !GetFileInformationByHandle(handle, &info)
				|| !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
				return {};
			return directory;
		}

		static ReadHandle OpenOrdinaryFile(const std::filesystem::path& path)
		{
			const auto handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
				nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
			if (handle == INVALID_HANDLE_VALUE) return {};
			ReadHandle file(handle);
			BY_HANDLE_FILE_INFORMATION info{};
			if (GetFileType(handle) != FILE_TYPE_DISK || !GetFileInformationByHandle(handle, &info)
				|| (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))
				|| info.nNumberOfLinks != 1)
				return {};
			// Reject short-name and other path aliases. The loader must reopen
			// the very same directory entry by the persisted filename.
			if (NormalizedPath(handle) != path) return {};
			return file;
		}

		static std::optional<JamFile> ReadManifest(const std::filesystem::path& path) try
		{
			if (path.empty()) return {};
			const auto file = OpenOrdinaryFile(path);
			if (!file) return {};
			// An oversized prior manifest only limits reuse. It does not
			// prevent a new Save from capturing and writing the current session.
			constexpr std::uint64_t maxCandidateBytes = 64u * 1024u * 1024u;
			LARGE_INTEGER size{};
			if (!GetFileSizeEx(file.get(), &size)
				|| static_cast<std::uint64_t>(size.QuadPart) > maxCandidateBytes)
				return {};
			std::array<char, 64u * 1024u> chunk;
			std::stringstream bytes;
			DWORD received = 0;
			do
			{
				if (!ReadFile(file.get(), chunk.data(), static_cast<DWORD>(chunk.size()), &received, nullptr))
					return {};
				if (!bytes.write(chunk.data(), received)) return {};
			} while (received);
			return JamFile::FromStream(std::move(bytes));
		}
		catch (const std::exception&) { return {}; }

		template<typename Entry>
		static auto UniqueIds(const std::vector<Entry>* entries)
		{
			std::unordered_map<std::string_view, const Entry*> ids;
			if (!entries) return ids;
			ids.reserve(entries->size());
			for (const auto& entry : *entries)
			{
				if (entry.Id.empty()) continue;
				const auto [match, inserted] = ids.emplace(entry.Id, &entry);
				if (!inserted) match->second = nullptr;
			}
			return ids;
		}

		template<typename Entry>
		static const Entry* Match(const std::unordered_map<std::string_view, const Entry*>& current,
			const std::unordered_map<std::string_view, const Entry*>& previous, const Entry& entry)
		{
			const auto match = previous.find(entry.Id);
			return match != previous.end() && current.at(entry.Id) == &entry ? match->second : nullptr;
		}

		static ReadHandle Verify(const std::filesystem::path& directory, const std::string& name,
			std::string_view encoded) try
		{
			if (name.empty() || name.back() == '.' || name.back() == ' '
				|| name.find_first_of("\\/:<>|\"?*") != std::string::npos
				|| std::ranges::any_of(name, [](unsigned char ch) { return ch < 32; }))
				return {};
			const auto filename = utils::DecodeUtf8(name);
			if (filename.empty() || utils::EncodeUtf8(filename) != name || IsDosDeviceName(filename)) return {};
			auto file = OpenOrdinaryFile(directory / filename);
			LARGE_INTEGER length{};
			if (!file || !GetFileSizeEx(file.get(), &length)
				|| static_cast<std::uint64_t>(length.QuadPart) != encoded.size())
				return {};

			std::array<char, 64u * 1024u> chunk;
			while (!encoded.empty())
			{
				const auto count = static_cast<DWORD>(std::min(encoded.size(), chunk.size()));
				DWORD received = 0;
				if (!ReadFile(file.get(), chunk.data(), count, &received, nullptr) || received != count
					|| encoded.substr(0, count) != std::string_view(chunk.data(), count))
					return {};
				encoded.remove_prefix(count);
			}
			return file;
		}
		catch (const std::exception&) { return {}; }

	private:
		static bool IsDosDeviceName(std::wstring_view filename)
		{
			auto stem = filename.substr(0, filename.find(L'.'));
			while (!stem.empty() && stem.back() == L' ') stem.remove_suffix(1);
			const auto equals = [](std::wstring_view left, std::wstring_view right)
			{
				return CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
					right.data(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
			};
			for (const auto device : {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"})
				if (equals(stem, device)) return true;
			return stem.size() == 4 && (equals(stem.substr(0, 3), L"COM") || equals(stem.substr(0, 3), L"LPT"))
				&& std::wstring_view(L"123456789\u00B9\u00B2\u00B3").find(stem.back()) != std::wstring_view::npos;
		}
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
		const std::vector<std::shared_ptr<Station>>& stations, std::mutex& sceneMutex, bool playbackOnly)
	{
		auto saved = std::make_shared<VstSaveState>();
		{
			std::scoped_lock lock(sceneMutex);
			if (VstSaveState::HasPendingRackWork(stations)) return {};
			saved->Racks = VstSaveState::Topology(stations, playbackOnly);
		}
		// SDK calls may pump editor/window messages. Snapshot handles under the
		// Scene lock and release it before the first editor-owned state read.
		for (const auto& rack : saved->Racks)
			for (const auto& slot : rack.Slots)
			{
				if (!slot.Plugin || saved->States.contains(slot.Plugin.get())) continue;
				std::vector<std::uint8_t> state;
				if (slot.Plugin->ControlsPending() || !slot.Plugin->TryReadStateOnUiThread(state) ||
					slot.Plugin->ControlsPending()) return {};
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
            ninjamController, exportDir, false, {}, {}, groups, nullptr, {}).Success;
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
		const VstSaveState* vstState, const std::function<bool()>& playbackRequested)
    {
        return ExportToDirectory(stations, rigSnapshot, quantisation, globalMidiQuantState,
            transportOffsetLoopFrac, userConfig, streamParams, host, sceneMutex,
            ninjamController, exportDir, true, afterCapture, beforeCapture, groups, vstState, playbackRequested);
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
		const VstSaveState* vstState, const std::function<bool()>& playbackRequested)
    {
        ExportResult result;
        const auto appendError = [&](const std::string& error)
        {
            if (!result.Error.empty()) result.Error += "; ";
            result.Error += error;
        };
        struct AudioPauseGuard
        {
            audio::AudioHost* Host;
            const std::function<bool()>& PlaybackRequested;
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
                    Result.AudioResumed = Host->EndQuiescence(State, error, PlaybackRequested);
                    if (!Result.AudioResumed) Result.Error += "; audio restoration failed: " + error;
                }
                catch (...)
                {
                    Result.AudioResumed = false;
                    // Keep the failure flag even if formatting/allocation failed.
                }
            }
        };
        AudioPauseGuard pause{ host, playbackRequested, {}, false, result };
        try
        {
        const auto destination = PrepareDestination(exportDir, numbered, result);
        if (!destination) return result;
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

        (void)ninjamController;
        auto publication = CaptureForPublication(stations, rigSnapshot, quantisation, globalMidiQuantState,
            transportOffsetLoopFrac, userConfig, streamParams, host, sceneMutex, destination, groups, result, vstState);
        finishCapture();
        if (publication)
        {
            auto file = publication();
            result.Success = file.Success;
            result.Path = std::move(file.Path);
            if (!file.Success) appendError(file.Error);
        }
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

    class IoSessionExporter::PreparedDestination
    {
    public:
        SavedSidecarSource::ReadHandle DirectoryHandle;
        std::filesystem::path Directory;
        std::filesystem::path PlainDirectory;
        std::filesystem::path PreviousManifest;
        std::string ManifestStem;
        std::string AssetPrefix;
        bool Numbered;
    };

    std::shared_ptr<const IoSessionExporter::PreparedDestination> IoSessionExporter::PrepareDestination(
        const std::wstring& exportDir, bool numbered, ExportResult& result) try
    {
        const auto appendError = [&](const std::string& error)
        {
            if (!result.Error.empty()) result.Error += "; ";
            result.Error += error;
        };
        SavedSidecarSource::ReadHandle directoryHandle;
		if (exportDir.empty()) { result.Cancelled = true; return {}; }

        std::error_code directoryError;
        std::filesystem::path directory(utils::ToVerbatimPath(std::filesystem::absolute(exportDir).wstring()));
        if (!std::filesystem::is_directory(directory, directoryError) || directoryError)
        { appendError("Save folder is unavailable"); return {}; }
        std::filesystem::path plainDirectory;
        // Use the resolved directory for both selection and publication. A
        // redirected folder picked by the user can otherwise change targets
        // while the selected sidecar handles are still locked in the old one.
        std::filesystem::path resolvedDirectory;
        if (numbered)
        {
            directoryHandle = SavedSidecarSource::OpenDirectory(directory);
            if (directoryHandle)
                resolvedDirectory = SavedSidecarSource::NormalizedPath(directoryHandle.get());
            if (resolvedDirectory.empty())
            { appendError("Cannot resolve save folder"); return {}; }
            directory = resolvedDirectory;
            const auto& path = directory.native();
            if (path.starts_with(L"\\\\?\\") && path.size() >= 7u && path[5] == L':' && path[6] == L'\\')
            {
                std::filesystem::path plainPath(path.substr(4));
                const auto normalHandle = SavedSidecarSource::OpenDirectory(plainPath);
                if (normalHandle && SavedSidecarSource::NormalizedPath(normalHandle.get()) == directory)
                    plainDirectory = std::move(plainPath);
            }
        }
        std::vector<wchar_t> volumePath(32768, L'\0');
        if (!GetVolumePathNameW(directory.c_str(), volumePath.data(), static_cast<DWORD>(volumePath.size())))
        { appendError("Cannot establish destination filesystem"); return {}; }
        const auto driveType = GetDriveTypeW(volumePath.data());
        if (driveType != DRIVE_FIXED && driveType != DRIVE_REMOVABLE && driveType != DRIVE_RAMDISK)
        { appendError("Atomic save requires a local filesystem"); return {}; }
        std::uint64_t maxVersion = 0;
        std::filesystem::path previousManifest;
        bool ambiguousVersion = false;
        if (numbered)
        {
            for (const auto& entry : std::filesystem::directory_iterator(directory))
            {
                const auto name = entry.path().filename().wstring();
                if (name.size() < 13 || name.compare(0, 8, L"session-") || name.substr(name.size()-4) != L".jam") continue;
                const auto digits = name.substr(8, name.size()-12);
                if (digits.empty() || digits.find_first_not_of(L"0123456789") != std::wstring::npos) continue;
                std::uint64_t value = 0;
                for (auto digit : digits)
                {
                    if (value > (std::numeric_limits<std::uint64_t>::max() - (digit-L'0')) / 10)
                    { appendError("Session version exceeds numbering capacity"); return {}; }
                    value = value * 10 + (digit-L'0');
                }
                if (value > maxVersion || previousManifest.empty())
                {
                    maxVersion = value;
                    previousManifest = entry.path();
                    ambiguousVersion = false;
                }
                else if (value == maxVersion)
                    ambiguousVersion = true;
            }
        }
        if (maxVersion == std::numeric_limits<std::uint64_t>::max())
        { appendError("Session version numbering exhausted"); return {}; }
        std::ostringstream version;
        version << "session-" << std::setw(4) << std::setfill('0') << (maxVersion + 1);
        const auto manifestStem = numbered ? version.str() : std::string("session");
        std::random_device random;
        std::ostringstream token;
        token << manifestStem << "-" << std::hex << GetCurrentProcessId() << "-" << random() << random();
        const auto assetPrefix = token.str() + "-";

        return std::make_shared<PreparedDestination>(PreparedDestination{
            std::move(directoryHandle), std::move(directory), std::move(plainDirectory),
            !ambiguousVersion ? std::move(previousManifest) : std::filesystem::path{},
            manifestStem, assetPrefix, numbered});
    }
    catch (const std::exception& error)
    {
        result.Error = std::string("Save destination preflight failed: ") + error.what();
        return {};
    }

    class IoSessionExporter::CapturedSession
    {
    public:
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

        std::shared_ptr<const PreparedDestination> Destination;
        JamFile Jam;
        std::vector<LoopSnapshot> Loops;
        std::vector<MidiSnapshot> MidiStreams;
        // Pin completed prints while publication encodes them after audio resumes.
        std::vector<FreezeFile::Asset> Prints;
        unsigned int SampleRate = 0;
    };

    IoSessionExporter::Publication IoSessionExporter::CaptureForPublication(
        const std::vector<std::shared_ptr<Station>>& stations,
        const std::shared_ptr<const engine::RigSnapshot>& rigSnapshot,
        const engine::Quantiser& quantisation,
        JamFile::GlobalMidiQuantState globalMidiQuantState,
        double transportOffsetLoopFrac,
        const UserConfig& userConfig,
        const audio::AudioStreamParams& streamParams,
        audio::AudioHost* host,
        std::mutex& sceneMutex,
        std::shared_ptr<const PreparedDestination> destination,
        const engine::PerformanceGroups* groups,
        ExportResult& result,
        const VstSaveState* vstState)
    {
        const auto appendError = [&](const std::string& error)
        {
            if (!result.Error.empty()) result.Error += "; ";
            result.Error += error;
        };
        if (!destination)
        {
            appendError("Save destination has not been prepared");
            return {};
        }
        auto capture = std::make_unique<CapturedSession>();
        capture->Destination = std::move(destination);
        const auto& directory = capture->Destination->Directory;
        const auto& assetPrefix = capture->Destination->AssetPrefix;
        const auto numbered = capture->Destination->Numbered;
		capture->SampleRate = (streamParams.SampleRate == 0u) ? userConfig.Audio.SampleRate : streamParams.SampleRate;

		auto& jam = capture->Jam;
		jam.Version = io::JamFile::VERSION_V;
		jam.Name = "export";
		// A portable .jam is deliberately local-only.  In particular, do not
		// capture the controller config here: it can contain credentials and live
		// remote timing has no meaning when restoring a local session.
		jam.TimerTicks = 0;

		jam.GlobalMidiQuantStateValue = globalMidiQuantState;

		jam.TransportOffsetLoopFrac = transportOffsetLoopFrac;
		jam.Quantisation = utils::Timer::QUANTISE_OFF;

		auto& loops = capture->Loops;
		auto& midiStreams = capture->MidiStreams;
		const auto capturePrint = [&](auto& entries, const auto& chain, const std::string& owner, double rate,
			const std::string& children = {}) {
			if (FreezeFile::Capture(capture->Prints, entries, chain, assetPrefix, owner, capture->SampleRate, rate, children)) return true;
			result.Error = "Frozen rack busy or missing media: " + owner + ". Repair or retry Save.";
			return false;
		};

		// The lifecycle writer has excluded structural job work and audio/MIDI
		// readers are stopped. Plugin SDK calls may still pump window messages.
		std::shared_ptr<const VstSaveState> currentVstState;
		const auto wet = host ? host->Fx.Current() : nullptr;
		const auto master = host ? host->Master.Current() : nullptr;
		if (host && (!host->Fx.Capture(jam.Fx) || !host->Master.Capture(jam.Master)))
		{
			appendError("FX A or Master has pending edits or unreadable state. Resume processing or repair the rack and retry Save.");
			return {};
		}
		if (host && !vstState)
		{
			try { currentVstState = CaptureVstStateOnUiThread(stations, sceneMutex); }
			catch (const std::exception& error) { appendError(std::string("Could not capture VST state: ") + error.what()); }
			catch (...) { appendError("Could not capture VST state"); }
			if (!currentVstState)
			{
				if (result.Error.empty()) appendError("A VST rack is busy. Retry saving the Jam.");
				return {};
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
			if (host && (wet != host->Fx.Current() || master != host->Master.Current() ||
				(wet && wet->Chain->PendingProgramEdits()) || (master && master->Chain->PendingProgramEdits())))
			{
				appendError("FX A or Master changed during capture. Resume processing and retry Save.");
				return false;
			}
			const auto pendingInsert = [&](const audio::SendGain& gain) {
				if (!host || !gain.PendingInsertAfterDrain(host->Fx.Automation.Receipts)) return false;
				appendError("A recorded send or trim is pending. Resume processing with FX A and the source enabled, then retry Save.");
				return true;
			};
			if (host && (pendingInsert(host->Fx.Trim) || pendingInsert(host->Fx.MonitorSend))) return false;
			if (vstState) for (const auto& rack : vstState->Racks)
				for (const auto& slot : rack.Slots) if (slot.Plugin && slot.Plugin->ControlsPending())
				{
					appendError("A performance control is pending. Resume processing and retry Save.");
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
                jam.MasterOutputGain = host->OutputGain();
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
				if (pendingInsert(station->FxSend)) return false;
				jamStation.FxSend = station->FxSend.Value();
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
				jamStation.StereoLinks = station->GetStereoLinks();
				jamStation.DisabledAutoLinks = station->GetDisabledAutoLinks();
				jamStation.HasAudioRoutes = true;
				if (numbered)
				{
					audio::StereoLayout::Trim(jamStation.AudioRoutes, jamStation.StereoLinks,
						streamParams.NumOutputChannels);
				}

				std::optional<ExportAutomationTargets> stationTargets;

				auto ordered = station->CopyTakesForExport();
				if (!ordered) { appendError("Take membership changed. Retry saving the Jam."); return false; }
				const auto& takes = ordered->Storage;
				for (std::size_t takeIndex = 0u; takeIndex < takes.size(); ++takeIndex)
				{
					const auto& take = takes[takeIndex];
					if (!take)
						continue;
					io::JamFile::LoopTake jamTake;
					jamTake.Id = take->Id();
					if (pendingInsert(take->FxSend)) return false;
					for (const auto& loop : take->GetLoops())
						if (loop && pendingInsert(loop->FxSend)) return false;
					jamTake.FxSend = take->FxSend.Value();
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
					jamTake.StereoLinks = take->GetStereoLinks();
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
						if (!jamTake.StereoLinks.empty() && !jamLoop.RemapLocalSlot(
							static_cast<unsigned>(loopIndex), static_cast<unsigned>(jamTake.Loops.size())))
						{
							appendError("Cannot compact custom Loop wiring in take " + take->Id());
							return false;
						}
						if (loop->LoopLength()) jamLoop.BodyPlayIndex = static_cast<unsigned long>(ninjam::PositiveModulo(
							static_cast<std::int64_t>(jamLoop.BodyPlayIndex) + take->SavedSharedPlaybackOffset(), loop->LoopLength()));
						if (!capturePrint(jamLoop.VstChain, loop->PreparedVstChain(), jamLoop.Id, jamTake.RecordingPlaybackRate,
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

						CapturedSession::LoopSnapshot snap;
						snap.FinalPath = (directory / utils::DecodeUtf8(wavFilename)).wstring();
						snap.TemporaryPath = snap.FinalPath + L".tmp.wav";
						snap.Samples = std::move(samples);
						loops.push_back(std::move(snap));
					}

					if (audioLoops.empty()) jamTake.BusLevels = std::move(busLevels);
					if (!jamTake.StereoLinks.empty())
					{
						std::vector<std::size_t> remap(audioLoops.size(), (std::numeric_limits<std::size_t>::max)());
						for (std::size_t emitted = 0u; emitted < emittedLoopIndices.size(); ++emitted)
							remap[emittedLoopIndices[emitted]] = emitted;
						auto compacted = audio::StereoLinks{};
						for (const auto& link : jamTake.StereoLinks)
						{
							const auto missing = (std::numeric_limits<std::size_t>::max)();
							if (link.Left + 1u >= remap.size() || remap[link.Left] == missing
								|| remap[link.Left + 1u] == missing)
							{
								if ((link.Left < remap.size() && remap[link.Left] != missing)
									|| (link.Left + 1u < remap.size() && remap[link.Left + 1u] != missing))
									appendError("A skipped Loop left one side of a saved stereo pair mono in take " + take->Id());
								continue;
							}
							if (remap[link.Left + 1u] != remap[link.Left] + 1u)
							{
								appendError("A skipped Loop broke stereo slot adjacency in take " + take->Id());
								continue;
							}
							compacted.push_back({ static_cast<unsigned int>(remap[link.Left]), link.Balance });
						}
						jamTake.StereoLinks = std::move(compacted);
						if (numbered)
							audio::StereoLayout::Trim(jamTake.AudioRoutes, jamTake.StereoLinks,
								station->NumBusChannels());
					}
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
							lane.ParameterClass = exportedLane.SavedTarget.Class;
							lane.ParameterName = exportedLane.SavedTarget.Name;
							lane.NativeParameter = exportedLane.SavedTarget.NativeId;
							if (!lane.ParameterClass.empty() || exportedLane.SavedTarget.Scope == "stationSend" ||
								exportedLane.SavedTarget.Scope == "takeSend" || exportedLane.SavedTarget.Scope == "loopSend" ||
								exportedLane.SavedTarget.Scope == "trim") jam.Fx.HasAutomation = true;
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
						jamTake.MidiStreams.push_back({ {}, stream.Channel, stream.Device,
							stream.Loop.LoopLengthSamps, stream.Loop.AutomationGlobalSampleOrigin });
						auto& manifestStream = jamTake.MidiStreams.back();
						manifestStream.Id = stream.Id;
						manifestStream.Arp = stream.Arp;
						manifestStream.Rack = stream.Rack;
						if (manifestStream.Rack)
							for (const auto& rack : take->MidiStreamRacks())
								if (rack.Stream && rack.Stream->Id() == stream.Id
									&& !capturePrint(manifestStream.Rack->Entries, rack.Chain, stream.Id, jamTake.RecordingPlaybackRate))
									return false;
						const auto& overrides = stream.Loop.LoopQuantisation;
						manifestStream.MidiQuantEnabled = overrides.Enabled;
						if (overrides.Fraction)
							manifestStream.MidiQuantFraction = midi::MidiQuantisation::FractionIndex(*overrides.Fraction);
						manifestStream.PhaseOffsetSamps = overrides.PhaseOffsetSamps;

						if (sidecar.Events.empty() && sidecar.Lanes.empty()) continue;
						manifestStream.SidecarPath = assetPrefix + "s" + std::to_string(stationIndex)
							+ "_t" + std::to_string(takeIndex) + "_m" + std::to_string(streamIndex) + ".jammidi";
						CapturedSession::MidiSnapshot midiSnapshot;
						midiSnapshot.FinalPath = (directory / utils::DecodeUtf8(manifestStream.SidecarPath)).wstring();
						midiSnapshot.TemporaryPath = midiSnapshot.FinalPath + L".tmp";
						midiSnapshot.Stream = std::move(sidecar);
						midiStreams.push_back(std::move(midiSnapshot));
					}

					if (!capturePrint(jamTake.VstChain, take->PreparedVstChain(), jamTake.Id, jamTake.RecordingPlaybackRate,
						FreezeFile::Children(jamTake))) return false;
					jamStation.LoopTakes.push_back(std::move(jamTake));
				}

				if (ordered->Generation != station->LoopTakeRevision())
				{ appendError("Take membership changed. Retry saving the Jam."); return false; }
				std::erase_if(ordered->Display, [&](const auto& id) {
					return std::ranges::find(jamStation.LoopTakes, id, &JamFile::LoopTake::Id) == jamStation.LoopTakes.end();
				});
				if (!std::ranges::equal(jamStation.LoopTakes, ordered->Display, std::ranges::equal_to{}, &JamFile::LoopTake::Id))
					jamStation.TakeDisplayOrder = std::move(ordered->Display);

				const auto busRack = engine::FreezeOperation::StationChain(*station);
				const auto anchor = busRack ? busRack->Freeze().Layout().TakeIndex : 0u;
				const auto stationRate = anchor < jamStation.LoopTakes.size() ? jamStation.LoopTakes[anchor].RecordingPlaybackRate : 1.0;
				if (!capturePrint(jamStation.VstChain, busRack, jamStation.Id,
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
        if (!captured) return {};

		if (jam.Stations.empty())
		{
			std::cout << "Export: nothing to export" << std::endl;
            appendError("Session capture or serialization failed"); return {};
		}

        if (!capture->Prints.empty()) jam.FormatMajor = 1u;
        return [capture = std::move(capture)]() mutable {
            auto owned = std::move(capture);
            if (owned) return Publish(*owned);
            ExportResult result;
            result.Error = "Session capture was already published";
            return result;
        };
    }

    IoSessionExporter::ExportResult IoSessionExporter::Publish(CapturedSession& capture)
    {
        ExportResult result;
        const auto appendError = [&](const std::string& error)
        {
            if (!result.Error.empty()) result.Error += "; ";
            result.Error += error;
        };
        struct AttemptFiles
        {
            std::vector<SavedSidecarSource::ReadHandle> Handles;
            bool Committed = false;
            ~AttemptFiles()
            {
                if (!Committed)
                {
                    FILE_DISPOSITION_INFO disposition{ TRUE };
                    for (const auto& file : Handles)
                        SetFileInformationByHandle(file.get(), FileDispositionInfo, &disposition, sizeof(disposition));
                }
            }
            bool Write(const std::wstring& path, const std::string& bytes)
            {
                const auto handle = CreateFileW(path.c_str(), GENERIC_WRITE | DELETE, 0, nullptr,
                    CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (handle == INVALID_HANDLE_VALUE) return false;
                // Capacity is reserved before creation. Keep the exclusive
                // handle through rename, manifest commit and any rollback.
                Handles.emplace_back(handle);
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
                return success;
            }

            bool Rename(std::size_t index, const std::wstring& path) const
            {
                const auto nameBytes = path.size() * sizeof(wchar_t);
                std::vector<std::byte> storage(sizeof(FILE_RENAME_INFO) + nameBytes);
                auto& rename = *new (storage.data()) FILE_RENAME_INFO{};
                rename.ReplaceIfExists = FALSE;
                rename.RootDirectory = nullptr;
                rename.FileNameLength = static_cast<DWORD>(nameBytes);
                std::memcpy(storage.data() + offsetof(FILE_RENAME_INFO, FileName), path.c_str(),
                    nameBytes + sizeof(wchar_t));
                return SetFileInformationByHandle(Handles[index].get(), FileRenameInfo, &rename,
                    static_cast<DWORD>(storage.size())) != FALSE;
            }
        };
        std::vector<SavedSidecarSource::ReadHandle> reusedFiles;
        AttemptFiles files;
        const auto& destination = *capture.Destination;
        const auto& directory = destination.Directory;
        const auto& assetPrefix = destination.AssetPrefix;
        const auto& manifestStem = destination.ManifestStem;
        const auto& plainDirectory = destination.PlainDirectory;
        const auto sampleRate = capture.SampleRate;
        auto& jam = capture.Jam;
        const auto& loops = capture.Loops;
        const auto& midiStreams = capture.MidiStreams;
        try
        {
        const auto manifestLeaf = utils::DecodeUtf8(manifestStem + ".jam");
        const auto plainManifest = plainDirectory / manifestLeaf;
        bool reportPlain = !plainDirectory.empty() && plainManifest.native().size() < MAX_PATH;
        // Media snapshots follow manifest traversal order. Match against the
        // saved IDs, then update only the media reference in the new capture.
        const auto previous = SavedSidecarSource::ReadManifest(destination.PreviousManifest);
        reusedFiles.reserve(loops.size() + midiStreams.size());
        const auto assetCount = loops.size() + midiStreams.size() + capture.Prints.size();
        files.Handles.reserve(assetCount + 1);
        std::vector<std::wstring> finalPaths;
        finalPaths.reserve(assetCount);
        const auto stageSidecar = [&](auto& name, const auto* oldEntry, auto pathField,
            const auto& snapshot, const std::string& bytes)
        {
            if (oldEntry)
            {
                const auto& oldName = oldEntry->*pathField;
                if (auto file = SavedSidecarSource::Verify(directory, oldName, bytes))
                {
                    name = oldName;
                    reportPlain = reportPlain && (plainDirectory / utils::DecodeUtf8(name)).native().size() < MAX_PATH;
                    reusedFiles.push_back(std::move(file));
                    return true;
                }
            }
            if (!files.Write(snapshot.TemporaryPath, bytes)) return false;
            reportPlain = reportPlain && (plainDirectory / utils::DecodeUtf8(name)).native().size() < MAX_PATH;
            finalPaths.push_back(snapshot.FinalPath);
            return true;
        };

        std::size_t loopIndex = 0;
        std::size_t midiIndex = 0;
        const auto oldStations = SavedSidecarSource::UniqueIds(previous ? &previous->Stations : nullptr);
        const auto stationsById = SavedSidecarSource::UniqueIds(previous ? &jam.Stations : nullptr);
        for (auto& station : jam.Stations)
        {
            const auto oldStation = SavedSidecarSource::Match(stationsById, oldStations, station);
            const auto oldTakes = SavedSidecarSource::UniqueIds(oldStation ? &oldStation->LoopTakes : nullptr);
            const auto takesById = SavedSidecarSource::UniqueIds(oldStation ? &station.LoopTakes : nullptr);
            for (auto& take : station.LoopTakes)
            {
                const auto oldTake = SavedSidecarSource::Match(takesById, oldTakes, take);
                const auto oldLoops = SavedSidecarSource::UniqueIds(oldTake ? &oldTake->Loops : nullptr);
                const auto loopsById = SavedSidecarSource::UniqueIds(oldTake ? &take.Loops : nullptr);
                for (auto& loop : take.Loops)
                {
                    const auto& snapshot = loops[loopIndex++];
                    const auto bytes = WavReadWriter::EncodePcm16(snapshot.Samples, sampleRate);
                    const auto oldLoop = SavedSidecarSource::Match(loopsById, oldLoops, loop);
                    if (!bytes || !stageSidecar(loop.Name, oldLoop, &JamFile::Loop::Name, snapshot, *bytes))
                    { appendError("Failed writing WAV asset"); return result; }
                }
                const auto oldMidi = SavedSidecarSource::UniqueIds(oldTake ? &oldTake->MidiStreams : nullptr);
                const auto midiById = SavedSidecarSource::UniqueIds(oldTake ? &take.MidiStreams : nullptr);
                for (auto& stream : take.MidiStreams)
                {
                    if (stream.SidecarPath.empty()) continue;
                    const auto& snapshot = midiStreams[midiIndex++];
                    std::stringstream bytes;
                    std::string error;
                    if (!NativeMidiSidecar::ToStream(snapshot.Stream, bytes, &error))
                    { appendError("Failed serializing MIDI asset: " + error); return result; }
                    const auto oldStream = SavedSidecarSource::Match(midiById, oldMidi, stream);
                    if (!stageSidecar(stream.SidecarPath, oldStream, &JamFile::MidiStream::SidecarPath,
                        snapshot, std::move(bytes).str()))
                    { appendError("Failed writing MIDI asset"); return result; }
                }
            }
        }

        // Each print embeds its own filename and may reference nested prints.
        // Stage a new generation under the same rollback handles as WAV and MIDI.
        for (const auto& print : capture.Prints)
        {
            const auto leaf = utils::DecodeUtf8(print.File);
            auto path = (directory / leaf).wstring();
            if (!files.Write(path + L".tmp", print.Bytes()))
            { appendError("Failed writing frozen rack"); return result; }
            reportPlain = reportPlain && (plainDirectory / leaf).native().size() < MAX_PATH;
            finalPaths.push_back(std::move(path));
        }

		std::stringstream jamStream;
		std::string serializationError;
		if (!io::JamFile::ToStream(jam, jamStream, &serializationError))
		{
			std::cout << "Export: failed to serialize session.jam: " << serializationError << std::endl;
            appendError("Session serialization failed: " + serializationError); return result;
		}

        // Manifest text is reparsed to verify schema before any publication.
        std::stringstream validation(jamStream.str());
        if (!JamFile::FromStream(std::move(validation)))
        { appendError("Serialized session failed validation"); return result; }
        const auto jamPath = (directory / manifestLeaf).wstring();
        // Use a single spelling for the manifest and its media. A short manifest
        // can still need a verbatim parent when one of its sidecars is longer.
        auto reportedPath = reportPlain ? plainManifest.wstring() : jamPath;
        const auto temporaryJamPath = (directory / utils::DecodeUtf8(assetPrefix + "manifest.tmp")).wstring();
        if (!files.Write(temporaryJamPath, jamStream.str()))
        { appendError("Failed writing session manifest"); return result; }
        for (std::size_t index = 0; index < finalPaths.size(); ++index)
        {
            if (!files.Rename(index, finalPaths[index]))
            { appendError("Failed publishing session asset"); return result; }
        }
        for (const auto& station : jam.Stations) result.StationSends.emplace(station.Id, station.FxSend);
        result.MonitorSend = jam.Fx.MonitorSend;
        result.ReturnTrim = jam.Fx.Trim;
        // Publish the manifest last via the same no-replace same-directory rename.
        if (!files.Rename(finalPaths.size(), jamPath))
        { appendError("Manifest commit failed (possible version collision); retry Save"); return result; }
        files.Committed = true;
        result.Path = std::move(reportedPath);
        result.Controls = std::move(jam.Fx.Controls);
        result.Success = true;
        return result;
        }
        catch (const std::exception& error)
        {
            result.Error += std::string("; session export failed: ") + error.what();
            return result;
        }
        catch (...)
        {
            result.Error += "; session export failed";
            return result;
        }
    }
}
