#include "NinjamSession.h"

#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <iostream>
#include <mutex>
#include <optional>
#include <regex>
#include <sstream>
#include <thread>
#include <unordered_set>
#include "../utils/StringUtils.h"

using namespace ninjam;

const std::array<const char*, 17> NinjamSession::_StaticServerHosts = {{
	"ninjamer.com:2049",
	"ninjamer.com:2050",
	"ninjamer.com:2051",
	"ninjamer.com:2052",
	"ninbot.com:2049",
	"ninbot.com:2050",
	"ninbot.com:2051",
	"ninbot.com:2052",
	"ninbot.com:2053",
	"ninbot.com:2054",
	"mutantlab.com:2049",
	"musicorner.redirectme.net:2050",
	"ninbot.rootsociety.nl:8001",
	"getaroom-na.ninjam.com:2049",
	"getaroom-eu.ninjam.com:2049",
	"ninjam.com:2049",
	"autosong.ninjam.com:2049",
}};

std::mutex NinjamSession::_PublicServerListMutex;
std::vector<NinjamSession::PublicServerInfo> NinjamSession::_PublicServerListCache;
std::chrono::steady_clock::time_point NinjamSession::_PublicServerListLastFetch{};
std::atomic_bool NinjamSession::_PublicServerListFetchInFlight{ false };
std::mutex NinjamSession::_PublicServerOutputMutex;
bool NinjamSession::_PublicServerOutputEnabled = true;
bool NinjamSession::_PublicServerListHasLiveData = false;
std::mutex NinjamSession::_PublicServerWorkerMutex;
bool NinjamSession::_PublicServerStopping = false;
// Defined last so automatic joining also precedes cache/mutex static teardown.
std::jthread NinjamSession::_PublicServerWorker;

void NinjamSession::WithPublicServerOutput(const std::function<void()>& output)
{
	std::scoped_lock lock(_PublicServerOutputMutex);
	if (_PublicServerOutputEnabled) output();
}

void NinjamSession::ShutdownPublicServerDirectory()
{
	std::scoped_lock workerLock(_PublicServerWorkerMutex);
	_PublicServerStopping = true;
	_PublicServerWorker.request_stop();
	{
		std::scoped_lock outputLock(_PublicServerOutputMutex);
		_PublicServerOutputEnabled = false;
	}
	if (_PublicServerWorker.joinable()) _PublicServerWorker.join();
}

std::vector<NinjamSession::PublicServerInfo> NinjamSession::BuildStaticServerList()
{
	std::vector<PublicServerInfo> servers;
	servers.reserve(_StaticServerHosts.size());
	for (const auto* host : _StaticServerHosts)
		servers.push_back({ host, host });
	return servers;
}

