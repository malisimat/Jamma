#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include "../io/JamFile.h"
#include "NinjamConnection.h"

namespace ninjam
{
	struct NinjamSessionTimingStatus
	{
		bool IsAvailable = false;
		bool Changed = false;
		std::uint64_t SessionEpoch = 0u;
	};

	struct NinjamSessionPumpResult
	{
		std::optional<NinjamRemoteSnapshot> Snapshot;
		NinjamSessionTimingStatus TimingStatus;
	};

	class NinjamSession;

	class NinjamConnectionUse
	{
	public:
		explicit NinjamConnectionUse(const NinjamSession& session) noexcept;
		~NinjamConnectionUse();

		NinjamConnectionUse(const NinjamConnectionUse&) = delete;
		NinjamConnectionUse& operator=(const NinjamConnectionUse&) = delete;

		NinjamConnection* operator->() const noexcept
		{
			return _connection;
		}

		explicit operator bool() const noexcept
		{
			return _connection != nullptr;
		}

	private:
		const NinjamSession& _session;
		NinjamConnection* _connection = nullptr;
	};

	// Owns a NinjamConnection and manages all ninjam-specific lifecycle so
	// that Scene stays free of those concerns.
	// Chat I/O is driven externally: the caller sends messages via SendChat()
	// and inbound messages are surfaced through std::cout (which the
	// application-level ConsoleCapture may intercept).
	class NinjamSession
	{
	public:
		struct PublicServerInfo
		{
			std::string Name;
			std::string Host;
			std::string Description;
			std::string Topic;
			std::string Status;
			std::vector<std::string> UserNames;
			int ActiveUsers = -1;
			int Capacity = -1;
			int Bpi = 0;
			float Bpm = 0.0f;
			bool HasLiveData = false;
			bool IsReachable = true;
		};

		struct PublicServerDirectorySnapshot
		{
			std::vector<PublicServerInfo> Servers;
			bool RefreshInFlight = false;
			bool HasLiveData = false;
		};

		NinjamSession() = default;
		~NinjamSession();

		NinjamSession(const NinjamSession&) = delete;
		NinjamSession& operator=(const NinjamSession&) = delete;

		// Start the session from config. Reports missing host/user or startup failure.
		void Start(const io::JamFile::NinjamConfig& config);

		// Disconnect and clean up. Idempotent.
		void Stop();

		bool IsConnected() const noexcept;

		// Pump the connection on the job thread.
		// Returns the latest physical availability edge and a snapshot when connected.
		NinjamSessionPumpResult Pump();

		// Pure transition used by Pump and deterministic lifecycle tests. Epochs are
		// process-local and advance only on a physical unavailable -> available edge.
		static NinjamSessionTimingStatus AdvanceTimingStatus(
			const NinjamSessionTimingStatus& current, bool isAvailable) noexcept;
		// Existing-owner lifecycle seam shared by Pump and deterministic tests.
		// A Start-requested replacement publishes unavailable before any immediate
		// success can advance the process-local epoch.
		NinjamSessionTimingStatus ObservePhysicalAvailability(bool isAvailable) noexcept;

		void SetAudioFormat(unsigned int sampleRate,
			unsigned int blockSize,
			unsigned int numInputChannels,
			unsigned int numOutputChannels,
			unsigned int inLatencySamps = 0u,
			unsigned int outLatencySamps = 0u);
		void SetHardwareLatencies(unsigned int input, unsigned int output);

		NinjamRemoteTiming ProcessExportBlock(const float* interleavedDacOutput,
			unsigned int numDacChannels,
			const float* interleavedAdcInput,
			unsigned int numAdcChannels,
			unsigned int numFrames,
			unsigned int sampleRate,
			std::uint64_t audioBlockStartSample);

		// Send a chat message. Logs "[NINJAM] <you> ..." on success.
		// No-op if not connected.
		bool SendChat(const std::string& msg);

		// Request a tempo change on the server. Returns true on success.
		// No-op (returns false) if not connected.
		bool RequestServerTempo(float bpm, int bpi);

		static PublicServerDirectorySnapshot GetPublicServerDirectorySnapshot();
		static std::vector<PublicServerInfo> GetReachablePublicServers();
		static bool RefreshPublicServerDirectoryAsync(std::function<void()> onComplete = {},
			std::function<void()> onThreadStart = {}, std::function<void()> onStarted = {});
		// App-owner shutdown only: reject new refreshes and join before restoring
		// console buffers. Never call from a refresh callback or the audio thread.
		static void ShutdownPublicServerDirectory();
		static std::string FormatPublicServerSummary(const PublicServerInfo& server);

	private:
		friend class NinjamConnectionUse;

		static const std::array<const char*, 17> _StaticServerHosts;
		static constexpr auto _ServerListFetchTtl = std::chrono::seconds(30);
		static constexpr int _ServerListFetchTimeoutMs = 6500;

		static std::mutex _PublicServerListMutex;
		static std::vector<PublicServerInfo> _PublicServerListCache;
		static std::chrono::steady_clock::time_point _PublicServerListLastFetch;
		static std::atomic_bool _PublicServerListFetchInFlight;
		static std::mutex _PublicServerOutputMutex;
		static bool _PublicServerOutputEnabled;
		static void WithPublicServerOutput(const std::function<void()>& output);
		static bool _PublicServerListHasLiveData;
		// Non-audio callers serialize launch/shutdown. The worker never takes this
		// mutex; its stop token cancels publication after an outstanding HTTP call.
		static std::mutex _PublicServerWorkerMutex;
		static bool _PublicServerStopping;
		static std::jthread _PublicServerWorker;

		static std::vector<PublicServerInfo> BuildStaticServerList();
		static std::optional<std::string> FetchAutosongServerListHtml(std::stop_token stop);
		static std::vector<PublicServerInfo> ParseAutosongServerList(const std::string& html);
		static std::vector<PublicServerInfo> MergeServerLists(const std::vector<PublicServerInfo>& fetched);

		// Serializes Start/Stop while keeping audio and job paths lock-free.
		// The user count and published pointer use one sequentially consistent
		// order so every use either pins its connection or observes retirement.
		mutable std::mutex _lifecycleMutex;
		std::unique_ptr<NinjamConnection> _ownedConnection;
		std::atomic<NinjamConnection*> _connection{ nullptr };
		mutable std::atomic_uint _activeConnectionUsers{ 0u };

		std::unique_ptr<NinjamConnection> _UnpublishConnectionLocked();
		NinjamConnection* _AcquireConnectionUse() const noexcept;
		void _ReleaseConnectionUse() const noexcept;

		std::atomic_uint _audioSampleRate{ 0u };
		std::atomic_uint _audioBlockSize{ 0u };
		std::atomic_uint _audioNumInputChannels{ 0u };
		std::atomic_uint _audioNumOutputChannels{ 0u };
		// Control owners serialize the pair and connection publication.
		unsigned int _audioInLatencySamps = 0u;
		unsigned int _audioOutLatencySamps = 0u;
		std::atomic_bool _forceUnavailableEdge{ false };
		NinjamSessionTimingStatus _timingStatus;
	};

	inline NinjamConnectionUse::NinjamConnectionUse(const NinjamSession& session) noexcept
		: _session(session), _connection(session._AcquireConnectionUse())
	{
	}

	inline NinjamConnectionUse::~NinjamConnectionUse()
	{
		if (_connection)
			_session._ReleaseConnectionUse();
	}
}
