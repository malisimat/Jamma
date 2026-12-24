#pragma once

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
		struct PreparedMedia
		{
			// Indexed by the same Station and LoopTake order as the parsed JAM.
			std::vector<std::vector<engine::LoopTake::PreparedMedia>> Stations;
		};
		static PreparedMedia PrepareMedia(const JamFile& jam, const std::wstring& directory,
			std::stop_token stop = {});

		using SkipCounts = engine::LoopTake::RestoredCounts;
		struct MasterPosition { unsigned long LengthSamps; std::uint64_t AbsoluteSamplePos; };
		struct ReconstructedSession
		{
			std::vector<std::shared_ptr<engine::Station>> Stations;
			std::vector<JamFile::Station> StationDescriptors;
			unsigned int HudAudioInputCount = 0u;
			std::vector<std::string> HudMidiInputs;
			engine::TriggerParams TriggerParameters;
			// Present only for initialized current-schema transport with nonzero length.
			std::optional<MasterPosition> SavedMaster;
			// Synchronous VST restoration is included. Deferred rack jobs report their own outcomes.
			SkipCounts Skipped;
		};

		// Startup persistence entry; the caller admits the completed station to audio.
		static std::optional<std::shared_ptr<engine::Station>> ReconstructStation(
			engine::StationParams stationParams, audio::AudioMixerParams mixerParams,
			JamFile::Station descriptor, std::wstring directory,
			std::vector<engine::LoopTake::PreparedMedia>* prepared = nullptr,
			engine::LoopTake::RestoredCounts* restored = nullptr);
		// A prepared load consumes the decoded media.
		static ReconstructedSession Reconstruct(const JamFile& jam, const RigFile& rig,
			const std::wstring& directory, PreparedMedia* prepared = nullptr);
		// Exactly once on the loading thread, on a fresh rig before input/audio publication.
		static void RestoreTriggerHistories(const std::vector<JamFile::TriggerHistory>& histories,
			const engine::RigSnapshot& initialRig,
			const std::vector<std::shared_ptr<engine::Station>>& stations);
	private:
		static void AssignMissingIdentities(JamFile& jam);
	};
}