std::optional<std::string> NinjamSession::FetchAutosongServerListHtml(std::stop_token stop)
{
	struct ScopedWinHttpHandle
	{
		HINTERNET Handle = nullptr;

		ScopedWinHttpHandle() = default;
		explicit ScopedWinHttpHandle(HINTERNET handle) : Handle(handle) {}
		~ScopedWinHttpHandle()
		{
			if (Handle)
				WinHttpCloseHandle(Handle);
		}

		ScopedWinHttpHandle(const ScopedWinHttpHandle&) = delete;
		ScopedWinHttpHandle& operator=(const ScopedWinHttpHandle&) = delete;
		ScopedWinHttpHandle(ScopedWinHttpHandle&& other) noexcept : Handle(other.Handle)
		{
			other.Handle = nullptr;
		}
		ScopedWinHttpHandle& operator=(ScopedWinHttpHandle&& other) noexcept
		{
			if (this != &other)
			{
				if (Handle)
					WinHttpCloseHandle(Handle);
				Handle = other.Handle;
				other.Handle = nullptr;
			}
			return *this;
		}

		operator HINTERNET() const { return Handle; }
	};

	ScopedWinHttpHandle session(WinHttpOpen(L"Jamma/1.0",
		WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
		WINHTTP_NO_PROXY_NAME,
		WINHTTP_NO_PROXY_BYPASS,
		0));
	if (!session)
		return std::nullopt;

	WinHttpSetTimeouts(session,
		_ServerListFetchTimeoutMs,
		_ServerListFetchTimeoutMs,
		_ServerListFetchTimeoutMs,
		_ServerListFetchTimeoutMs);

	ScopedWinHttpHandle connect(WinHttpConnect(session,
		L"autosong.ninjam.com",
		INTERNET_DEFAULT_HTTP_PORT,
		0));
	if (!connect)
		return std::nullopt;

	ScopedWinHttpHandle request(WinHttpOpenRequest(connect,
		L"GET",
		L"/server-list.php",
		nullptr,
		WINHTTP_NO_REFERER,
		WINHTTP_DEFAULT_ACCEPT_TYPES,
		0));
	if (!request)
		return std::nullopt;

	if (stop.stop_requested()) return std::nullopt;
	if (!WinHttpSendRequest(request,
		WINHTTP_NO_ADDITIONAL_HEADERS,
		0,
		WINHTTP_NO_REQUEST_DATA,
		0,
		0,
		0))
	{
		return std::nullopt;
	}

	if (stop.stop_requested() || !WinHttpReceiveResponse(request, nullptr))
		return std::nullopt;

	DWORD statusCode = 0;
	DWORD statusCodeSize = sizeof(statusCode);
	if (!WinHttpQueryHeaders(request,
		WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
		WINHTTP_HEADER_NAME_BY_INDEX,
		&statusCode,
		&statusCodeSize,
		WINHTTP_NO_HEADER_INDEX)
		|| statusCode != HTTP_STATUS_OK)
	{
		return std::nullopt;
	}

	std::string body;
	const auto deadline = std::chrono::steady_clock::now()
		+ std::chrono::milliseconds(_ServerListFetchTimeoutMs);
	for (;;)
	{
		if (stop.stop_requested() || std::chrono::steady_clock::now() >= deadline)
			return std::nullopt;
		DWORD available = 0;
		if (!WinHttpQueryDataAvailable(request, &available))
			return std::nullopt;

		if (available == 0)
			break;

		const auto offset = body.size();
		// Bound memory and shutdown work even if a server streams indefinitely.
		constexpr std::size_t maxBodyBytes = 1024 * 1024;
		if (available > maxBodyBytes - offset) return std::nullopt;
		body.resize(offset + available);
		DWORD read = 0;
		if (!WinHttpReadData(request, body.data() + offset, available, &read))
			return std::nullopt;

		body.resize(offset + read);
	}

	return body;
}

