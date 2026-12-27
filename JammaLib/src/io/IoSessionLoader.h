#pragma once

#include <filesystem>
#include <functional>
#include <stdexcept>
#include <stop_token>

#include "JamFile.h"
#include "RigFile.h"
#include "../engine/RigSnapshot.h"

namespace io
{
	// Persistence reconstruction only; Scene owns rig acceptance and ordered installation.
	class IoSessionLoader
	{
	public:
		enum class AssetKind { Wav, Midi, Vst };
		struct AssetIssue
		{
			AssetKind Kind;
			std::string Owner, Name, Reason;
		};
		using AssetResolver = std::function<std::optional<std::wstring>(const AssetIssue&)>;
		class VstRecovery
		{
		public:
			bool TryRestore(AssetIssue issue, const AssetResolver& resolve,
				const std::function<bool(const std::filesystem::path&)>& attempt);
		private:
			std::vector<std::filesystem::path> _directories;
		};
		using SkipCounts = engine::LoopTake::RestoredCounts;

		struct PreparedMedia
		{
			// Indexed by the same Station and LoopTake order as the parsed JAM.
			std::vector<std::vector<engine::LoopTake::PreparedMedia>> Stations;
		};
		static constexpr std::size_t DefaultPreparedMediaBudget = 1024u * 1024u * 1024u;
		struct PreparedMediaBudgetExceeded : std::runtime_error
		{
			PreparedMediaBudgetExceeded() : std::runtime_error("Decoded session media exceeds the load memory budget") {}
		};
		static PreparedMedia PrepareMedia(const JamFile& jam, const std::wstring& directory,
			std::stop_token stop = {}, const AssetResolver& resolve = {},
			std::optional<unsigned int> expectedSampleRate = {},
			std::size_t mediaBudget = DefaultPreparedMediaBudget);
		struct MasterPosition { unsigned long LengthSamps; std::uint64_t AbsoluteSamplePos; };
		struct ReconstructedSession
		{
			std::vector<std::shared_ptr<engine::Station>> Stations;
			std::vector<JamFile::Station> StationDescriptors;
			bool HasFrozenRacks = false;
			unsigned int HudAudioInputCount = 0u;
			std::vector<std::string> HudMidiInputs;
			bool FatalError = false;
			engine::TriggerParams TriggerParameters;
			// Present only for initialized current-schema transport with nonzero length.
			std::optional<MasterPosition> SavedMaster;
			// Synchronous VST restoration is included. Deferred rack jobs report their own outcomes.
			SkipCounts Skipped;
			SkipCounts Recovered;
		};

		using RackRestorer = std::function<bool(std::vector<JamFile::VstEntry>&, const std::string&,
			const std::function<bool(const std::vector<JamFile::VstEntry>&)>&,
			const std::function<bool(const std::vector<JamFile::VstEntry>&)>&, bool)>;

		// Startup persistence entry; the caller admits the completed station to audio.
		static std::optional<std::shared_ptr<engine::Station>> ReconstructStation(
			engine::StationParams stationParams, audio::AudioMixerParams mixerParams,
			JamFile::Station descriptor, std::wstring directory,
			std::vector<engine::LoopTake::PreparedMedia>* prepared = nullptr,
			engine::LoopTake::RestoredCounts* restored = nullptr,
			const engine::LoopTake::VstRestorer& restoreVst = {}, const RackRestorer& restoreRack = {});
		// A prepared load consumes the decoded media.
		static ReconstructedSession Reconstruct(const JamFile& jam, const RigFile& rig,
			const std::wstring& directory, PreparedMedia* prepared = nullptr,
			const AssetResolver& resolve = {}, unsigned int runtimeSampleRate = 0u);
		// Exactly once on the loading thread, on a fresh rig before input/audio publication.
		static void RestoreTriggerHistories(const std::vector<JamFile::TriggerHistory>& histories,
			const engine::RigSnapshot& initialRig,
			const std::vector<std::shared_ptr<engine::Station>>& stations);
	private:
		static void AssignMissingIdentities(JamFile& jam);
	};
}