std::vector<NinjamSession::PublicServerInfo> NinjamSession::ParseAutosongServerList(const std::string& html)
{
	std::string flat = html;
	for (auto& ch : flat)
	{
		if (ch == '\r' || ch == '\n' || ch == '\t')
			ch = ' ';
	}

	const std::regex blockRegex(R"(((?:[A-Za-z0-9-]+\.)+[A-Za-z0-9-]+:\d{2,5})\s*(.*?)(?=(?:(?:[A-Za-z0-9-]+\.)+[A-Za-z0-9-]+:\d{2,5}\s*(?:<font|<ul))|(?:<br>\s*<br>\s*<font)|$))",
		std::regex_constants::icase);
	const std::regex tempoRegex(R"((\d+(?:\.\d+)?)\s*BPM\s*/\s*(\d+))",
		std::regex_constants::icase);
	const std::regex userRatioRegex(R"((\d+)\s*/\s*(\d+)\s*Users:)",
		std::regex_constants::icase);
	const std::regex usersRegex(R"((\d+)\s*Users:)", std::regex_constants::icase);

	std::vector<PublicServerInfo> parsed;
	for (std::sregex_iterator it(flat.begin(), flat.end(), blockRegex), end; it != end; ++it)
	{
		PublicServerInfo server;
		server.Host = utils::Trim((*it)[1].str());
		const auto blockHtml = (*it)[2].str();
		const auto blockHtmlLower = utils::ToLower(blockHtml);
		const auto listPos = blockHtmlLower.find("<ul>");
		const auto metaHtml = (listPos == std::string::npos)
			? blockHtml
			: blockHtml.substr(0, listPos);
		const auto bodyHtml = (listPos == std::string::npos)
			? std::string{}
			: blockHtml.substr(listPos + 4);

		auto meta = utils::CollapseWhitespace(utils::HtmlToText(metaHtml, false));
		const auto queryPos = meta.find("-- query time");
		if (queryPos != std::string::npos)
			meta = utils::Trim(meta.substr(0, queryPos));
		server.Description = meta;

		const auto bodyText = utils::HtmlToText(bodyHtml, true);
		bool parsingUserNames = false;
		for (auto line : utils::SplitLines(bodyText))
		{
			line = utils::CollapseWhitespace(std::move(line));
			if (line.empty())
				continue;

			if (line.rfind("Topic:", 0) == 0)
			{
				std::size_t topicEnd = line.size();
				std::smatch topicMatch;
				if (std::regex_search(line, topicMatch, tempoRegex))
				{
					const auto matchPos = static_cast<std::size_t>(topicMatch.position());
					if (matchPos < topicEnd)
						topicEnd = matchPos;
				}
				if (std::regex_search(line, topicMatch, userRatioRegex))
				{
					const auto matchPos = static_cast<std::size_t>(topicMatch.position());
					if (matchPos < topicEnd)
						topicEnd = matchPos;
				}
				if (std::regex_search(line, topicMatch, usersRegex))
				{
					const auto matchPos = static_cast<std::size_t>(topicMatch.position());
					if (matchPos < topicEnd)
						topicEnd = matchPos;
				}
				server.Topic = utils::Trim(line.substr(6, topicEnd > 6 ? topicEnd - 6 : 0));
			}

			if (line.rfind("Server down:", 0) == 0)
			{
				server.Status = line;
				server.IsReachable = false;
				server.HasLiveData = true;
				parsingUserNames = false;
				continue;
			}

			std::smatch match;
			if (std::regex_search(line, match, tempoRegex))
			{
				server.Bpm = std::stof(match[1].str());
				server.Bpi = std::stoi(match[2].str());
				server.HasLiveData = true;
			}

			if (std::regex_search(line, match, userRatioRegex))
			{
				server.ActiveUsers = std::stoi(match[1].str());
				server.Capacity = std::stoi(match[2].str());
				server.HasLiveData = true;
				parsingUserNames = server.ActiveUsers > 0;
				continue;
			}

			if (std::regex_search(line, match, usersRegex))
			{
				server.ActiveUsers = std::stoi(match[1].str());
				server.HasLiveData = true;
				parsingUserNames = server.ActiveUsers > 0;
				continue;
			}

			if (parsingUserNames)
			{
				std::istringstream iss(line);
				std::string userName;
				iss >> userName;
				if (!userName.empty()
					&& std::find(server.UserNames.begin(), server.UserNames.end(), userName) == server.UserNames.end())
				{
					server.UserNames.push_back(userName);
					server.HasLiveData = true;
				}
			}
		}

		if (!server.Topic.empty())
			server.HasLiveData = true;

		if (!server.Host.empty())
			parsed.push_back(std::move(server));
	}

	return parsed;
}

std::vector<NinjamSession::PublicServerInfo> NinjamSession::MergeServerLists(const std::vector<PublicServerInfo>& fetched)
{
	auto merged = BuildStaticServerList();
	std::unordered_set<std::string> seenHosts;

	for (const auto& server : merged)
		seenHosts.insert(utils::ToLower(server.Host));

	for (auto& server : merged)
	{
		const auto key = utils::ToLower(server.Host);
		auto match = std::find_if(fetched.begin(), fetched.end(), [&](const PublicServerInfo& candidate) {
			return utils::ToLower(candidate.Host) == key;
		});
		if (match == fetched.end())
			continue;

		server.Description = match->Description;
		server.Topic = match->Topic;
		server.Status = match->Status;
		server.UserNames = match->UserNames;
		server.ActiveUsers = match->ActiveUsers;
		server.Capacity = match->Capacity;
		server.Bpi = match->Bpi;
		server.Bpm = match->Bpm;
		server.HasLiveData = match->HasLiveData;
		server.IsReachable = match->IsReachable;
	}

	for (const auto& fetchedServer : fetched)
	{
		const auto key = utils::ToLower(fetchedServer.Host);
		if (seenHosts.find(key) != seenHosts.end())
			continue;

		auto extra = fetchedServer;
		if (extra.Name.empty())
			extra.Name = extra.Host;
		merged.push_back(std::move(extra));
	}

	return merged;
}

NinjamSession::~NinjamSession()
{
	Stop();
}

std::unique_ptr<NinjamConnection> NinjamSession::_UnpublishConnectionLocked()
{
	auto* published = _connection.exchange(nullptr, std::memory_order_seq_cst);
	if (!published)
		return {};

	while (_activeConnectionUsers.load(std::memory_order_seq_cst) != 0u)
		std::this_thread::yield();

	return std::move(_ownedConnection);
}

NinjamConnection* NinjamSession::_AcquireConnectionUse() const noexcept
{
	_activeConnectionUsers.fetch_add(1u, std::memory_order_seq_cst);
	auto* connection = _connection.load(std::memory_order_seq_cst);
	if (!connection)
		_ReleaseConnectionUse();
	return connection;
}

void NinjamSession::_ReleaseConnectionUse() const noexcept
{
	_activeConnectionUsers.fetch_sub(1u, std::memory_order_seq_cst);
}

void NinjamSession::Start(const io::JamFile::NinjamConfig& config)
{
	std::unique_ptr<NinjamConnection> old;
	{
		std::scoped_lock lifecycleLock(_lifecycleMutex);
		old = _UnpublishConnectionLocked();
	}
	if (old)
		old->Disconnect();
	// A replacement connection is a distinct physical session even if it reaches
	// NJC_STATUS_OK before the job thread observes an intermediate unavailable
	// state. Publish that edge first so the next success receives a fresh epoch.
	_forceUnavailableEdge.store(true, std::memory_order_release);

	if (config.Host.empty() || config.User.empty())
	{
		std::cout << "[NINJAM] Connection failed: "
			<< (config.Host.empty() ? "Host not configured" : "Username not configured")
			<< std::endl;
		return;
	}

	auto conn = std::make_unique<NinjamConnection>(
		config.Host, config.User, config.Pass, config.WorkDir);

	{
		std::scoped_lock lifecycleLock(_lifecycleMutex);
		conn->SetAudioFormat(_audioSampleRate, _audioBlockSize, _audioNumInputChannels,
			_audioNumOutputChannels, _audioInLatencySamps, _audioOutLatencySamps);
	}

	std::cout << "[NINJAM] Auto-connect enabled from JAM config" << std::endl;
	std::cout << "[NINJAM] Type a message and press Enter to chat" << std::endl;

	if (!conn->Connect())
	{
		std::cout << "[NINJAM] Connection failed: " << conn->LastError() << std::endl;
	}

	{
		std::scoped_lock lifecycleLock(_lifecycleMutex);
		// A latency-only edit can complete while Connect is in progress.
		conn->SetHardwareLatencies(_audioInLatencySamps, _audioOutLatencySamps);
		auto* published = conn.get();
		_ownedConnection = std::move(conn);
		_connection.store(published, std::memory_order_seq_cst);
	}
}

void NinjamSession::Stop()
{
	std::unique_ptr<NinjamConnection> old;
	{
		std::scoped_lock lifecycleLock(_lifecycleMutex);
		old = _UnpublishConnectionLocked();
	}

	if (old)
		old->Disconnect();
}

bool NinjamSession::SendChat(const std::string& msg)
{
	NinjamConnectionUse conn(*this);
	if (conn && conn->IsConnected())
	{
		if (conn->SendChat(msg))
		{
			std::cout << "[NINJAM] <you> " << msg << std::endl;
			return true;
		}
		std::cout << "[NINJAM] Message not sent" << std::endl;
		return false;
	}
	std::cout << "[NINJAM] Not connected - message not sent" << std::endl;
	return false;
}

bool NinjamSession::IsConnected() const noexcept
{
	NinjamConnectionUse conn(*this);
	return conn && conn->IsConnected();
}

NinjamSessionTimingStatus NinjamSession::AdvanceTimingStatus(
	const NinjamSessionTimingStatus& current, bool isAvailable) noexcept
{
	auto next = current;
	next.Changed = current.IsAvailable != isAvailable;
	next.IsAvailable = isAvailable;
	if (next.Changed && isAvailable)
	{
		++next.SessionEpoch;
		if (next.SessionEpoch == 0u)
			++next.SessionEpoch;
	}
	return next;
}

NinjamSessionTimingStatus NinjamSession::ObservePhysicalAvailability(bool isAvailable) noexcept
{
	if (_forceUnavailableEdge.exchange(false, std::memory_order_acq_rel))
	{
		_timingStatus = AdvanceTimingStatus(_timingStatus, false);
		if (_timingStatus.Changed)
			return _timingStatus;
	}
	_timingStatus = AdvanceTimingStatus(_timingStatus, isAvailable);
	return _timingStatus;
}

NinjamSessionPumpResult NinjamSession::Pump()
{
	NinjamSessionPumpResult result;
	NinjamConnectionUse conn(*this);
	if (!conn)
	{
		result.TimingStatus = ObservePhysicalAvailability(false);
		return result;
	}

	conn->Pump();
	result.TimingStatus = ObservePhysicalAvailability(conn->IsConnected());

	if (result.TimingStatus.IsAvailable)
		result.Snapshot = conn->Snapshot();

	return result;
}

void NinjamSession::SetAudioFormat(unsigned int sampleRate,
	unsigned int blockSize,
	unsigned int numInputChannels,
	unsigned int numOutputChannels,
	unsigned int inLatencySamps,
	unsigned int outLatencySamps)
{
	std::scoped_lock lifecycleLock(_lifecycleMutex);
	const bool sampleRateChanged = _audioSampleRate != sampleRate;
	_audioSampleRate = sampleRate;
	_audioBlockSize = blockSize;
	_audioNumInputChannels = numInputChannels;
	_audioNumOutputChannels = numOutputChannels;
	_audioInLatencySamps = inLatencySamps;
	_audioOutLatencySamps = outLatencySamps;

	NinjamConnectionUse conn(*this);
	if (conn)
		conn->SetAudioFormat(sampleRate, blockSize, numInputChannels, numOutputChannels, inLatencySamps, outLatencySamps);
	// Existing session-epoch ownership invalidates old sample-unit observations.
	if (sampleRateChanged) _forceUnavailableEdge.store(true, std::memory_order_release);
}

void NinjamSession::SetHardwareLatencies(unsigned int input, unsigned int output)
{
	std::scoped_lock lifecycleLock(_lifecycleMutex);
	_audioInLatencySamps = input;
	_audioOutLatencySamps = output;
	if (_ownedConnection) _ownedConnection->SetHardwareLatencies(input, output);
}

NinjamRemoteTiming NinjamSession::ProcessExportBlock(const float* interleavedDacOutput,
	unsigned int numDacChannels,
	const float* interleavedAdcInput,
	unsigned int numAdcChannels,
	unsigned int numFrames,
	unsigned int sampleRate,
	std::uint64_t audioBlockStartSample)
{
	NinjamConnectionUse conn(*this);
	if (conn)
		return conn->ProcessExportBlock(interleavedDacOutput,
			numDacChannels,
			interleavedAdcInput,
			numAdcChannels,
			numFrames,
			sampleRate,
			audioBlockStartSample);
	return {};
}

bool NinjamSession::RequestServerTempo(float bpm, int bpi)
{
	NinjamConnectionUse conn(*this);
	if (!conn || !conn->IsConnected())
		return false;

	return conn->RequestServerTempo(bpm, bpi);
}

NinjamSession::PublicServerDirectorySnapshot NinjamSession::GetPublicServerDirectorySnapshot()
{
	std::scoped_lock lock(_PublicServerListMutex);
	if (_PublicServerListCache.empty())
		_PublicServerListCache = BuildStaticServerList();

	return {
		_PublicServerListCache,
		_PublicServerListFetchInFlight.load(),
		_PublicServerListHasLiveData
	};
}

std::vector<NinjamSession::PublicServerInfo> NinjamSession::GetReachablePublicServers()
{
	auto snapshot = GetPublicServerDirectorySnapshot();
	std::vector<PublicServerInfo> servers;
	servers.reserve(snapshot.Servers.size());

	for (const auto& server : snapshot.Servers)
	{
		if (!server.IsReachable)
			continue;

		servers.push_back(server);
	}

	return servers;
}

bool NinjamSession::RefreshPublicServerDirectoryAsync(std::function<void()> onComplete,
	std::function<void()> onThreadStart, std::function<void()> onStarted)
{
	std::scoped_lock workerLock(_PublicServerWorkerMutex);
	if (_PublicServerStopping) return false;
	const auto now = std::chrono::steady_clock::now();
	{
		std::scoped_lock lock(_PublicServerListMutex);
		if (!_PublicServerListCache.empty()
			&& _PublicServerListHasLiveData
			&& ((now - _PublicServerListLastFetch) < _ServerListFetchTtl))
		{
			return false;
		}
	}

	bool expected = false;
	if (!_PublicServerListFetchInFlight.compare_exchange_strong(expected, true))
		return false;
	try
	{
		if (_PublicServerWorker.joinable()) _PublicServerWorker.join();
		if (onStarted) onStarted();
		_PublicServerWorker = std::jthread([onComplete = std::move(onComplete),
			onThreadStart = std::move(onThreadStart)](std::stop_token stop) mutable {
			struct FetchCompletion
			{
				~FetchCompletion() { _PublicServerListFetchInFlight = false; }
			} completion;
			try
			{
				if (onThreadStart) onThreadStart();
				if (stop.stop_requested()) return;

				auto html = FetchAutosongServerListHtml(stop);
				if (stop.stop_requested()) return;
				if (!html.has_value())
				{
					WithPublicServerOutput([] {
						std::cout << "[NINJAM] Live server refresh timed out; using cached server list" << std::endl;
					});
					return;
				}

				auto parsed = ParseAutosongServerList(html.value());
				if (parsed.empty())
				{
					WithPublicServerOutput([] {
						std::cout << "[NINJAM] Live server refresh returned no parsable entries" << std::endl;
					});
					return;
				}

				{
					std::scoped_lock lock(_PublicServerListMutex);
					_PublicServerListCache = MergeServerLists(parsed);
					_PublicServerListLastFetch = std::chrono::steady_clock::now();
					_PublicServerListHasLiveData = true;
				}

				WithPublicServerOutput([&] {
					std::cout << "[NINJAM] Live server metadata refreshed" << std::endl;
					if (onComplete) onComplete();
				});
			}
			catch (const std::exception& error)
			{
				WithPublicServerOutput([&] { std::cerr << "[ERROR][NINJAM] server refresh/callback: " << error.what() << std::endl; });
			}
			catch (...)
			{
				WithPublicServerOutput([] { std::cerr << "[ERROR][NINJAM] server refresh/callback: unknown exception" << std::endl; });
			}
		});
	}
	catch (...) { _PublicServerListFetchInFlight = false; throw; }

	return true;
}

std::string NinjamSession::FormatPublicServerSummary(const PublicServerInfo& server)
{
	std::ostringstream summary;
	if (!server.HasLiveData)
		return {};

	summary << " [";
	bool hasAnyField = false;
	if (!server.IsReachable && !server.Status.empty())
	{
		summary << server.Status;
		hasAnyField = true;
	}
	else
	{
		if (server.ActiveUsers >= 0)
		{
			summary << server.ActiveUsers;
			if (server.Capacity >= 0)
				summary << "/" << server.Capacity;
			summary << " users";
			hasAnyField = true;
		}
		if (server.Bpm > 0.0f)
		{
			if (hasAnyField)
				summary << ", ";
			summary << static_cast<int>(server.Bpm + 0.5f) << " BPM";
			hasAnyField = true;
		}
		if (server.Bpi > 0)
		{
			if (hasAnyField)
				summary << ", ";
			summary << server.Bpi << " BPI";
			hasAnyField = true;
		}
		if (!server.UserNames.empty())
		{
			if (hasAnyField)
				summary << ", ";
			summary << "users: ";
			for (std::size_t i = 0; i < server.UserNames.size(); ++i)
			{
				if (i > 0)
					summary << ", ";
				summary << server.UserNames[i];
			}
			hasAnyField = true;
		}
	}

	if (!hasAnyField)
		return {};

	summary << "]";
	return summary.str();
}
